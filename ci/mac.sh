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
[ -z "$failed" ] || { echo "failed:$failed"; exit 1; }
