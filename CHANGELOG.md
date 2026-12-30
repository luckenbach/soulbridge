# Changelog

All notable changes to SoulBridge. Versions follow [Semantic Versioning](https://semver.org/).

## [Unreleased]

## [0.2.0] - 2026-12-30

### Added
- **Admin page** at `/admin`: which browser holds each player slot and which are connected, with
  **Disconnect all browsers** (pages reconnect and keep their slots) and **Reset players** (slots go
  to phones in the order they reconnect; a slot in a room keeps its seat).
- **Seeed XIAO ESP32S3 (8 MB)** support: `xiao_s3` env.
- **Bluetooth receipt printing** (experimental, `xiao_s3_printer` env): a `/print` page where a
  phone picks an image (dithered on the phone, full or half width) or types text, and the board
  prints it on a Bluetooth LE ESC/POS printer (tested with a Munbyn IMP001), also mid-game.
- **Token maker** on the print page: name, type line, colors, abilities and power/toughness, with a
  blank art box to draw in or art the phone finds on Scryfall (over its own data), printed as a
  card-shaped token; up to 9 copies in one job. A **Common tokens** list (the 56 most-made tokens,
  ranked by how many cards create them) fills everything in; their art loads from Scryfall on the
  phone, with the artist credited on the card.
- **More on this board** links at the bottom of the main page: Admin, and Printer on printer builds.
- **Claim a free seat mid-game:** a seat left without a device offers **Claim** to a phone that has
  no seat.

### Fixed
- **One phone is one player.** A phone with tabs on both `soulbridge.local` and `192.168.4.1` (which
  keep separate browser storage) became Player 1 and Player 2; its other tabs now share its slot.
  The board also remembers each slot's phone for 10 minutes, so a tab that reconnects first after
  the phone sleeps no longer becomes a new player.
- **Radio start failure** is no longer silent: the board retries, then shows its network as
  `NAME-ERR` and restarts after 30 s.
- A phone dropping off at the wrong moment could crash the board (the loop held a WebSocket client
  pointer the network task can free); sockets are now looked up by id under the library's lock.
- **Reset players** no longer strands a seat: extra player slots leave their room, so their seats
  can be claimed again.
- On printer builds the header (with the **Print** link and "Player N on this board") no longer
  runs off the side of a phone-width screen; the Print link wraps to a second line.

## [0.1.2] - 2026-12-29

### Added
- **Board Wi-Fi settings.** Player 1 can set the network name and password from the page (or with
  `wifi` on the serial console). They are kept across reboots; **Defaults** / `wifi reset` restores
  `SoulBridge` and the build's password.
- **Two boards near each other get different names.** At startup the board scans for another
  network with its name and, if it hears one, adds the end of its MAC address (`SoulBridge-3F2A`).
  A second check a few seconds later catches two boards powered on together: the one with the
  higher MAC renames. The page shows the name in use.

### Changed
- **XIAO ESP32-C5 starts faster.** It stays on 2.4 GHz (where Soul Dial and the board's network
  are), so its startup scan takes about 2 s instead of 9.

### Notes
- Flashing a full release image at `0x0` resets saved settings (board Wi-Fi, player name, saved
  room) to defaults; updates flashed with `pio run -t upload` keep them.

## [0.1.1] - 2026-12-27

### Changed
- **Every phone is its own player.** Each browser that opens the page gets the next free player
  slot (up to four), with no "Join as a player" or "Take over" step. Any of them can join a room,
  not only Player 1; once one is in a room the others join that same room. Leaving a room no
  longer takes the other phones out of it unless Player 1 was hosting it. A slot goes to a new
  browser only while its phone is away and not in a room.

## [0.1.0] - 2026-12-27

First public release, with prebuilt images for three boards.

### Added
- **Prebuilt release images** for the HUZZAH32 Feather, XIAO ESP32-C5 and XIAO ESP32S3 Plus, each a
  single file flashed at `0x0` (`pio run -e <env> -t merged` builds them).
- **Default Wi-Fi password `paythe1!`** when `SOULBRIDGE_AP_PASS` is not set, so release images
  work out of the box. Set the variable to build with your own.
- **Seeed XIAO ESP32-C5 support** (`esp32c5` env), tested with a Soul Dial: hosting, life edits
  both ways, passing the turn, "Pass for…" in a Dial-hosted room, and resuming after a reflash.
- **`cpu` serial command**: each FreeRTOS task's share of CPU time and its free stack.

### Fixed
- After the board restarted, a phone could stay stuck on "View only" with a blank channel until
  you tapped something. A WebSocket stuck connecting is now replaced after 5 s, and the page shows
  "Connecting…" while it has no connection.
- Opening the page twice in the same browser (for example two tabs) demoted
  one copy to "View only" with a Take over prompt. All copies in one browser now share its seat.
- A dead connection (board restarted, phone off the Wi-Fi) is noticed after 12 s instead of 15 s,
  and a tap on it reconnects instead of being lost.

### Changed
- README rewritten for new users; technical detail moved to `docs/DEVELOPMENT.md` and
  `docs/LIMITATIONS.md`, plus `CONTRIBUTING.md`, this changelog and a demo clip.

## [0.1.0-alpha.1] - 2026-12-26

First tagged build: host and join Soul Dial rooms (firmware 674f32b9) from a phone, several players
per board, any-seat edits, "Pass for…", the full counter sheet, and host resume after a reboot.

[0.2.0]: https://github.com/luckenbach/soulbridge/releases/tag/v0.2.0
[0.1.2]: https://github.com/luckenbach/soulbridge/releases/tag/v0.1.2
[0.1.1]: https://github.com/luckenbach/soulbridge/releases/tag/v0.1.1
[0.1.0]: https://github.com/luckenbach/soulbridge/releases/tag/v0.1.0
[0.1.0-alpha.1]: https://github.com/luckenbach/soulbridge/releases/tag/v0.1.0-alpha.1
