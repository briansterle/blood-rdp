# Where RDP loses its time, and what Blood-RDP does instead

This comes from reading the source of FreeRDP 3.34.2, xrdp 0.10.7, xorgxrdp 59d0735 and
gnome-remote-desktop 51.1. Nothing here is measured yet. The predictions are written down first
so that `bench/` can prove them wrong.

RDP itself is not the slow part. The delays below come from timers, sleeps and queues around it.

## What the existing servers do

### FreeRDP shadow server

| What | Where | Cost |
|---|---|---|
| Polls the screen on a timer, 16 times a second at first and 32 at most | `server/shadow/shadow_encoder.c:600`, `X11/x11_shadow.c:1400` | 0 to 31 ms of waiting per change, 0 to 62 ms at first |
| Queues the screen copy, compares, and only then syncs, so it seems to compare the frame before | `X11/x11_shadow.c`, `x11_shadow_screen_grab_disp_locked` | one more interval |
| Sleeps 5 ms in every key press and every key release, holding the lock that capture needs | `X11/x11_shadow.c:443` | 5 ms per key event |
| Compares every pixel of the screen on each tick, changed or not | `shadow_capture.c:197` | CPU, also when idle |
| Joins all changes into one rectangle | `shadow_capture.c:197` | two small changes in opposite corners send the whole screen |
| Sets its rate to `32 / (frames in flight + 1)` | `shadow_encoder.c:69` | the rate falls as distance grows, whatever the bandwidth |

### xrdp with xorgxrdp

| What | Where | Cost |
|---|---|---|
| Waits at least 4 ms for more changes before each capture | `rdpClientCon.c:71` | 4 ms |
| Limits frames to one per 16 ms (H.264), 32 ms (RemoteFX) or 40 ms (bitmaps) | `rdpClientCon.c:4024`, `xrdp.ini` | up to that long under steady change |
| Lets two frames be unacknowledged by default | `xrdp_encoder.c:45` | at most 25 frames a second at 80 ms round trip |
| Captures one frame at a time across three processes | `rdpClientCon.c:3934` | no overlap between capture and encoding |

### gnome-remote-desktop

The best of these. It scales the number of frames in flight with the round trip
(`grd-rdp-gfx-frame-controller.c:111`). It still counts frames, not bytes.

### All four

None of them looks at how much data the socket has not sent yet: there is no
`TCP_NOTSENT_LOWAT`, `SIOCOUTQ` or `TCP_INFO` in any of them. On a slow link, old frames wait in
the kernel's buffer, and a new one cannot overtake them.

## What the existing client does

`xfreerdp` copies each rectangle through the X socket with `XPutImage`, without shared memory, then
waits for the X server with `XSync` on every frame (`client/X11/xf_gfx.c:138`). It sends each input
event in a PDU and a TLS record of its own (`core/input.c`).

## What Blood-RDP does

1. **No timers between an event and its pixels.** The server sleeps until the screen or the client
   has something, then acts at once.
2. **Capture only what changed**, from the display server's own damage reports.
3. **Send tiles, not one big rectangle.**
4. **Encode as late as possible.** The server keeps little unsent data in the kernel and encodes the
   newest picture only when the link can take it. Changes wait as a set of dirty tiles, which costs
   nothing, not as stale frames.
5. **Pace by bytes and round trip**, not by a fixed number of frames.
6. **Input first.** The client sends input before it decodes pictures, and batches what arrives
   together.
7. **One copy to the screen.** The client uploads the changed area and does not wait for the display.

## Predictions to test

- FreeRDP shadow on loopback: about 50 ms at the median from key press to pixel, plus encoding.
- FreeRDP shadow at 80 ms round trip: about 15 frames a second, even with bandwidth to spare.
- xrdp at 80 ms round trip: no more than 25 frames a second.
- A Blood server that follows the list above, on loopback: under 5 ms.

If these hold, ten times lower latency is realistic on a LAN, and several times more frames per
second over distance. Over a long link, the round trip stays. No server can remove it.
