#!/usr/bin/env python3
"""Host client for the wadamesh remote-test controller.

Drives a T-Deck (or any board built with -D WADAMESH_REMOTE_TEST=1) over the
USB serial console: navigation, taps, typed text, status, and screenshot
capture in the upstream <<<WMSHOT ...>>> BMP framing.

Works over a local serial port or any pyserial URL, e.g. a ser2net bridge:

    ./rt.py -p /dev/ttyACM0 status
    ./rt.py -p socket://hermes-portable:2000 nav home
    ./rt.py -p socket://hermes-portable:2000 capture home -o shots/
    ./rt.py -p /dev/ttyACM0 -i          # interactive

Screenshots decode to PNG when Pillow is available, else to binary PPM (P6).
"""
from __future__ import annotations

import argparse
import math
import os
import re
import secrets
import struct
import sys
import threading
import time
import zlib

try:
    import serial
except ImportError:  # pragma: no cover - environment guidance
    serial = None

WMSHOT_RE = re.compile(rb"<<<WMSHOT name=(\S+) w=(\d+) h=(\d+) bytes=(\d+)>>>")
BMP_HDR_BYTES = 66


class Link:
    def __init__(self, port: str, baud: int = 115200, timeout: float = 2.0):
        if serial is None:
            raise RuntimeError("pyserial not found: pip install pyserial")
        if not math.isfinite(timeout) or timeout <= 0:
            raise ValueError('serial timeout must be positive and finite')
        self.ser = serial.serial_for_url(port, baudrate=baud, timeout=timeout,
                                         write_timeout=5.0)
        self.buf = bytearray()
        self.lock = threading.Lock()
        self.timeout = timeout

    def close(self) -> None:
        with self.lock:
            self.ser.close()

    @staticmethod
    def _remaining(deadline):
        left = deadline - time.monotonic()
        if left <= 0:
            raise TimeoutError("remote deadline expired; outcome unknown")
        return left

    def _fill(self, deadline):
        self.ser.timeout = min(self.timeout, self._remaining(deadline))
        self.buf.extend(self.ser.read(min(4096, self.ser.in_waiting or 1)))
        self._remaining(deadline)

    def _exact(self, size, deadline):
        while len(self.buf) < size:
            self._fill(deadline)
        self._remaining(deadline)
        result = bytes(self.buf[:size])
        del self.buf[:size]
        return result

    def _line(self, deadline):
        while True:
            end = self.buf.find(b'\n')
            if 0 <= end <= 1024:
                return self._exact(end + 1, deadline)[:-1].removesuffix(b'\r')
            if len(self.buf) > 1024:
                raise RuntimeError('overlong serial line; outcome unknown')
            self._fill(deadline)

    def _responses(self, command, deadline):
        tag = secrets.token_hex(8).encode()
        prefix = b'[rt] ' + tag + b' '
        packet = b'rt ' + tag + b' ' + command.encode('ascii') + b'\n'
        self.ser.write_timeout = self._remaining(deadline)
        if self.ser.write(packet) != len(packet):
            raise OSError('short serial write; outcome unknown')
        while True:
            line = self._line(deadline)
            if line.startswith((b'[rt] ready', b'[BOOT]', b'ESP-ROM:', b'rst:')):
                raise RuntimeError('device reset; outcome unknown')
            if not line.startswith(prefix):
                continue
            result = line[len(prefix):]
            if result == b'OK':
                self._remaining(deadline)
                return
            if result.startswith(b'ERR '):
                raise RuntimeError(result[4:].decode('ascii', 'replace'))
            if not result.startswith(b'DATA '):
                raise RuntimeError('malformed remote reply; outcome unknown')
            yield result[5:]

    def _transaction(self, command, wait, consume):
        if not math.isfinite(wait) or wait <= 0:
            raise ValueError('timeout must be positive and finite')
        with self.lock:
            deadline = time.monotonic() + wait
            try:
                # Every operation starts with a fresh challenge, even after a
                # timeout. Never replay a command whose outcome is unknown.
                ready = list(self._responses('ping', deadline))
                if len(ready) != 1 or not re.fullmatch(rb'pong [0-9]+', ready[0]):
                    raise RuntimeError('device not ready')
                return consume(self._responses(command, deadline), deadline)
            finally:
                # Do not retain partial text, binary or unrelated trailing
                # replies across requests. The next challenge has its own ID.
                self.buf.clear()

    def send(self, command: str, wait: float = 8.0, quiet: bool = False) -> list[str]:
        _validate(command)
        if command.split()[0].lower() in ('capture', 'snapshot'):
            raise ValueError('use Link.capture for binary commands')

        def collect(responses, deadline):
            lines = []
            for data in responses:
                lines.append(data.decode('ascii'))
                if not quiet:
                    print('[rt]', lines[-1])
            return lines
        return self._transaction(command, wait, collect)

    def capture(self, name: str, outdir: str, timeout: float = 20.0) -> str:
        if not re.fullmatch(r'[A-Za-z0-9_-][A-Za-z0-9_.-]{0,63}', name):
            raise ValueError('invalid capture name')

        def receive(responses, deadline):
            begin = next(responses, b'')
            if not begin.startswith(b'capture begin '):
                raise RuntimeError('missing capture begin')
            header = self._line(deadline)
            if not header:
                header = self._line(deadline)
            match = WMSHOT_RE.fullmatch(header)
            if not match or header != b'<<<WMSHOT ' + begin.removeprefix(b'capture begin ') + b'>>>':
                raise RuntimeError('invalid WMSHOT header')
            shot, width, height, count = match.groups()
            w, h, size = int(width), int(height), int(count)
            if (shot != name.encode() or not 0 < w <= 1024 or not 0 < h <= 1024
                    or size != BMP_HDR_BYTES + ((w + 1) // 2 * 4) * h):
                raise RuntimeError('invalid capture identity or size')
            frame = self._exact(size, deadline)
            trailer = b'\n<<<WMEND>>>\n'
            if self._exact(len(trailer), deadline) != trailer:
                raise RuntimeError('invalid capture trailer')
            expected = f'capture end name={name} crc32={zlib.crc32(frame):08x}'.encode()
            if list(responses) != [expected]:
                raise RuntimeError('missing completion or bad capture checksum')
            return _save_frame(frame, name, w, h, outdir)
        return self._transaction('capture ' + name, timeout, receive)


def _validate(command):
    if not re.fullmatch(r'[!-~][ -~]{0,234}', command):
        raise ValueError('expected one printable ASCII command (235 bytes maximum)')
    verb, _, text = command.partition(' ')
    if verb.lower() in ('type', 'text') and not 1 <= len(text) <= 199:
        raise ValueError('type requires 1..199 printable ASCII bytes')


def _save_frame(frame: bytes, name: str, w: int, h: int, outdir: str) -> str:
    """Convert only the exact RGB565 layout emitted by the controller."""
    width, height = w, h
    row_bytes = ((width + 1) // 2) * 4
    size = row_bytes * height
    expected = struct.pack('<2sI4xIIIIHHIIii8xIII', b'BM', BMP_HDR_BYTES + size,
                           BMP_HDR_BYTES, 40, w, h, 1, 16, 3, size, 2835, 2835,
                           0xf800, 0x07e0, 0x001f)
    if frame[:BMP_HDR_BYTES] != expected or len(frame) != size + BMP_HDR_BYTES:
        raise RuntimeError('invalid RGB565 BMP layout')
    pixels = frame[BMP_HDR_BYTES:]

    rgb = bytearray(width * height * 3)
    for row in range(height):
        src_y = height - 1 - row            # BMP rows are bottom-up
        base = src_y * row_bytes
        dst = row * width * 3
        for x in range(width):
            v = pixels[base + x * 2] | (pixels[base + x * 2 + 1] << 8)
            r = ((v >> 11) & 0x1F) * 255 // 31
            g = ((v >> 5) & 0x3F) * 255 // 63
            b = (v & 0x1F) * 255 // 31
            rgb[dst + x * 3] = r
            rgb[dst + x * 3 + 1] = g
            rgb[dst + x * 3 + 2] = b

    os.makedirs(outdir, exist_ok=True)
    try:
        from PIL import Image
        path = os.path.join(outdir, f"{name}.png")
        Image.frombytes("RGB", (width, height), bytes(rgb)).save(path)
        return path
    except ImportError:
        path = os.path.join(outdir, f"{name}.ppm")
        with open(path, "wb") as f:
            f.write(b"P6\n%d %d\n255\n" % (width, height))
            f.write(rgb)
        return path


def main() -> int:
    ap = argparse.ArgumentParser(description="wadamesh remote-test client")
    ap.add_argument("-p", "--port", required=True,
                    help="serial port or pyserial URL (socket://host:port)")
    ap.add_argument("-b", "--baud", type=int, default=115200)
    ap.add_argument("-w", "--wait", type=float, default=8.0,
                    help="command deadline in seconds (default 8)")
    ap.add_argument("-o", "--outdir", default="shots", help="screenshot directory")
    ap.add_argument("-i", "--interactive", action="store_true")
    ap.add_argument("command", nargs=argparse.REMAINDER,
                    help="controller command + args (e.g. 'nav home')")
    args = ap.parse_args()

    def execute(line, argv=None):
        _validate(line)
        parts = argv if argv is not None else line.split()
        if parts[0].lower() in ('capture', 'snapshot'):
            capture = argparse.ArgumentParser(prog='rt capture')
            capture.add_argument('name', nargs='?', default='rt')
            capture.add_argument('-o', '--outdir', default=args.outdir)
            opts = capture.parse_args(parts[1:])
            print('saved:', link.capture(opts.name, opts.outdir))
        else:
            link.send(line, wait=args.wait)

    link = Link(args.port, args.baud)
    try:
        if args.interactive or not args.command:
            while True:
                try:
                    line = input('rt> ')
                    if line:
                        execute(line)
                except EOFError:
                    return 0
                except (RuntimeError, ValueError, TimeoutError) as error:
                    print(f'rt: {error}', file=sys.stderr)
        else:
            execute(' '.join(args.command), args.command)
        return 0
    except (RuntimeError, ValueError, OSError) as error:
        print(f'rt: {error}', file=sys.stderr)
        return 2
    finally:
        link.close()


if __name__ == "__main__":
    sys.exit(main())