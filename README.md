blood-rdp
=========

A Remote Desktop (RDP) client and server written in Blood.

The client connects to existing RDP servers and the server accepts existing
RDP clients, so either half can be used on its own.


Building
--------

Blood 0.0.29 is required. On Fedora, the libraries come from

    sudo dnf install SDL3-devel libxcb-devel openh264-devel

Then:

    blood build blood_rdp.main -o out/blood-rdp
    blood build blood_rdp_server.main -o out/blood-rdp-server

`blood test` runs the tests. OpenH264 is loaded when a picture starts to move.
If it is missing, the server sends everything without loss instead.


Client
------

    BLOOD_RDP_PASSWORD=... blood-rdp HOST -u NAME [-d DOMAIN] [--port PORT] [--size WxH]

With a password the client logs in with network level authentication, without
one over plain TLS. It remembers the certificate of each server on the first
connection and refuses to connect if it changes. The certificates are kept in
~/.config/blood-rdp/known_hosts.


Server
------

    BLOOD_RDP_PASSWORD=... blood-rdp-server -u NAME [--bind ADDRESS] [--port PORT] [--display :N]

Shares an X11 display. Only NAME may connect. Without -u there is no login, and
anyone who can reach the port sees the screen and can use it. The server listens
on 127.0.0.1 unless --bind says otherwise.


Limits
------

The server needs X11, serves one client at a time and ends the session when the
screen changes size. There is no sound, clipboard, or drive and printer sharing.


License
-------

See LICENSE.
