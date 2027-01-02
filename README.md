blood-rdp
=========

A Remote Desktop (RDP) client and server written in Blood.

The client connects to existing RDP servers and the server accepts existing
RDP clients, so either half can be used on its own.


Building
--------

Blood 0.0.30 is required. On Fedora, everything else comes from

    sudo dnf install make clang lld SDL3-devel libxcb-devel openh264-devel \
                     pulseaudio-libs-devel pipewire-devel libxkbcommon-devel

Then:

    make
    sudo make install

installs to /usr/local, or elsewhere with PREFIX, together with the manual pages
`blood-rdp(1)`, `blood-rdp-server(1)` and `blood-rdp-manager(1)`. `make client`,
`make server` and `make manager` build only one of the programs, and `make test`
runs the tests. The programs need a processor with AVX2, which most have since
2013. For others, build with BLOOD_CPU=generic.

On a Mac with Apple Silicon, `brew install sdl3 openh264` and `make` build all three
programs. `share/package-macos.sh` wraps the manager and the client in `out/blood-rdp.app`,
which has not been tried yet, and neither has the manager by itself.

On Windows 10 and 11, `ci/windows.ps1` fetches Blood, SDL3, OpenH264's headers and WiX,
builds all three programs and packs them into `out/blood-rdp.msi`, which installs them for
one user and needs no administrator. It wants Visual Studio's C++ tools.

To install from packages on Fedora, Debian or Ubuntu, build them with `make rpm`
or `make deb` (which use BLOOD_CPU=generic) and install the packages you want:
`blood-rdp`, `blood-rdp-server` and `blood-rdp-manager` are separate, and the
manager brings wgpu-native along. On Fedora, `sudo dnf install ./out/blood-rdp*.rpm`;
on Debian or Ubuntu, `sudo apt install ./out/blood-rdp*.deb`.

OpenH264 is loaded when it is first needed. Without it Windows uses its own codec.
Elsewhere the server then sends everything without loss, and the client does not offer
H.264. The manager needs wgpu-native 29 in /usr/local, and to build it also

    sudo dnf install wayland-devel harfbuzz-devel freetype-devel fontconfig-devel dbus-devel

bench/bench.py compares clients and servers over emulated links. Run it with
`uv run bench/bench.py --help` to see what it measures and how.


Client
------

    blood-rdp HOST -u NAME [-d DOMAIN] [--port PORT] [--size WxH] [--full-screen]
              [--all-monitors] [--no-sound] [--microphone] [--no-clipboard] [--printer[=NAME]]
    blood-rdp FILE.rdp

The client asks for the password, or takes it from BLOOD_RDP_PASSWORD. With a
password it logs in with network level authentication, without one over plain TLS,
where some servers ask on their own screen. It remembers the certificate of each
server on the first connection and refuses to connect if it changes, unless
--replace-pin names the new one or an authority that your computer trusts vouches
for it. The certificates are kept in ~/.config/blood-rdp/known_hosts.

An .rdp file may name the server, the user, a gateway and the size. Options on the
command line count more. Folders and the microphone are never shared because a file
says so.

    blood-rdp HOST -u NAME --gateway HOST[:PORT] [--gateway-user NAME]

goes through a Remote Desktop Gateway, with the same login or with another one, for
which it asks or takes the password from BLOOD_RDP_GATEWAY_PASSWORD. It uses WebSocket
when the gateway offers it and falls back to the older HTTP transport otherwise, with
NTLM, Basic or a token from the gateway's web page, which comes in an .rdp file or in
BLOOD_RDP_GATEWAY_TOKEN. An authority that your computer trusts has to vouch for a new
gateway, or you name its certificate with --replace-pin. This has been tried with rdpgw,
not yet with the gateway of Windows.

Ctrl+Alt+Enter enters and leaves full screen. There, all other keys go to the
server, also those that your own desktop would act on, such as Alt+Tab. With
--all-monitors (or `use multimon:i:1` in an .rdp file), the session fills every
monitor with its own window.

If the network fails, the window stays, with a darker picture, and the client
connects again until you close it. A gap of some seconds does not end the session
at all.

The server hears which layout your keyboard has when you connect, and which time
zone you are in.

Windows servers with Remote Desktop Services give each computer a license. It is
kept in ~/.config/blood-rdp/licenses and shown again the next time.

If a server sends the client on to another one, as farms and GNOME's remote login
do, the client follows.

It understands the RDP 8 graphics pipeline with H.264, RemoteFX (also
progressive), ClearCodec and planar pictures, and plain bitmaps from older
servers.

    blood-rdp HOST -u NAME --drive NAME=FOLDER [--drive NAME=FOLDER]... [--drive-read-only]

shares folders with the server, so that files can be copied both ways. Windows
shows them in the Explorer, blood-rdp-server in ~/tsclient, and xrdp in
~/thinclient_drives, where names have at most 8 characters. The server can read, change and delete everything in these
folders, or only read with --drive-read-only. It cannot get out of them: links
are not followed and not shown.

