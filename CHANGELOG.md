# Changelog

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and
versions follow [Semantic Versioning](https://semver.org/).

## [0.2.0] - 2026-12-23

Saved settings from 0.1.7 are kept when you install the update file.

### Added
- Choose the display's SDA and SCL pins on the settings page.
- Optional password for the settings page.
- Firmware files that can be installed without the Arduino IDE.

### Changed
- Steam is contacted over HTTPS, with certificate checking.
- The saved API key is no longer shown on the settings page.
- The online status refreshes every minute instead of every 15 minutes.
- Achievements are rescanned every 6 hours. The previous total stays on screen
  until a new scan is complete.
- The sketch moved to `steamstats/steamstats.ino`.

### Fixed
- Invalid settings are rejected; a bad page layout could crash the device at
  every start.
- Large libraries no longer run out of memory or stop counting at 300 games.
- Temporary Steam failures no longer make the achievement total too low. If a
  game keeps failing, the total is marked with `~`.
- The settings page stays responsive during an achievement scan.
- Failed game library requests are retried within 30 seconds.
- Spaces pasted around the Steam ID or API key are removed.
- A failed save is reported instead of shown as successful.
- Settings are not lost if power fails while saving.
- Other websites can no longer change settings through your browser.
- Long game names no longer run into the next line, and unsupported characters
  show as `?`.
- The offline dot blinks.

## [0.1.7] - 2026-07-06

### Added
- Achievement totals, loaded in batches.

## 0.1.6 - 2026-07-05

### Changed
- Account age and playtime display.

## [0.1.5] - 2026-07-04

First version.

[0.2.0]: https://github.com/Danternas/Steamstats-ESP32c3-0.96OLED/compare/v0.1.7...v0.2.0
[0.1.7]: https://github.com/Danternas/Steamstats-ESP32c3-0.96OLED/compare/v0.1.5...v0.1.7
[0.1.5]: https://github.com/Danternas/Steamstats-ESP32c3-0.96OLED/tree/v0.1.5
