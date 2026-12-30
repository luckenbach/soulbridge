# Development

Notes for working on SoulBridge itself. For building and flashing, start with the
[README](../README.md#building-from-source).

## How it works

```
phone ──Wi-Fi (WPA2 AP, DNS/mDNS)──► ESP32 ──ESP-NOW broadcast, same channel──► Soul Dial / other counters
        HTTP page + WebSocket (JSON)        └── The Gathering Session (one seat)
```

- `src/main.cpp` contains the soft AP, DNS + mDNS (`soulbridge.local`), the connectivity-check
  answers, AsyncWebServer and WebSocket,
  the command parser shared by the WebSocket and serial, and the state push. All
  game logic runs in `loop()`, because the library is single-threaded. Web callbacks
  only enqueue messages.
- `web/index.html` is the whole UI (vanilla JS). It is gzipped into flash at build
  time (`scripts/embed_web.py`).
- `tools/mock.py` is a desk mock of the WebSocket API (see [Desk mock](#desk-mock)). `tools/bridgecon.py` is a serial logger with
  a command FIFO.
- [`docs/PROTOCOL-NOTES.md`](PROTOCOL-NOTES.md) summarizes the room protocol
  and the radio findings behind SoulBridge.

## Serial console

The serial console accepts the original SerialCounter commands (`l h j J c s + - L p q t e x m o k`)
plus word commands:

```
name NAME | deck TEXT | host CODE SEATS [LIFE] | join CODE | claim SEAT | start | pass | leave
life SEAT DELTA | ctr SEAT TYPE DELTA [REF] | partner SEAT 0|1 | turns 0|1 | couple 0|1
scan | tune CH | rooms | status | cpu | json | wifi NAME<TAB>PASSWORD | wifi reset
```

`wifi` sets the board's network name and password (a TAB separates them; leave the
password empty to keep it) and restarts the network; `wifi reset` goes back to the
defaults. It is refused while a player is in a room. This is the way back in if you
forget a password you set from the page.

`cpu` prints each FreeRTOS task's share of CPU time since the previous `cpu` (the first
call covers the time since boot), with its free stack in bytes. The IDLE share is spare
CPU, so busy = 100% - IDLE. Run it once, use the board for a while, then run it again.
On the ESP32-C5, hosting a 4-seat room with a Dial joined measured about 7% busy.

`ctr` types: 0 poison, 1 energy, 2 experience, 10 commander damage (REF = source
seat, or source+6 for the partner commander), 11-16 W/U/B/R/G/C mana, 20 Storm.
Optional (a seat has one only once someone adds it, as on the Dial): 3 Treasure,
4 Radiation, 5 Monarch, 6 Initiative, 7 City's blessing, 8 Day/Night (room-wide),
9 commander tax, 17 Shield, 18 K.O, 21 Food. Markers (5-8, 18) are 0 or 1.

## Desk mock

`tools/mock.py` serves the page and a fake WebSocket API, so you can work on the UI without a
board or a Dial:

```sh
pip install aiohttp
python3 tools/mock.py        # then open http://localhost:8787/
```

It also serves `/print` and `/admin`, read on each request from the raw strings in
`src/printer.cpp` and `src/main.cpp`, with fake status and print endpoints that just answer
`{"ok":true}`. The README screenshots and the demo clip were made from it, at phone size.

## Library: The Gathering

SoulBridge drives **The Gathering (Open Life Counter Multiplayer) 0.1.0** by the
Didget contributors (MIT). It is fetched into `lib/the-gathering`, and
`patches/the-gathering-0.1.0-soulbridge.diff` is applied on top. The commits are
listed in `patches/commits.txt`, and the library's own tests cover them
(`node tests/run.mjs`). They are:

- interoperability with Soul Dial firmware 674f32b9 rooms: in-game beacons, stamp/term
  admission, revision follow, and strongest-signal plus tuned-channel lobby labelling
- any seated player may edit any seat's life and counters, including seats without a
  device, as Soul Dial allows; the host may start with free seats; deviceless seats'
  turns can be passed, and a Dial's own pass (native turn proposal) may hand the turn to one
- counter baselines for every seat, including the native host's repair sweep
- `adjustCounter`, `setPartnerFor`, `elapsed`, and deck labels up to 27 bytes
- `EspNowRadio::begin(channel, withAp)` alongside a soft AP, a hop on/off switch
  and `tune()`

These patches are meant to go upstream. Once they land there, the patch file goes
away and the library can be a plain dependency or submodule.

## Flashing the ESP32-C5

The esptool bundled with the pinned platform (5.1.0) detects the XIAO ESP32-C5 (chip
revision 1.2) but then fails with `Write timeout`. esptool 5.7.0 works. Build with
PlatformIO, then flash with a newer esptool:

```sh
pio run -e esp32c5 -t merged
python3 -m venv .esptool && .esptool/bin/pip install -U esptool
.esptool/bin/esptool --chip esp32c5 --before usb-reset write-flash 0x0 .pio/build/esp32c5/soulbridge-esp32c5.bin
```

After the first flash, writing only the app is quicker:
`.esptool/bin/esptool --chip esp32c5 --before usb-reset write-flash 0x10000 .pio/build/esp32c5/firmware.bin`.
If the board keeps booting into download mode (`boot:0x28` on the console), unplug it and plug
it back in without holding BOOT.
