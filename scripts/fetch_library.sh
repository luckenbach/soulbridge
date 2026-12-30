#!/bin/sh
# Fetch The Gathering 0.1.0 into lib/the-gathering and apply SoulBridge's patches.
# Usage: scripts/fetch_library.sh [git-url]
set -eu
# Intentional (reviewed for Gitea #10): the library is fetched, not vendored,
# while the patches are meant to go upstream (docs/DEVELOPMENT.md). To build
# without GitHub, pass a mirror URL (e.g. the homelab Gitea copy).
URL="${1:-https://github.com/r0773nluck/the-gathering.git}"
BASE=448eb40   # "Publish The Gathering 0.1.0 community draft"
cd "$(dirname "$0")/.."
DEST=lib/the-gathering
if [ -e "$DEST" ]; then echo "$DEST already exists; remove it to refetch." >&2; exit 1; fi
git clone --quiet "$URL" "$DEST"
git -C "$DEST" checkout --quiet -b soulbridge "$BASE"
git -C "$DEST" apply --whitespace=nowarn "$PWD/patches/the-gathering-0.1.0-soulbridge.diff"
echo "The Gathering 0.1.0 + SoulBridge patches ready in $DEST"
