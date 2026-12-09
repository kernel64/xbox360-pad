# xbox360-pad

Pico W firmware that the Xbox 360 sees as a **wired Xbox 360 controller**, driven from the PC over Wi-Fi:

- **Power on** the console from standby (the wake signal a genuine wired controller sends).
- **Press buttons, move sticks and triggers** for test automation (dashboard navigation, in-game input).

It is meant to be driven by [xbox360-mcp](../xbox360-mcp) (`xbox_power` / `xbox_pad`), or by hand with `tools/padctl.py`.

## How it works

| Part | Where | Notes |
|---|---|---|
| XInput device (045E:028E descriptors, 4 interfaces) | `src/xinput.c` | TinyUSB application class driver; only the gamepad endpoints are opened |
| Controller authentication (XSM3) | `src/xinput.c` + `external/libxsm3` | the console sends control requests 0x81-0x87; the crypto runs in the main loop, not in the USB callback |
| Standby wake | `xinput_wake()` | D+ low / D- high for ~11 ms while the console is off. A 360 in standby is not a normal USB suspend, so USB remote wakeup does not apply |
| Wi-Fi, TCP commands, UDP discovery | `src/net.c` | lwIP raw API, poll mode (single loop, no RTOS) |
| Pad state, timed presses | `src/pad.c` | |

**Wake limitation (from OGX-Mini's tests):** the console must have been turned on at least once with the pad plugged in since it got mains power. After a power cut, use the front power button once.

The board LED: fast blink = no Wi-Fi, slow blink = Wi-Fi up and console off, solid = console on.

## Protocol

TCP port **3600**, one text command per line, one reply line (`ok ...` or `err ...`). One client at a time; a new connection replaces the old one. When the client disconnects, what it left **held** (hold, sticks, triggers) is released; timed presses finish.

| Command | Effect |
|---|---|
| `ping` | `ok pong` |
| `state` | `ok version=... console=off\|on\|suspended auth=yes\|no led=0x.. wifi=up ip=... rssi=... buttons=0x.... mounts= auths= wakes= uptime=` |
| `wake` | wake signal; `err console is already on` when it is on |
| `guide [ms]` | console off: wake signal; console on: press Guide (150 ms by default) |
| `press <btn[+btn]> [ms]` | press then release after ms (100 by default, 30000 max) |
| `hold <btn[+btn]>` / `release [btn[+btn]\|all]` | hold until released (or until the client disconnects) |
| `stick <l\|r> <x> <y>` | -32768..32767, y up is positive |
| `trigger <l\|r> <0-255>` | |
| `neutral` | everything released and centred |
| `log [clear]` | the firmware log (lines separated by `\|`) |
| `reboot` | restart the Pico |

Buttons: `a b x y lb rb ls rs start back guide up down left right`.

UDP port **3601**: send `xbox360-pad?` (broadcast), the pad answers `xbox360-pad <ip> <version>`.

```
python tools/padctl.py discover
python tools/padctl.py --host 192.168.1.50 state
python tools/padctl.py guide
python tools/padctl.py press a
python tools/padctl.py log
```

## Build

Toolchain (Windows, no install needed beyond these folders): Pico SDK 2.3.1, Arm GNU Toolchain 14.2, prebuilt `picotool` and `pioasm` from [pico-sdk-tools](https://github.com/raspberrypi/pico-sdk-tools), CMake and Ninja (`uv tool install cmake ninja`). `build.sh` defaults to `E:/tools/pico/...`; override with `PICO_SDK_PATH`, `PICO_TOOLCHAIN_PATH`, `picotool_DIR`, `pioasm_DIR`.

```
git submodule update --init
cp wifi.local.cmake.example wifi.local.cmake   # fill in the SSID and password (gitignored)
./build.sh                                     # -> build/xbox360_pad.uf2
```

Flash: hold BOOTSEL while plugging the Pico W into the PC, copy `build/xbox360_pad.uf2` to the `RPI-RP2` drive. Then plug it into the console.

Logs: UART0 (GP0 TX, GP1 RX, 115200) or the `log` command.

## Credits and licences

- This firmware: MIT (see `LICENSE`).
- [libxsm3](https://github.com/InvoxiPlayGames/libxsm3) (InvoxiPlayGames, oct0xor, sanjay900): LGPL-2.1-or-later, used unmodified as a submodule; its ExCrypt files are BSD-3-Clause. Pinned to `7f1b78c`: later commits do not compile (`state` declared twice in `excrypt_sha.c`).
- [OGX-Mini 2026](https://github.com/MegaCadeDev/OGX-Mini-2026) (MIT): the XInput descriptors, the XSM3 request flow and the measured standby wake signal were adapted from its XInput driver.
- [joypad-os](https://github.com/joypad-ai/joypad-os) (Apache-2.0): origin of OGX-Mini's XInput descriptors and XSM3 flow.
