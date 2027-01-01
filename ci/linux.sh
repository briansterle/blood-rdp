#!/bin/bash
# Builds and tests on a fresh Fedora, as root. Used by .github/workflows/ci.yml.
set -eux
dnf install -y -q git make clang lld curl tar gzip findutils fuse3 SDL3-devel libxcb-devel openh264-devel pulseaudio-libs-devel pipewire-devel libxkbcommon-devel
curl -fsSL https://blood-lang.org/install.sh | sh -s -- --version 0.0.30
export PATH="$HOME/.blood/bin:$PATH"
blood check
blood test
# For any processor, as nobody knows where the result will run.
make client server BLOOD="env BLOOD_CPU=generic blood"
out/blood-rdp --help
