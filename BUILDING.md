# Building blood-rdp

You need [Blood](https://blood-lang.org) 0.0.30. `make` builds all three programs into `out/`. `make client`, `make server` and
`make manager` build one each, and `make test` runs the tests.

The programs need a processor with AVX2, which most have since 2013. For others, build with `BLOOD_CPU=generic`.

## Linux

On Fedora, the client and the server need

    sudo dnf install make clang lld SDL3-devel libxcb-devel openh264-devel \
                     pulseaudio-libs-devel pipewire-devel libxkbcommon-devel

The manager also needs wgpu-native 29 in `/usr/local` and

    sudo dnf install wayland-devel harfbuzz-devel freetype-devel fontconfig-devel dbus-devel

Then:

    make
    sudo make install

This installs the programs and their manual pages to `/usr/local`, or elsewhere with `PREFIX`. `sudo make uninstall` removes them.

### Packages

`make rpm` and `make deb` build packages for Fedora, Debian and Ubuntu, for any x86-64 processor. `blood-rdp`, `blood-rdp-server` and
`blood-rdp-manager` are separate, and the manager brings wgpu-native along.

    sudo dnf install ./out/blood-rdp*.rpm
    sudo apt install ./out/blood-rdp*.deb

## macOS

On Apple Silicon:

    brew install sdl3 openh264
    make
    share/package-macos.sh

The last step puts the manager and the client into `out/blood-rdp.app`. The server is `out/blood-rdp-server`.

## Windows

`ci/windows.ps1` needs Visual Studio's C++ tools. It fetches everything else, builds and tests the programs, and packs them into
`out/blood-rdp.msi`.

## Benchmarks

`bench/bench.py` compares clients and servers over emulated links. `uv run bench/bench.py --help` says what it measures and how.
