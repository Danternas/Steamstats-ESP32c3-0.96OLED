# Steam Stats for ESP32-C3 and 0.96" OLED

[![Build](https://github.com/Danternas/Steamstats-ESP32c3-0.96OLED/actions/workflows/build.yml/badge.svg)](https://github.com/Danternas/Steamstats-ESP32c3-0.96OLED/actions/workflows/build.yml)
[![Release](https://img.shields.io/github/v/release/Danternas/Steamstats-ESP32c3-0.96OLED)](https://github.com/Danternas/Steamstats-ESP32c3-0.96OLED/releases/latest)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)

A small desk display for your Steam profile. It rotates through three pages, each
with one large and two small stats that you choose in your browser.

Made to work with the 3D-printed case found on Maker's World [Steam Stats Trophy Display](https://makerworld.com/sv/models/1896099-steam-stats-trophy-display) and I got annoyed by the lack of software support by the author. So instead of complaining I made it better myself, and made it open source.

**Available stats:** user name, level, XP, badges, games owned, total playtime,
account age, online status or current game, bans, and achievements unlocked.

This is a vibecoded hobby project. AI development changed from Qwen3.8 to Claude.

## What you need

- An ESP32-C3 development board with 4 MB flash
- A 0.96" 128x64 I2C OLED with an SSD1306 driver, at address `0x3C`
- Four wires and a USB data cable
- A [Steam Web API key](https://steamcommunity.com/dev/apikey) and your
  [SteamID64](https://steamid.io/)

## Wiring

| OLED | ESP32-C3 |
|------|----------|
| VCC  | 3V3      |
| GND  | GND      |
| SDA  | GPIO8    |
| SCL  | GPIO9    |

These are the defaults for a generic ESP32-C3 board. If yours is wired differently,
pick other pins on the settings page.

## Install

Download the firmware from the
[latest release](https://github.com/Danternas/Steamstats-ESP32c3-0.96OLED/releases/latest)
(0.2.0 or newer):

| File | Use it for | Address |
|------|------------|---------|
| `steamstats-esp32c3-full.bin` | First install. **Erases saved settings and Wi-Fi.** | `0x0` |
| `steamstats-esp32c3-update.bin` | Updating from 0.1.7 or newer. Keeps your settings. | `0x10000` |

### From the browser

1. Connect the board by USB and open Espressif's
   [web flasher](https://espressif.github.io/esptool-js/) in Chrome or Edge.
2. Click **Connect** and choose the board's serial port.
3. Enter the address from the table, select the file, and click **Program**.
4. Press the board's reset button.

If the board is not found, hold **BOOT** while plugging it in.

### With esptool

```sh
pip install esptool
esptool --chip esp32c3 write-flash 0x0 steamstats-esp32c3-full.bin
```

To update, use `0x10000 steamstats-esp32c3-update.bin` instead.

## First-time setup

1. Connect your phone or computer to the **SteamSetup** Wi-Fi hotspot. If no page
   opens, go to `http://192.168.4.1`.
2. Choose your Wi-Fi network and enter its password.
3. Open the address shown on the display and enter your SteamID64 and API key.

Your Steam profile and its **Game details** must be public for games, playtime and
achievements to show.

The first achievement scan shows its progress as a percentage. It checks one game at
a time, so expect 15 minutes or more for a library of several hundred games.

## Settings

Open the device's address at any time to change the account, the three page layouts,
the rotation speed (5 to 300 seconds), the display pins or the page password, or to
reset Wi-Fi.

| Data | Refreshed |
|------|-----------|
| Name, status, account age | Every minute |
| Level, XP, badges, bans, games, playtime | Every 15 minutes |
| Achievements | Every 6 hours |

## Troubleshooting

| Problem | Try this |
|---------|----------|
| Blank display | Check the wiring, then the display pins on the settings page. The page works without a display; look up the device's address in your router. |
| Stuck on `Loading...` | The API key may be wrong. The serial log (115200 baud) shows the reason. |
| `Unknown ID` | Use the 17-digit SteamID64, not your profile name. |
| `Private` | Make your Steam profile and game details public. |
| `NTP Err` | The device could not get the time. Check that your network allows NTP. |
| `~` before achievements | Some games could not be read, so the total is approximate. |
| `?` in names | The display font only has basic Latin characters. |
| Forgotten page password | Install the full firmware file again, which erases all settings. |

## Security

- The API key is sent to Steam over HTTPS and is never shown again after saving.
- The settings page uses plain HTTP, and has no login until you set a page password.
  Use the device only on a network you trust.
- The API key, page password and Wi-Fi password are stored unencrypted on the device.
  Before giving it away, erase it with `esptool --chip esp32c3 erase-flash`.
- The setup hotspot is open. It runs whenever the device cannot join your Wi-Fi.

## Build from source

1. In the Arduino IDE, install the **esp32** boards package by Espressif, and the
   libraries **Adafruit SSD1306**, **Adafruit GFX Library**, **ArduinoJson** 7 and
   **WiFiManager** by tzapu. The tested versions are in
   [`build.yml`](.github/workflows/build.yml).
2. Open `steamstats/steamstats.ino` and select **ESP32C3 Dev Module**.
3. Under **Tools**, set **USB CDC On Boot** to *Enabled* and **Partition Scheme** to
   *Huge APP*. Another partition scheme erases saved settings.
4. Upload.

Or with `arduino-cli`:

```sh
arduino-cli compile --upload -p /dev/ttyACM0 \
  --fqbn esp32:esp32:esp32c3:CDCOnBoot=cdc,PartitionScheme=huge_app steamstats
```

## Releasing

1. Set `FW_VERSION` in `steamstats/steamstats.ino` and add an entry to
   [`CHANGELOG.md`](CHANGELOG.md).
2. After merging to `main`, push a matching tag, for example `v0.2.0`. GitHub Actions
   builds the firmware and publishes the release.

## License

[MIT](LICENSE)