--printer shares your printers from CUPS, or only NAME with --printer=NAME. So does
redirectprinters:i:1 in an .rdp file. They appear on Windows as PostScript printers.
This has been tried with a test server, not yet with Windows.

blood-rdp-manager is a window with your saved computers. It starts blood-rdp,
which has to be in the same folder or in PATH, for each one you open, through a
gateway if the computer has one. `blood-rdp-manager FILE.rdp` connects as the file
says, as does a double click on such a file once the program is installed. The
computer only gets on the list if you put it there.


Server
------

    blood-rdp-server -u NAME [--bind ADDRESS] [--port PORT] [--display :N] [--start COMMAND]

Shares the desktop that it runs in, on X11 or Wayland, or the X11 display :N, with up
to 32 clients at a time. They all see and control the same screen. Only NAME may
connect, with the password that the server asks for when it starts or finds in
BLOOD_RDP_PASSWORD. Without -u there is no login, and anyone who can reach the port
sees the screen and can use it. The server listens on 127.0.0.1 unless --bind says
otherwise. An address that sent five wrong passwords has to wait for a minute.

On Wayland it shares the primary monitor of GNOME without a question. Other desktops
ask at the first login what to share. Allow keyboard and mouse there too, or the
question comes again the next time. The answer is kept in
~/.config/blood-rdp/desktop-portal.token. Remove the file to be asked again.

On a Mac it shares the main display, with its clipboard and sound. macOS asks whether the
program that you start it from, such as a terminal, may record the screen and control the
computer. Allow both in System Settings under Privacy & Security, and start the server
again. Without the second, clients only watch. They send Ctrl, Alt and the Windows key,
which are Control, Option and Command here. Microphones are not shared, and --start does
not work.

On Windows it shares the main monitor of whoever is signed in, with its clipboard and sound.
Windows' own Remote Desktop has port 3389 if it is turned on, so choose another with --port,
and let the server through the firewall when Windows asks. It cannot show the lock screen or
the questions for an administrator, and has neither the microphone, the client's folders nor
--start.

With --start the server shares a desktop of its own instead, which runs COMMAND,
such as startxfce4 or openbox-session. It needs Xvfb, which is in the package
xorg-x11-server-Xvfb on Fedora. The desktop starts at the first login, and its
size follows the window of the client that last asked for one. It stays when the
clients leave, and ends with COMMAND or with the server. Its keyboard gets the
layout of the client that came last, if setxkbmap is installed.

To run it whenever you are logged in, put its options into
~/.config/blood-rdp/server.conf, which only you should be able to read:

    BLOOD_RDP_PASSWORD=...
    OPTIONS=-u NAME --start startxfce4

and start it with `systemctl --user enable --now blood-rdp-server`. After
`loginctl enable-linger` it also runs while you are not logged in. To share your
Wayland desktop like this, without --start, also add XDG_SESSION_TYPE=wayland, as the
service may start before the desktop does.

The folders that a client shares are in ~/tsclient while it is connected, or in
~/tsclient-2 and so on if there are more clients. Everybody who uses the screen can
get at them. This needs fusermount3, from the package fuse3. Copies go on while the
last small files are still on their way, so that they are fast on slow networks.
Programs that call fsync wait until the client has everything.

Its certificate and key are made on the first start and kept in
~/.config/blood-rdp/server.pem. Remove the file to get new ones.


Limits
------

The server has had no outside security audit. Use it on a local network or behind a
VPN, and never open its port to the internet.

Kerberos, smart cards, RemoteApp, the UDP transport and hardware codecs are not supported.
In 1 of 7 tries the Windows App ended its first login to the server with error 0x200d. The
cause is not known, and connecting again worked. On Windows, a server that is started by a
scheduled task runs at BelowNormal priority unless the task says otherwise. A click then
took 275 ms instead of 57.

The server needs X11, GNOME on Wayland, or another Wayland desktop whose portal offers
RemoteDesktop. Only the portal of GNOME has been tried. --start needs X11. The session
is resized when the screen changes size, but through a portal it may end then. The
server never changes the size of a screen that it did not start itself. The clipboard
carries plain text up to 1 MiB, pictures, and up to 16384 files and folders. The
client fetches a picture when you leave its window, as only then you can paste it.
What is in files moves while you paste them. The side where you do that needs
Linux and fusermount3, from the package fuse3. xrdp leaves out folders. The client
hears what the server's default output plays, if PulseAudio or PipeWire runs there.
Shared folders have been tried with xrdp, xfreerdp and Windows Server 2025. In
~/tsclient there are no links, and of the rights of a file only whether it is
read-only. The client's microphone is shared only with --microphone, and is on only while a
program on the server records, which needs PipeWire there.


License
-------

See LICENSE.
