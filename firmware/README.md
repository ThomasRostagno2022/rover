# Desk Air Display firmware

Sketch: `DeskAirDisplay/` (open `DeskAirDisplay.ino` in the Arduino IDE).

## Claude features (v1.5)

- **Hourly note** (Sonnet 5.5): a short, specific note about your air, weather and timers. Double-tap Claude's panel to get a new one now.
- **Room-air coach** (Sonnet 5.5, once a day from 8 AM): the display keeps a week of CO2 history (15-minute averages, saved across restarts). Each morning Claude reads it and posts an "AIR COACH" card with one pattern it found, and can set a reminder for later today (for example "open the window at 2:30"). It needs at least 12 hours of data first.
- **Break ideas** (Haiku 5.5): when a timer of 10 minutes or more ends, a "BREAK" card suggests what to do with the break. At 6 PM the hourly note recaps the day's timers.
- **Tap to ask** (Haiku 5.5): tap Claude's panel once to open four buttons: *Go out now?*, *Air the room?*, *What to wear?*, *Break or keep going?*. The answer appears in about 5 seconds. Tap or press the knob to go back; it closes by itself after a minute.

Nothing runs in quiet hours (9 PM to 7 AM). Expected extra cost: well under $1 a month.

## Error codes

Errors show on the bottom line of the home screen. **Tap that line (or the weather strip) to open the Diagnostics screen**, which lists every part with a green or red dot. The same report prints to the Serial Monitor (115200 baud). Hold the screen for 5 seconds to reopen the Wi-Fi / API key setup.

| Code | Meaning | What to do |
|---|---|---|
| **W02** | Wi-Fi network not found | Check the name; use the 2.4 GHz network, not the "5G" one |
| **W03** | Wi-Fi password rejected | Re-enter the password (case-sensitive) in setup |
| **W04** | Couldn't join Wi-Fi (reason number shown) | Restart the router or move closer; send Claude the reason number |
| **W05** | Router security not supported | Router may be WPA3-only; enable WPA2/WPA3 mixed mode |
| **W06** | Wi-Fi signal lost | Move the display closer to the router |
| **N01** | Connected to Wi-Fi but no internet (technical error shown) | Check the internet works on another device; avoid guest networks with a sign-in page |
| **T01** | Clock not set, time server unreachable | Usually follows N01; check the internet |
| **E01** | Weather service error (HTTP code shown) | Temporary; it retries every 5 minutes |
| **E02** | Weather reply unreadable | Temporary; it retries |
| **C01** | No Claude API key saved | Hold the screen 5 s and enter the key |
| **C02** | API key rejected (401) | Key mistyped or deleted; create a new one in the Claude Console |
| **C03** | API key not allowed (403) | Check the key's workspace permissions |
| **C04** | Model not found (404) | Fix the model name in setup, e.g. `claude-sonnet-5-5` |
| **C05** | Rate or spend limit reached (429) | Waits and retries; raise the limit in the Console if it repeats |
| **C06** | Request rejected (400, message shown) | Send Claude the message |
| **C07** | Claude busy or server error (5xx/529) | Temporary; it retries in 10 minutes |
| **C08** | Claude unreachable | See N01 |
| **C09** | Claude declined this hour's request | Nothing to do; next hour tries again |
| **C10** | Claude's reply was unreadable | Temporary; it retries |
| **C11** | Out of API credit | Add credit in the Claude Console |
| **H01** | Board controller (0x30) missing | Press RESET; if it stays, the screen stays dark |
| **H02** | Touch controller (0x5D) missing | Press RESET |
| **H03** | No memory for the screen | Tools → PSRAM → OPI PSRAM, upload again |
| **H04** | Speaker didn't start | Check the Function Select switch is on MIC & SPK |
| **H10** | CO2 sensor not found (0x62) | Expected until it's plugged in; else reseat its cable |
| **H11** | CO2 sensor stopped answering | Reseat both sensor cables |
| **H20** | Knob not found (0x36) | Expected until it's plugged in; else reseat cable 4399 |

Wi-Fi reason numbers come from the ESP32 (e.g. 15 / 202 / 204 = password, 201 = network not found, 200 = signal lost).
