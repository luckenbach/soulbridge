# SoulBridge

**Play Soul Dial life-counter games from your phone.** SoulBridge turns a small ESP32 board
into a bridge between your phone's browser and the ESP-NOW rooms that Soul Dial devices use.
Host a game your friends' Dials join, or join a Dial's game, with no app to install.

[![Release](https://img.shields.io/github/v/release/luckenbach/soulbridge?include_prereleases)](https://github.com/luckenbach/soulbridge/releases)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)
![Platform: ESP32](https://img.shields.io/badge/platform-ESP32%20%7C%20S3%20%7C%20C5-orange)

![SoulBridge demo: hosting and joining Soul Dial games from a phone](docs/demo/soulbridge-demo.gif)

> **Unofficial.** SoulBridge is an independent community project. It is not made,
> endorsed or supported by the maker of Soul Dial. "Soul Dial" is used only to
> describe compatibility.

**Status:** the latest release is [0.2.0](https://github.com/luckenbach/soulbridge/releases/tag/v0.2.0),
which adds **token and receipt printing** (experimental), an admin page and the Seeed XIAO ESP32S3
(see the [changelog](CHANGELOG.md)).

## Contents

- [Features](#features)
- [Screenshots](#screenshots)
- [Supported hardware](#supported-hardware)
- [Quick start](#quick-start)
- [Using SoulBridge](#using-soulbridge)
- [Wi-Fi password and security](#wi-fi-password-and-security)
- [Building from source](#building-from-source)
- [Documentation](#documentation)
- [Contributing](#contributing)
- [Acknowledgements](#acknowledgements)
- [License](#license)

## Features

- **Host or join.** List nearby rooms, host one (4-hex code, 2-4 seats, 20/30/40 life) that
  Soul Dials join, including Dials that "quick add" extra players, or join a Dial's room.
- **Every seat, live.** Name, deck, life, whose turn it is, poison, commander damage, energy,
  partner, "out", and the Monarch, Initiative and City's blessing badges.
- **Full counter sheet per player.** Poison, energy, experience, Treasure, Food, Radiation,
  commander tax, Shield, the W/U/B/R/G/C mana pool, commander damage from each opponent (A and B
  for partners), and the Monarch, Initiative, City's blessing and K.O markers.
- **Edit any seat.** Seats without a device appear as "Player N", as on the Dial, and anyone can
  change their life and counters and pass their turns. "Pass for NAME…" takes the turn from a
  player who forgot, after a confirm.
- **Several phones, one board.** Every phone that opens the page is its own player, up to four per
  board, with no sign-up step. A fifth browser watches read-only.
- **Survives restarts.** The hosting board saves the room to flash and picks the game back up
  after a reboot or a firmware update, and phones reconnect on their own.
- **Your own network.** Player 1 can rename the board's Wi-Fi and change its password from the
  page. Two boards that start near each other pick different names (`SoulBridge-3F2A`), so phones
  don't mix them up.
- **Token printing (experimental).** Boards built with `xiao_s3_printer` print card-shaped tokens
  on a Bluetooth thermal receipt printer, even mid-game: pick one of 56 common tokens or make your
  own (name, type line, colors, abilities, P/T), with a blank art box or Scryfall art, up to 9
  copies at once. They also print any picture or plain text. See [Printing](#printing-experimental).
- **Admin page.** `/admin` shows which browser holds each player slot and clears up after phones
  that slept. **More on this board**, at the bottom of the page, links to it (and to the printer).
- **Shared Storm, Day/Night and game clock**, turn tracking, light and dark themes.
- **Small and offline.** The main UI is one page of about 10 KB gzipped, served by the board.
  Your phone keeps using cellular for the internet.

## Screenshots

| Rooms | Game | Player sheet | Commander damage |
| --- | --- | --- | --- |
| ![Rooms](docs/screenshots/rooms-dark.png) | ![Game](docs/screenshots/game-dark.png) | ![Player sheet](docs/screenshots/player-dark.png) | ![Commander damage](docs/screenshots/commander-dark.png) |

| Token maker | Printed token | Admin |
| --- | --- | --- |
| ![Token maker with a Goblin from Common tokens](docs/screenshots/print-dark.png) | ![Token card preview](docs/screenshots/token-dark.png) | ![Admin page](docs/screenshots/admin-dark.png) |

Light versions are in [docs/screenshots](docs/screenshots). Screenshots and the demo come from the
desk mock; all names are made up, and the token uses the blank art box.

## Supported hardware

| Board | Status | Release image |
| --- | --- | --- |
| **Adafruit HUZZAH32 – ESP32 Feather** (ESP32, 4 MB flash, CP2104 USB-serial) | Tested with a Soul Dial | `soulbridge-v*-huzzah32.bin` |
| **Seeed Studio XIAO ESP32-C5** (ESP32-C5, 8 MB flash, native USB) | Tested with a Soul Dial | `soulbridge-v*-esp32c5.bin` |
| **Seeed Studio XIAO ESP32S3 Plus** (ESP32-S3, 16 MB flash, native USB) | Builds, not yet tested on hardware | `soulbridge-v*-xiao_s3_plus.bin` |
| **Seeed Studio XIAO ESP32S3** (ESP32-S3, 8 MB flash, native USB) | Tested on hardware with phones (no Soul Dial yet) | `soulbridge-v*-xiao_s3.bin`, or `soulbridge-v*-xiao_s3_printer.bin` with [printing](#printing-experimental) |

Boards with an external antenna connector (both XIAOs) need the antenna fitted before you power
them, or the range is poor. Other ESP32, ESP32-S3 and ESP32-C5 boards should work with a matching
PlatformIO board entry; see [Building from source](#building-from-source).

Phones: any modern iOS or Android browser. Tested with Soul Dial firmware 674f32b9.

## Quick start

1. **Download** the image for your board from the
   [latest release](https://github.com/luckenbach/soulbridge/releases/latest).
2. **Flash it** at offset `0x0`:
   ```sh
   pip install -U esptool      # 5.7 or newer; the ESP32-C5 needs it
   esptool write-flash 0x0 soulbridge-v0.2.0-huzzah32.bin
   ```
   esptool finds the port and chip by itself. If it can't connect, hold **BOOT** while you plug
   the board in, then let go. Unplug and replug it afterwards without holding BOOT.
3. **Join the Wi-Fi network `SoulBridge`** from your phone. The password is **`paythe1!`**
   (see [the security notes](#wi-fi-password-and-security)).
4. **Open `http://soulbridge.local/`** (or `http://192.168.4.1/`) in Safari or Chrome.

Each release also lists SHA-256 checksums for its images.

## Using SoulBridge

1. Power the board. It starts the Wi-Fi network **SoulBridge** on channel 1, where Soul Dial
   rooms live.
2. Join it and open the page in the real browser. "Add to Home Screen" gives you a one-tap icon.
   - iOS shows "No Internet Connection" under the network name. That's expected: the board offers
     no router, so only the page uses this Wi-Fi and the rest of your phone stays on cellular.
   - Android may ask whether to stay on a network without internet. Answer **yes**.
   - If `soulbridge.local` doesn't resolve, use `http://192.168.4.1/`.
3. Set your name (and an optional deck), then host a room or join one. Claim a seat. The host
   presses **Start game**.
4. Tap any player to open their counter sheet.

Every phone that opens the page is its own player ("Player 1 on this board", "Player 2 …"), up
to four per board. Any of them can join a room; the board has one radio, so once one phone is in a
room the others join that same room. Player 1 is the one who can host. A fifth browser watches,
and can **Take over** Player 1. A phone keeps its slot across sleep and reload, and its other tabs
(`soulbridge.local` and `192.168.4.1` alike) share it. While the page is reconnecting it shows
"Connecting…".

**Admin page:** `http://soulbridge.local/admin` (or `192.168.4.1/admin`, or **Admin** under
**More on this board** at the bottom of the page) shows which browser holds each player slot and
which are connected. **Disconnect all browsers** clears connections a slept phone left behind
(pages reconnect and keep their slots); **Reset players** frees every slot, which then goes to
phones in the order they reconnect. A slot in a room keeps its seat.

**Board Wi-Fi** (Player 1, outside a room) changes the network's name and password. Saving
restarts the network, so every phone drops off and has to join the new one. A phone may keep
showing the old name for a while; toggle its Wi-Fi off and on, or add the network by name. The
settings survive reboots and firmware updates flashed with `pio run -t upload`; **Defaults** goes
back to `SoulBridge` / `paythe1!`. Flashing a full release image at `0x0` overwrites the saved
settings area, so the board starts again with the defaults (and forgets a saved room).

If another network with the board's name is nearby when it starts (say, a second SoulBridge), the
board adds the end of its address to its own name, for example `SoulBridge-3F2A`, so phones can't
mix the two up. The page shows which name the board is using.

**Scan all channels** turns the network off for about 12 s while the board listens on channels
1-11 for rooms. Joining a room on another channel moves the network there; your phone drops off
briefly and normally rejoins on its own.

### Printing (experimental)

Built with the `xiao_s3_printer` env (or flashed with the `xiao_s3_printer` release image), the
board also drives a Bluetooth LE receipt printer that takes ESC/POS on service `18F0` (tested with
a Munbyn IMP001, 58 mm). Open `http://soulbridge.local/print`, tap **Print** at the top of the
page, or use **More on this board**:

- **Token maker:** fill in the name, type line, colors, abilities and power/toughness, and the
  page draws a card-shaped token at full width. **Common tokens** lists the 56 most-made tokens
  (Treasure, Food, Zombie, Goblin, Soldier and so on) and fills everything in for you. For the art,
  choose:
  - **Blank box** to draw in by hand after printing, or
  - **Art from Scryfall**: the phone fetches it from Scryfall over its own cellular data (the
    board's Wi-Fi has no internet), turns it into dots and credits the artist on the card. Nothing
    from Scryfall is stored on the board or in this repository. Tall full-art art is shown whole
    rather than cropped, so that token prints longer.

  Set **Copies** (up to 9) and tap **Print token**.
- **Image:** pick a picture; your phone turns it into black and white dots and shows a preview.
  Choose full width (48 mm) or half width and the brightness, then **Print image**. A token card
  at full width is about 25 KB and goes to the printer in about a second.
- **Text:** plain ASCII.

The board finds the first printer it sees and remembers it (**Forget printer** looks again). It
connects only while printing, so the room's radio is free the rest of the time; printing during a
game with a Soul Dial showed no dropped frames. Wake the printer if it has dozed off. Bluetooth
uses about 95 KB of the board's memory, which is why it is a separate build. Anyone on the
board's Wi-Fi can print.

Token printing uses Magic: The Gathering card text and, optionally, Scryfall art, so the print page
carries the Fan Content Policy notice: SoulBridge is unofficial Fan Content permitted under the Fan
Content Policy. Not approved/endorsed by Wizards. Portions of the materials used are property of
Wizards of the Coast. ©Wizards of the Coast LLC.

## Wi-Fi password and security

Release images use the default WPA2 password **`paythe1!`**. Anyone who knows it and is in range
can join the network, play from a free player slot, or take over Player 1, so treat it as a
convenience, not as security. Anyone on the network can also open the admin page and reset
players. There is no internet uplink, and the page is plain HTTP on the board's own network.

To use your own password, set it under **Board Wi-Fi** on the page, or build from source with
`SOULBRIDGE_AP_PASS` set (8-63 printable characters, no quotes or backslashes; it is compiled into
the image and never committed). Anyone who can be Player 1 can change the name and password, and
lock the others out. If you lose the password, send `wifi reset` on the serial console (see
[docs/DEVELOPMENT.md](docs/DEVELOPMENT.md#serial-console)), or erase the flash and reflash.

## Building from source

Requirements: [PlatformIO](https://platformio.org/) (CLI or VS Code) and Python 3. The pinned
platform is pioarduino `55.03.33` (Arduino-ESP32 3.3.x).

```sh
git clone https://github.com/luckenbach/soulbridge.git && cd soulbridge
scripts/fetch_library.sh                      # The Gathering 0.1.0 + patches -> lib/the-gathering

export SOULBRIDGE_AP_PASS='your-own-password' # optional; the default is paythe1!
pio run -e huzzah32 -t upload                 # or: -e xiao_s3_plus
pio device monitor                            # serial console, 115200
```

| Env | Board |
| --- | --- |
| `huzzah32` (default) | Adafruit HUZZAH32 Feather |
| `xiao_s3_plus` | Seeed XIAO ESP32S3 Plus (board file in `boards/`) |
| `xiao_s3` | Seeed XIAO ESP32S3, 8 MB (platform's `seeed_xiao_esp32s3` board file) |
| `xiao_s3_printer` | `xiao_s3` plus Bluetooth receipt printing (experimental) |
| `esp32c5` | Seeed XIAO ESP32-C5 (generic `esp32-c5-devkitc-1` board file) |

`pio run -e <env> -t merged` writes a single image for offset `0x0` to
`.pio/build/<env>/soulbridge-<env>.bin`, which is what the releases ship.

**ESP32-C5:** PlatformIO's bundled esptool (5.1.0) detects the chip but fails with `Write timeout`.
Build with PlatformIO and flash with esptool 5.7 or newer; see
[docs/DEVELOPMENT.md](docs/DEVELOPMENT.md#flashing-the-esp32-c5).

## Documentation

- [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md): how it works, the serial console (including the
  `cpu` load command), the desk mock, the library patches, and C5 flashing.
- [docs/LIMITATIONS.md](docs/LIMITATIONS.md): what has been verified with a Soul Dial, host resume
  details, and known limitations.
- [docs/PROTOCOL-NOTES.md](docs/PROTOCOL-NOTES.md): the room protocol and radio findings behind
  SoulBridge.
- [CHANGELOG.md](CHANGELOG.md): release history.

## Contributing

Bug reports, hardware reports and pull requests are welcome. See [CONTRIBUTING.md](CONTRIBUTING.md)
for how to build, test with the desk mock, and what to include in a report. If you get SoulBridge
running on a board not listed above, please open an issue or PR with the board entry.

## Acknowledgements

SoulBridge drives **The Gathering (Open Life Counter Multiplayer)** by the Didget contributors
(MIT), with patches in `patches/` that are meant to go upstream. It is built on Espressif's
Arduino-ESP32 and ESP-IDF, and on ESP32Async's AsyncTCP and ESPAsyncWebServer.

## License

MIT, see [LICENSE](LICENSE). Third-party components keep their own licenses; see
[NOTICE](NOTICE).
