#!/bin/bash
# Builds and tests on a Mac with Apple Silicon. Used by .github/workflows/ci.yml.
# It goes on after a failure, to tell all that is wrong at once.
set -ux
failed=""
step() { echo "== $*"; "$@" || failed="$failed [$*]"; }
brew install sdl3 openh264 || exit 1
curl -fsSL https://blood-lang.org/install.sh | sh -s -- --version 0.0.30 || exit 1
export PATH="$HOME/.blood/bin:$PATH"
step blood check
step blood test
step make client
step out/blood-rdp --help
step make server
step make manager
step sh share/package-macos.sh
out/blood-rdp-server --demo --port 33890 & server=$!
sleep 3
step out/blood-rdp 127.0.0.1 --port 33890 -u x --screenshot out/screen.png
kill "$server"
[ -z "$failed" ] || { echo "failed:$failed"; exit 1; }
