# BewerbsTimer Firmware

ESP32 firmware for a simple timing system used for Feuerwehr Bewerb trainings.

Designed to be used with [BewerbsTimer](https://github.com/jakld/bewerbs-timer-kmp).

## Project

- Board: `adafruit_feather_esp32_v2`
- Framework: Arduino
- Build system: PlatformIO

## Wiring

![Schaltplan](docs/schaltplan.svg)

| Pin | Connected to |
|---|---|
| GPIO 27 | Push button to GND (start / stop / long press = reset) |
| EN | On/off toggle switch to GND (hardware, no firmware involved) |
| GPIO 35 | LiPo voltage via the board's 1:2 divider (on-board, no wiring); the app asks for it every 30 s (`getBattery` → `battery` in mV) |

**On/off switch:** between EN and GND. Closed = off: EN low disables the board's 3.3 V regulator, so the
ESP32 is completely unpowered; open = on (EN has a pull-up on the board). The LiPo charger is not behind that
regulator, so the battery still charges over USB while switched off. Switching on boots the ESP32 fresh (a run
in progress is lost).

**Push button while the timer runs:** every press is the stop, timestamped at the first contact, however
long it is held; a long press there does not reset.

## Build

Install PlatformIO, then run:

```bash
pio run              # build
pio run -t upload    # flash
```

**Wi-Fi:** the timer opens the access point `BewerbsTimer` with the default passphrase `bewerbstimer`. It is
public, so set your own: copy `include/secrets.example.h` to `include/secrets.h` (gitignored) and change it. The
app does not need to know it; you enter it in the phone's Wi-Fi settings.

## Structure

- `src/` application code
- `include/` shared headers
- `lib/` local libraries
- `test/` test project files

## License

[GPL-3.0](LICENSE)
