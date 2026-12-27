# Contributing to SoulBridge

Thanks for helping. Bug reports, hardware reports and pull requests are all welcome.

## Reporting a bug

Please include:

- the board, and the SoulBridge version or commit
- the Soul Dial firmware version, if a Dial was involved and you know it
- what you did, what you expected, and what happened
- the serial console output around the problem, if you can capture it (`pio device monitor`,
  115200 baud). `status` prints the board's state; `cpu` prints its CPU load.

Don't post Soul Dial firmware, flash dumps, raw packet captures or anything with your Wi-Fi
credentials in it.

## Reporting a new board

If SoulBridge runs on a board that isn't in the README, open an issue or PR with the board, the
PlatformIO board entry you used, any build flags you changed, and what you tested with a Dial.

## Making changes

1. Set up the build as in the [README](README.md#building-from-source), including
   `scripts/fetch_library.sh`.
2. Work on a branch. Keep each pull request to one change.
3. For UI changes, use the desk mock (`python3 tools/mock.py`, then open
   `http://localhost:8787/`) and check both the light and dark themes at phone size.
4. Build every env you touched: `pio run -e huzzah32`, `-e xiao_s3_plus`, `-e esp32c5`.
5. Say in the PR what you tested on hardware, and with which Dial firmware. "Compile-tested only"
   is fine; just say so.

Changes to the protocol library go in `patches/the-gathering-0.1.0-soulbridge.diff` (see
[docs/DEVELOPMENT.md](docs/DEVELOPMENT.md#library-the-gathering)); the library's own tests run with
`node tests/run.mjs` in `lib/the-gathering`.

## Code style

Match the surrounding code: compact C++ in `src/main.cpp`, vanilla JavaScript in a single
`web/index.html` with no build step. All game logic runs in `loop()`; web callbacks only queue
messages.

## License

By contributing, you agree that your contributions are licensed under the [MIT License](LICENSE).
