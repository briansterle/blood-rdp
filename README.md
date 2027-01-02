# 🩸 blood-rdp

A Remote Desktop (RDP) client and server for Linux, macOS and Windows, written in [Blood](https://blood-lang.org).

**10x faster than xrdp.** Click while a page scrolls or a video plays, and the screen answers in 1.1 to 1.6 ms. FreeRDP with xrdp takes 13 to 17 ms.
[See the numbers](#speed).

Use the client to reach Windows PCs, xrdp or GNOME's remote desktop. Use the server to share a desktop with any RDP client, such as
Microsoft's Windows App or FreeRDP. Each works without the other.

- Shares the clipboard, including images and files, and plays the remote sound
- Shares folders, printers and your microphone if you ask it to
- Fills one monitor or all of them, and sends keys such as Alt+Tab to the other side
- Connects again by itself after the network fails
- Opens `.rdp` files and goes through Remote Desktop Gateways
- Comes with a manager, a window that keeps your computers in one place

## Speed

Time from a click until the screen changes, median in milliseconds, while something else moves on the screen:

| Network | On screen | blood-rdp | FreeRDP with xrdp |
|---|---|---|---|
| Direct | Typing | **1.3** | 6.8 |
| | Scrolling | **1.1** | 13 |
| | Video | **1.6** | 17 |
| 80 ms away | Typing | **81** | 87 |
| | Scrolling | **82** | 133 |
| | Video | **82** | 144 |
| Bad Wi-Fi | Typing | **44** | 51 |
| | Scrolling | **99** | 516 |
| | Video | **79** | 340 |

Over bad Wi-Fi, video ran at 31 frames/s with blood-rdp and at 7 with FreeRDP and xrdp. Most of the gain comes from the server, because FreeRDP is about as
fast as our client when it connects to `blood-rdp-server`.

These are three rounds of [`bench/bench.py`](bench/bench.py) on one Linux computer with emulated networks at 1280x720. There was no real monitor, which
adds its own delay. Bad Wi-Fi means a 40 ms round trip, 20 Mbit/s and 1% loss each way.

On real hardware, a MacBook Air M4 on Wi-Fi connected to `blood-rdp-server` on Fedora 45 at 2560x1440:

| Client | Click to changed pixel, median | Moving picture |
|---|---|---|
| **blood-rdp** | **47 ms** | **56 frames/s** |
| FreeRDP 3.35.1 | 44 ms | 57 frames/s |
| Windows App 11.4.5 | 88 ms | 20 frames/s |

Both were measured on 2027-01-01 with builds from before 0.1.0.

## Install

Download the [latest release](https://github.com/briansterle/blood-rdp/releases/latest). The builds for Windows and Linux need an
x86-64 processor with AVX2, which most have since 2013.

| System | File | Contains |
|---|---|---|
| Windows 10 and 11 | `blood-rdp-windows-x86_64.msi` | Client, server, manager |
| macOS 14 or newer, Apple Silicon | `blood-rdp-macos-arm64.zip` | Client, manager |
| Linux | `blood-rdp-linux-x86_64.tar.gz` | Client, server |

**Windows:** the installer needs no administrator. Blood-RDP is then in the Start menu, and the programs are in
`%LOCALAPPDATA%\Programs\Blood-RDP`.

**macOS:** run `brew install sdl3 openh264` first. Apple has not checked the app, so allow its first start in System Settings, under
Privacy & Security.

**Linux:** unpack the archive into a folder in your `PATH`. On Fedora, the libraries come from

    sudo dnf install SDL3 openh264 libxcb libxkbcommon pulseaudio-libs pipewire-libs fuse3

To get the manager on Linux or the server on a Mac, [build them yourself](BUILDING.md).

## Connect to a computer

Open the manager and add the computer, or use the command line:

    blood-rdp 192.168.1.20 -u alice

It asks for the password. Ctrl+Alt+Enter enters and leaves full screen.

| To | Add |
|---|---|
| start in full screen | `--full-screen` |
| use every monitor | `--all-monitors` |
| share a folder | `--drive docs=/home/alice/Documents` |
| share it without letting the server change it | `--drive-read-only` |
| share your printers, from Linux or a Mac | `--printer` |
| share your microphone | `--microphone` |
| go through a gateway | `--gateway gateway.example.com` |

`blood-rdp work.rdp` connects as the file says. `man blood-rdp` or `blood-rdp --help` lists every option.

The client remembers each server's certificate and refuses to connect if it changes. If you know why it changed, accept the new one with
`--replace-pin` and its SHA-256 fingerprint.

## Share a desktop

> [!WARNING]
> The server has had no outside security audit. Use it at home or behind a VPN, and never open its port to the internet.

    blood-rdp-server -u alice --bind 0.0.0.0

It asks for the password that clients log in with. This password is its own and has nothing to do with your system account. Always give
`-u`, because without it anyone who can reach the port can use your screen. Without `--bind`, only programs on the same computer can connect.

**Linux:** it shares your X11 or Wayland desktop. GNOME shares its main monitor without a question, and other Wayland desktops ask what to share.

**Windows:** it shares the main monitor of whoever is signed in. Add `--port 3390` if Windows' own Remote Desktop is on, because that uses
the standard port 3389. The server cannot show the lock screen or questions for an administrator. Programs that run as administrator
only take your clicks and keys if the server does too.

**macOS:** allow your terminal to record the screen and control the computer, in System Settings under Privacy & Security. Then start the server again.

### A separate desktop on Linux

With `--start`, clients get a desktop of their own instead of yours. It follows the size of the client's window and keeps running after
they leave. This needs Xvfb, which is in `xorg-x11-server-Xvfb` on Fedora.

    blood-rdp-server -u alice --bind 0.0.0.0 --start startxfce4

### Start it when you log in

With the server installed from a package or `make install`, put its options into `~/.config/blood-rdp/server.conf`:

    BLOOD_RDP_PASSWORD=...
    OPTIONS=-u alice --bind 0.0.0.0 --start startxfce4

Then run

    chmod 600 ~/.config/blood-rdp/server.conf
    systemctl --user enable --now blood-rdp-server

To share your Wayland desktop instead, leave out `--start startxfce4` and add the line `XDG_SESSION_TYPE=wayland`. To keep the server running while
you are logged out, run `loginctl enable-linger`.

## Good to know

- Everyone who connects to a server sees and controls the same screen, up to 32 clients at a time.
- blood-rdp pastes copied files only on Linux, with `fuse3` installed. On Windows and macOS, share a folder instead.
- On Linux, the server puts the client's shared folders in `~/tsclient`. Anyone using that screen can open them.
- The server shares microphones and folders only on Linux, and microphones need PipeWire.
- Of the Wayland desktops, only GNOME has been tried.
- Kerberos, smart cards, RemoteApp, the UDP transport and hardware video codecs are not supported.
- Settings and certificates are in `~/.config/blood-rdp`, or `%APPDATA%\blood-rdp` on Windows.

## License

[Apache 2.0](LICENSE)
