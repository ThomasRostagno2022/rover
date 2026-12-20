# Desk Air Display: handoff for a local Claude Code session

You are on the user's Windows PC, in the folder that holds the `DeskAirDisplay` sketch. The display is plugged in over USB. Your job: compile, upload, read the serial output and fix issues, so the user only has to look at the screen.

## The project
- Board: Elecrow CrowPanel Advance 4.3" (ESP32-S3-WROOM-1-N16R8, 800x480 RGB panel, GT911 touch, V1.3). Elecrow examples: github.com/Elecrow-RD/CrowPanel-Advance-4.3-HMI-ESP32-S3-AI-Powered-IPS-Touch-Screen-800x480
- Sketch folder `DeskAirDisplay/`: `DeskAirDisplay.ino` (main), `LGFX_CrowPanel43.h` (display driver; keep `freq_write = 16000000`; 12 MHz made the panel show its colour test pattern), `fonts_vlw.h` (generated smooth fonts), `secrets.h` (user's Wi-Fi + Claude API key: **never print, copy or commit it**).
- Source of truth: GitHub `thomasrostagno2022/rover`, branch `claude/festive-ramanujan-3t8b24`, folder `firmware/` (also `firmware/README.md` with all error codes).
- Features: CO2 (Adafruit SCD-41 at 0x62) ring gauge, Hudson Square weather (Open-Meteo), Claude note hourly 7 AM-9 PM ET (model claude-sonnet-5-5), quiet hours 9 PM-7 AM, timer via touch or knob (Adafruit seesaw encoder at 0x36), chime on SPK, diagnostics screen (tap Wi-Fi icon), error codes W/N/T/E/C/H.
- Not yet connected: SCD-41 and knob (H10/H20 are expected until they arrive). I2C-OUT is the right-most of the three top 4-pin sockets (SCL, SDA, 3V3, GND - standard Grove order).
- Open items: slight backlight flicker at dim levels (test BACKLIGHT_DAY / BACKLIGHT_NIGHT_WAKE = 0); confirm colours of the new home screen on the real panel.

## Build settings (verified to compile with esp32 core 3.3.12)
FQBN: `esp32:esp32:esp32s3:FlashSize=16M,PSRAM=opi,PartitionScheme=app3M_fat9M_16MB`
Libraries: LovyanGFX (1.3.x), Adafruit seesaw Library, ArduinoJson 7.

## Commands (PowerShell)
The Arduino IDE ships arduino-cli at:
`& "C:\Program Files\Arduino IDE\resources\app\lib\backend\resources\arduino-cli.exe"`
(or install it: `winget install ArduinoSA.CLI`).

```powershell
$cli = "C:\Program Files\Arduino IDE\resources\app\lib\backend\resources\arduino-cli.exe"
$fqbn = "esp32:esp32:esp32s3:FlashSize=16M,PSRAM=opi,PartitionScheme=app3M_fat9M_16MB"
& $cli board list                                   # find the COM port (CH340 / USB-SERIAL)
& $cli compile --fqbn $fqbn DeskAirDisplay
& $cli upload  --fqbn $fqbn -p COM5 DeskAirDisplay   # use the port from board list
& $cli monitor -p COM5 -c baudrate=115200           # Ctrl+C to stop
```
Close the Arduino IDE's Serial Monitor first: only one program can use the port.
If upload says "Failed to connect": hold BOOT, tap RESET, release BOOT, upload again.

## Serial commands (type into the monitor, Enter)
`claude` (ask for a note now, even in quiet hours), `context` (what Claude receives), `weather`, `diag`, `chime`, `reboot`.
v1.5 adds: `week` (print the stored CO2 history), `coach` (run the air coach now; it needs 12 h of data), `break` (ask for a break idea as if a 25-minute timer ended), `ask1` to `ask4` (the four tap-to-ask questions).

## Healthy start-up looks like
`Board controller ok, touch ok`, `Speaker ready`, `I2C devices: 0x30 0x5D ...`, `Using Wi-Fi settings from secrets.h`, then `Weather updated`; after `claude`: `Claude HTTP 200` and `Note: ...`.
