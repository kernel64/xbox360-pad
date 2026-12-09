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

TCP port **3600**, one text command per line, one reply line (`ok ...` or `err ...`). Up to 4 clients at once (when full, the idlest is replaced); TCP keep-alive drops a vanished PC in about 16 s. When the client that last changed the inputs disconnects, what it left **held** (hold, sticks, triggers, `set`) is released; timed presses and sequences finish. A client that only reads (`state`, `rumble`) never releases anything.

| Command | Effect |
|---|---|
| `ping` | `ok pong` |
| `state` | `ok version=... console=off\|on\|suspended auth=yes\|no player=0-4 led=0x.. wifi=up ip=... rssi=... buttons=0x.... lt= rt= ls=x,y rs=x,y rumble=L,R rumble_last=<id> seq=idle\|i/n mounts= auths= wakes= uptime=` |
| `wake` | wake signal; `err console is already on` when it is on |
| `guide [ms]` | console off: wake signal; console on: press Guide (150 ms by default) |
| `press <btn[+btn]> [ms]` | press then release after ms (100 by default, 30000 max) |
| `hold <btn[+btn]>` / `release [btn[+btn]\|all]` | hold until released (or until the client disconnects) |
| `stick <l\|r> <x> <y>` | -32768..32767, y up is positive |
| `trigger <l\|r> <0-255>` | |
| `neutral` | everything released and centred (stops a sequence) |
| `set <fields>` | the whole pad at once, in one USB report; what is not given is released / centred |
| `seq <fields> <ms>; <fields> <ms>; ...` | plays each step for its duration, timed by the Pico (no Wi-Fi jitter), then neutral; 64 steps, 600 s max |
| `seq stop` | stops the sequence, neutral |
| `rumble [since_id]` | vibration sent by the console: `ok now=<ms> last=<id> cur=L,R lost=0\|1 n=<k> <id>:<t_ms>:<L>:<R> ...` (one event per change, 64 kept; L = large motor, R = small, 0-255) |
| `log [clear]` | the firmware log (lines separated by `\|`) |
| `reboot` | restart the Pico |
| `ota <size> <crc32 hex>` | then `<size>` bytes of `.bin`: firmware update over Wi-Fi (use `padctl.py ota`) |

Buttons: `a b x y lb rb ls rs start back guide up down left right`.
Fields (`set`, `seq`): `btn[+btn]`, `none`, `lt=0-255`, `rt=0-255`, `ls=x,y`, `rs=x,y`; e.g. `seq a 100; none 50; a+b lt=255 ls=0,32767 300`.
`player` comes from the console's LED pattern and can change while running (a console plugin may move the pad).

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

First flash: hold BOOTSEL while plugging the Pico W into the PC, copy `build/xbox360_pad.uf2` to the `RPI-RP2` drive. Then plug it into the console.

Later updates go over Wi-Fi (firmware 0.3.0 and up), the Pico staying in the console:

```
python tools/padctl.py ota            # sends build/xbox360_pad.bin, waits for the pad to come back
```

The image goes to the upper half of the flash first and is checked there (CRC-32, same boot2, a real
vector table, the xbox360-pad marker); only then does a routine running from RAM copy it over the
firmware and reset (about 2 s). A transfer that fails or a rejected image changes nothing. A power cut
during those 2 s leaves a broken firmware: BOOTSEL + the `.uf2` always recovers it (the boot ROM can't
be erased). The firmware must stay under 1 MB. Rebooting re-enumerates the pad on the console:
reserve the console first if other sessions use it.

Logs: UART0 (GP0 TX, GP1 RX, 115200) or the `log` command.

## Credits and licences

- This firmware: MIT (see `LICENSE`).
- [libxsm3](https://github.com/InvoxiPlayGames/libxsm3) (InvoxiPlayGames, oct0xor, sanjay900): LGPL-2.1-or-later, used unmodified as a submodule; its ExCrypt files are BSD-3-Clause. Pinned to `7f1b78c`: later commits do not compile (`state` declared twice in `excrypt_sha.c`).
- [OGX-Mini 2026](https://github.com/MegaCadeDev/OGX-Mini-2026) (MIT): the XInput descriptors, the XSM3 request flow and the measured standby wake signal were adapted from its XInput driver.
- [joypad-os](https://github.com/joypad-ai/joypad-os) (Apache-2.0): origin of OGX-Mini's XInput descriptors and XSM3 flow.
