# DOOM on an ESP32-S3 touch screen, played with a PS4 controller

- `doom_esp32s3/`: DOOM for the VIEWE **UEDX17320019E-WB-A** (ESP32-S3, 1.9" 320x170, 8 MB PSRAM, 16 MB flash).
  It uses [doomgeneric](https://github.com/ozkl/doomgeneric) (GPLv2) and runs at 320x200, squashed to 320x170. No sound (the board has no speaker).
- `controller_bridge/`: runs on a second, **original ESP32** (not S2/S3/C3: the DualShock 4 needs Bluetooth Classic).
  It reads the controller and broadcasts its state to the S3 over ESP-NOW (WiFi, no router, no wires).

```
DualShock 4 ))) Bluetooth ))) ESP32 (bridge) ))) ESP-NOW ))) ESP32-S3 (screen)
```

No wiring between the boards: just power each one (USB or any 5V supply).
The S3 prints `controller link: N packets` on its USB serial port every 5 s (about 250 per 5 s when the bridge is on).

## Tested with

Arduino IDE, esp32 core **2.0.17**, GFX Library for Arduino **1.4.7**. The bridge carries its own copy of
PS4-esp32 **2.1** (aed3) in `controller_bridge/src/PS4Controller`, so the installed PS4Controller library is not used.
Runs on the hardware: DOOM plays, and the DualShock 4 connects to the bridge.

## 1. Flash the S3 (DOOM)

Tools menu:

| Setting | Value |
| --- | --- |
| Board | ESP32S3 Dev Module |
| CPU Frequency | 240MHz (WiFi) |
| Flash Mode | QIO 80MHz |
| Flash Size | **16MB (128Mb)** |
| PSRAM | **OPI PSRAM** |
| Partition Scheme | any (the sketch's own `partitions.csv` replaces it) |

Upload `doom_esp32s3/doom_esp32s3.ino`. If the upload doesn't start, hold **BOOT**, press **RST** and release BOOT.

## 2. Flash the WAD (game data)

The game data is not in this repository. Use `doom1.wad` (the free shareware episode), or your own `doom.wad`.
For `doom2.wad`, change `WAD_NAME` in `doom_esp32s3.ino` to `"doom2.wad"`. The WAD partition is 12 MB.

Flash it to address `0x400000` (it stays there across sketch uploads). Run this in PowerShell, replacing `COM5` with your port:

```powershell
& "$env:LOCALAPPDATA\Arduino15\packages\esp32\tools\esptool_py\4.5.1\esptool.exe" --chip esp32s3 --port COM5 --baud 921600 write_flash 0x400000 doom1.wad
```

Or use `tools/flash_download_tool` with `doom1.wad` @ `0x400000`.
If the WAD is missing, the screen tells you so instead of starting.

## 3. Flash the bridge ESP32

Board **ESP32 Dev Module**, Partition Scheme **Huge APP (3MB No OTA/1MB SPIFFS)**
(Bluetooth + WiFi make the sketch 1.47 MB, too big for the default). Upload `controller_bridge/controller_bridge.ino`.

### Pairing the DualShock 4

A DS4 only connects to the Bluetooth MAC it is paired with.

1. Open Serial Monitor (115200). The bridge prints its own `Bluetooth MAC: xx:xx:...` (this bridge: `d4:8c:49:e4:89:1e`).
2. Connect the controller to the PC by USB and write that MAC into it as "Master" with **SixaxisPairTool**.
3. Unplug the USB cable and press the PS button.

Borrowing another device's MAC via `PS4_HOST_MAC` did not work here: the controller still held the pairing key of the
old device. Leave `PS4_HOST_MAC` empty.

After pressing PS, Serial Monitor prints `Controller connected` and the light bar stops flashing.

## Controls

| DualShock 4 | DOOM |
| --- | --- |
| Left stick | move forward/back, strafe |
| Right stick (left/right) | turn |
| D-pad | forward/back, turn, menu navigation |
| R2 / R1 | fire |
| ✕ Cross | use / open doors, menu select, "yes" in prompts |
| ▢ Square / L2 | run (hold) |
| ◯ Circle | next weapon |
| L1 | previous weapon |
| △ Triangle | automap |
| Options | menu |

If the bridge goes quiet for 0.5 s (out of range, bridge off), every key is released so the player stops.

## Limits

- No saves or config: there is no writable file system. Saving from the menu restarts the board.
- No sound.
- Input can freeze for up to a few seconds. The bridge has one radio for both Bluetooth (controller) and
  ESP-NOW, and while the DS4 is connected Bluetooth takes most of the airtime: the bridge reports packets as
  sent that the S3 never receives. Two wires (bridge GPIO17 → S3 GPIO18, GND ↔ GND) with a UART link would fix
  this, but the wireless link was kept by choice.
- Quitting from the menu restarts the board.

## Changes to doomgeneric

Desktop backends (`doomgeneric_*.c`, SDL/Allegro sound) are removed. In `r_plane.c`, `visplanes` (85 KB) is heap-allocated
instead of static, because Doom's static arrays did not fit the S3's internal RAM.
`build_opt.h` builds Doom in 8-bit palette mode at 320x200.
