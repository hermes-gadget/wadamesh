import struct
import sys
import tempfile
import unittest
import zlib
from pathlib import Path
from unittest.mock import Mock, patch
from typing import Callable

import rt


class Wire:
    def __init__(self):
        self.rx = bytearray()
        self.writes = []
        self.chunk = 4096
        self.time = 0
        self.timeout = 0.0
        self.reply: Callable[[bytes], bytes] = lambda prefix: prefix + b'OK\n'

    def write(self, data):
        self.writes.append(data)
        _, tag, command = data.split(b' ', 2)
        prefix = b'[rt] ' + tag + b' '
        if command == b'ping\n':
            self.rx += prefix + b'DATA pong 123\r\n' + prefix + b'OK\r\n'
        else:
            self.rx += self.reply(prefix)
        return len(data)

    @property
    def in_waiting(self):
        return len(self.rx)

    def read(self, n):
        n = min(self.chunk, n)
        if not self.rx:
            self.time += self.timeout
        data = bytes(self.rx[:n])
        del self.rx[:n]
        return data

    def close(self):
        pass


def bmp():
    return struct.pack('<2sI4xIIIIHHIIii8xIII', b'BM', 70, 66, 40, 2, 1, 1, 16,
                       3, 4, 2835, 2835, 0xf800, 0x7e0, 31) + b'\x00\xf8\x0a\x00'


def capture(prefix):
    meta = b'name=home w=2 h=1 bytes=70'
    return (prefix + b'DATA capture begin ' + meta + b'\r\n\n<<<WMSHOT ' + meta + b'>>>\n'
            + bmp() + b'\n<<<WMEND>>>\n' + prefix + b'DATA capture end name=home crc32='
            + b'%08x' % zlib.crc32(bmp()) + b'\n' + prefix + b'OK\n')


class Transactions(unittest.TestCase):
    def setUp(self):
        self.wire = Wire()
        serial = Mock()
        for ctx in (patch.object(rt, 'serial', serial), patch.object(rt.time, 'monotonic', lambda: self.wire.time)):
            ctx.start()
            self.addCleanup(ctx.stop)
        serial.serial_for_url.return_value = self.wire
        self.link = rt.Link('fake')

    def test_invalid_never_writes(self):
        for text in ('a\nb', 'x\r', 'a\0b', 'a\tb', 'é', 'x'*200):
            with self.assertRaises(ValueError):
                self.link.send('type ' + text)
            with self.assertRaises(ValueError):
                self.link.capture(text, '.')
        self.assertFalse(self.wire.writes)

    def test_wrong_id_progress_silence_and_recovery(self):
        self.wire.reply = lambda p: b'[rt] stale OK\n' + p + b'DATA type done\n' + p + b'OK'
        with self.assertRaises(TimeoutError):
            self.link.send('type hello', wait=.25, quiet=True)
        self.assertEqual(self.wire.time, .25)
        self.wire.reply = lambda p: p + b'DATA awake\n' + p + b'OK\n'
        self.assertEqual(self.link.send('wake', quiet=True), ['awake'])
        self.assertEqual([w.split(b' ', 2)[2] for w in self.wire.writes],
                         [b'ping\n', b'type hello\n', b'ping\n', b'wake\n'])

    def test_reset_and_busy_are_failures(self):
        for reply in (lambda p: p + b'ERR busy\n', lambda p: b'[rt] ready build=foo\n' + p + b'OK\n'):
            self.wire.reply = reply
            with self.assertRaises(RuntimeError):
                self.link.send('tap 1 2')

    def test_cli_rejection(self):
        self.wire.reply = lambda p: p + b'ERR bad target\n'
        with patch.object(sys, 'argv', ['rt', '-p', 'fake', 'nav', 'bad']):
            self.assertNotEqual(rt.main(), 0)

    def test_capture_pixels(self):
        self.wire.reply = capture
        with tempfile.TemporaryDirectory() as d, patch.dict(sys.modules, {'PIL': None}):
            for self.wire.chunk in (1, 7, 4096):
                path = self.link.capture('home', d)
                self.assertEqual(Path(path).read_bytes(), b'P6\n2 1\n255\n\xff\0\0\0\0R')
                self.assertFalse(self.link.buf)

    def test_bad_capture_never_saved(self):
        with tempfile.TemporaryDirectory() as d:
            for old, new in [(b'home', b'away'), (b'WMEND', b'XWMEND'), (bmp(), bmp()[:-1]+b'x')]:
                self.wire.reply = lambda p: capture(p).replace(old, new)
                with self.assertRaises(RuntimeError):
                    self.link.capture('home', d)
            self.wire.reply = lambda p: p + b'ERR no buffer\n'
            with self.assertRaisesRegex(RuntimeError, 'no buffer'):
                self.link.capture('home', d)
            self.assertFalse(list(Path(d).iterdir()))
    def test_exact_wire_and_preserved_spaces(self):
        tags = ['123456789abcdef0', '0123456789abcdef']
        with patch.object(rt.secrets, 'token_hex', side_effect=tags):
            self.link.send('type   A  ', quiet=True)
        self.assertEqual(self.wire.writes, [b'rt 123456789abcdef0 ping\n',
                                           b'rt 0123456789abcdef type   A  \n'])

    def test_failed_handshake_prevents_mutation(self):
        with patch.object(self.wire, 'write', side_effect=lambda data: len(data)) as write:
            with self.assertRaises(TimeoutError):
                self.link.send('nav home', wait=.2)
            self.assertEqual(write.call_count, 1)
            self.assertTrue(write.call_args.args[0].endswith(b' ping\n'))

    def test_late_result_and_disconnect(self):
        def late(prefix):
            self.wire.time += .5
            return prefix + b'OK\n'
        self.wire.reply = late
        with self.assertRaises(TimeoutError):
            self.link.send('wake', wait=.4)
        with patch.object(self.wire, 'read', side_effect=OSError('disconnected')):
            with self.assertRaises(OSError):
                self.link.send('wake')
        self.assertEqual(len(self.wire.writes), 3)

    def test_capture_cli_output(self):
        self.wire.reply = capture
        with tempfile.TemporaryDirectory() as d, patch.dict(sys.modules, {'PIL': None}):
            with patch.object(sys, 'argv', ['rt', '-p', 'fake', 'capture', 'home', '-o', d]):
                self.assertEqual(rt.main(), 0)
            self.assertTrue((Path(d) / 'home.ppm').is_file())

    def test_reject_corrupt_layout_even_with_correct_crc(self):
        for offset in (2, 10, 18, 22, 28, 30, 54, 58, 62):
            data = bytearray(bmp())
            data[offset] ^= 1
            with self.assertRaises(RuntimeError):
                rt._save_frame(bytes(data), 'bad', 2, 1, '.')
