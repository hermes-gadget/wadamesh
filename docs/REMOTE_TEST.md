# Remote-test controller (wadamesh-remote fork)

A serial control surface for the touch UI, ported from SigurdOS's
`SIGURDOS_REMOTE_TEST` build. It exists so a host can drive a real T-Deck the way
the SigurdOS hardware-test harness does: navigate, tap, type, read status, dump
the widget tree, change radio params, and pull screenshots — no hands on the
device.

Everything lives behind `-D WADAMESH_REMOTE_TEST=1`; release builds are
byte-for-byte the upstream behaviour.

- Firmware module: `src/remote_test/`
- Host client: `tools/remote_test/rt.py`
- Build env: `LilyGo_TDeck_companion_radio_touch_remote`
- Parser selftest: `tools/remote_test/parser_selftest.cpp`

## Build and flash

```bash
pio run -e LilyGo_TDeck_companion_radio_touch_remote
```

The T-Deck needs the usual NVS-preserving 4-component chain (bootloader /
partitions / boot_app0 / firmware at `0x0 / 0x8000 / 0xe000 / 0x10000`) —
flashing the merged image 0xFF-pads and wipes saved Wi-Fi credentials.

## Host client

```bash
pip install pyserial pillow           # pillow optional (PPM fallback)
./tools/remote_test/rt.py -p /dev/ttyACM0 status
./tools/remote_test/rt.py -p socket://hermes-portable:2000 nav home
./tools/remote_test/rt.py -p /dev/ttyACM0 tap 160 120
./tools/remote_test/rt.py -p /dev/ttyACM0 type "hello mesh"
./tools/remote_test/rt.py -p /dev/ttyACM0 capture home -o shots/
./tools/remote_test/rt.py -p /dev/ttyACM0 -i
```

`-p` accepts any pyserial URL, so the same tool works over a `ser2net` bridge.

## Commands

| Command | Effect |
|---|---|
| `help`, `?` | Command list |
| `ping` | `pong <uptime_ms>` |
| `version` | Controller build stamp |
| `screen` | Current tab / count / screen-off / lock state |
| `nav <0..N\|chats\|contacts\|home\|map\|sensors\|settings>` | Switch bottom tab |
| `tab next\|prev` | Cycle tabs |
| `back` | Go to Home |
| `tap <x> <y> [hold_ms]` | Pointer press/release through the web-pointer indev |
| `key <enter\|backspace\|esc\|tab\|up\|down\|left\|right\|space\|delete>` | One key via the hardware-key path |
| `type <ascii text>` | Type printable ASCII (3 chars/loop pass) |
| `status` | Heap, PSRAM, uptime, tab, lock state, radio params |
| `tree`, `widgets` | Bounded LVGL widget tree (class, pos, size, flags) |
| `capture [name]` | 16-bit BMP screenshot over serial (`<<<WMSHOT>>>` framing) |
| `setrf <freq> <bw> <sf> <cr> <dbm>` | Apply + persist radio params |
| `display on\|off` | Wake / soft-sleep the panel |
| `lock`, `unlock`, `wake` | Screen lock controls |
| `reboot` | Restart |

### Tagged transactions

Use the client and remote firmware from the same revision. Bare console commands
still work, but the client will not send actions to old, untagged firmware.
Before each command it sends `rt <id> ping` with a fresh 16-digit lowercase hex
ID and requires both `[rt] <id> DATA pong <uptime_ms>` and `[rt] <id> OK`.
The action has a different ID. `DATA` is progress; only a matching terminal
`OK` succeeds. `ERR <reason>` fails, including when another UI job is pending.
A tap waits for LVGL to sample both press and release. Typing acknowledges
injection through the keyboard shim, not what a focused widget does with it.
For a restart, `OK` acknowledges acceptance before reset, not boot completion.

`-w` sets the command deadline including readiness (default 8 seconds); capture
has its own 20-second deadline. A reset, disconnect or timeout can leave the
outcome unknown. Inspect state before repeating an operation. No action is
retried. Calls on one Link are serialized; do not share a port across clients.

### Input safety

One dispatcher owns USB input. It recognizes `<` plus a little-endian 16-bit
length at a frame boundary and passes only complete frames to the companion
reader. It drops oversized frames and discards bad text through CR/LF. A one-
second idle gap expires incomplete frames and partial text. USB Files and CLI
rescue take precedence and cancel pending remote work.

Commands are printable ASCII, up to 235 bytes before the tag is added. `type`
accepts 1–199 printable bytes after one separator, preserving edge spaces.
Multiline text is not supported. Capture names are 1–64 ASCII letters, digits,
underscores, hyphens or dots, with no leading dot. `setrf` requires 400–960 MHz,
an SX1262 bandwidth (7.8, 10.4, 15.6, 20.8, 31.25, 41.7, 62.5, 125, 250 or
500 kHz), SF 5–12, CR 5–8 and power from −9 dBm to the board maximum.

### Capture format

`capture` arms the firmware's existing screenshot mirror (`g_shot_buf`), forces
a full redraw, then streams a 16-bit BI_BITFIELDS BMP:

```
<<<WMSHOT name=<name> w=320 h=240 bytes=<n>>>
<BMP header + bottom-up RGB565 rows>
<<<WMEND>>>
```

The existing WMSHOT frame is unchanged. A tagged `capture begin` precedes it;
`capture end name=<name> crc32=<8 hex digits>` follows it, then terminal `OK`.
The CRC-32 covers the entire BMP including row padding. The client checks the
name, size, RGB565 layout, exact trailer and checksum before saving PNG or PPM.

## Upstream touch points

Keep the `[wadamesh-remote]` hooks in `src/main.cpp`, `src/ui-touch/UITask.h`
and `.cpp`, `src/MyMesh.h` and `.cpp`, and
`src/helpers/esp32/MultiTransportCompanionInterface.cpp`. The last hook routes
companion USB reads through a complete-frame stream, not the physical port.
The remote build environment is in `platformio.ini`.

Rebase:

```bash
git fetch upstream
git rebase upstream/main
scripts/rebase-upstream.sh      # verifies the hooks survived, then builds
```

If a hook conflicts, keep upstream's code and re-add the fenced block — the
blocks are self-contained and do not reorder upstream logic.

## Verification

Offline controller tests (no serial port or Python dependencies required):

```bash
python3 -B -m unittest discover -s tools/remote_test
g++ -std=c++17 tools/remote_test/parser_selftest.cpp -o "$TMPDIR/rt-parser" && "$TMPDIR/rt-parser"
g++ -std=c++17 -I src test/test_remote_usb.cpp -o "$TMPDIR/rt-usb" && "$TMPDIR/rt-usb"
bash scripts/run-host-tests.sh
```

- Firmware build: `pio run -e LilyGo_TDeck_companion_radio_touch_remote`
- On-device: flash, open the serial console, `help` → `screen` → `nav home` →
  `capture boot` and confirm the PNG matches the panel.