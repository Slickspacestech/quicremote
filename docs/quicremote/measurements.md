# QuicRemote measurements

Phase 2 asks one question: is the QUIC path with the native viewer as quick as the WebRTC
path it replaces, and does it stay usable on bad links? This page has the loopback results,
what changed because of them, and how to run the same measurements between two PCs.

## Terms

Every delay is measured from the moment the host took the picture.

| Name | Ends when |
|---|---|
| encode | the encoder hands the frame back (host). For the synthetic source this includes drawing the scene |
| arrived | the frame's last byte reaches the viewer |
| decoded | the decoder hands the picture back |
| drawn | the viewer has queued the draw. It does not wait for the GPU |
| stamp | the viewer reads the barcode back from the decoded picture. This includes the GPU finishing decode and draw, so it runs ~5 ms above "drawn" on an integrated GPU |
| glass | `qr_glass` sees the barcode on the viewer PC's composed screen (two PCs; see below) |

The first second of a session is left out of the percentiles. The host picks its encoder by
test-encoding each candidate, so the first picture takes ~0.5 s. That is reported on its own
line.

## Loopback, synthetic source

Measured on a laptop with a Ryzen 5 5600H (integrated Radeon, AMD's H.264 Media Foundation
encoder) on 2026-12-15. `qr_host --source synthetic` (1920×1080 at 60 fps, an office scene:
typing, a scroll, a toast, the barcode) runs against `QuicRemoteViewer --headless --stamp`,
directly or through `qr_impair`. Rate control was on, with a 20 Mbit/s ceiling, CUBIC, and
15 s per row.

| Link | Mbit/s used | arrived p50 / p95 | drawn p50 / p95 | stamp p50 / p95 (ms) |
|---|---|---|---|---|
| direct (loopback) | 11.3 | 13.2 / 20.3 | 13.8 / 20.9 | 19.3 / 25.8 |
| 40 ms RTT | 10.2 | 33.6 / 41.3 | 34.2 / 43.1 | 39.0 / 50.6 |
| 40 ms, 1% loss | 6.2 | 35.0 / 99.8 | 39.3 / 112.7 | 44.8 / 117.0 |
| 40 ms, 5% loss | 1.8 | 33.6 / 89.9 | 38.9 / 109.5 | 45.3 / 115.8 |
| 80 ms ±10 jitter, 1% loss | 4.1 | 62.4 / 159.9 | 70.3 / 175.9 | 75.7 / 180.9 |
| 5 Mbit/s cap, 40 ms | 3.2 | 48.2 / 116.3 | 51.5 / 169.3 | 56.4 / 171.2 |
| 2 Mbit/s cap, 60 ms | 1.3 | 60.4 / 174.4 | 70.7 / 549.8 | 75.7 / 554.2 |
| 20 → 3 → 20 Mbit/s steps, 30 ms | 4.8 | 36.2 / 98.0 | 38.6 / 147.8 | 43.5 / 158.5 |

The host used ~3% of the machine's CPU (a third of one core) for capture, encode and send.
The encoder takes ~12 ms per frame at p50.

What the table says:

- **On a clean link, latency is the network plus ~13 ms.** At 40 ms RTT the 95th percentile
  is within 2 ms of the one-way delay plus encode.
- **Under random loss, the tail is retransmission.** A frame that loses a packet waits ~1.5
  RTT for the repair, and the frames behind it wait too, because pictures are shown in order.
  Forward error correction is the fix (open item below).
- **On a capped link, the encoder's big frames are the problem.** Below ~3 Mbit/s, 1080p60
  with motion doesn't fit its budget, and the encoder overshoots. When the viewer gives up on a
  late frame (500 ms), it asks for a keyframe, which is ~100 KB, or 400 ms at 2 Mbit/s.

## What changed because of these runs

Each of these was found here, and each moved the numbers above.

1. **H.264 filler is stripped (`qr/protocol/qr_h264.c`).** AMD's CBR encoder pads every frame
   with filler NAL units up to the bitrate. Microsoft's decoder holds a frame that ends in
   filler until the next frame arrives. That cost half the frames 16.7 ms each (decoded p50
   27 ms → 12.7 ms), and on a still screen the filler was most of the bytes (15.6 → 9.9
   Mbit/s). The host strips it before sending, and the viewer strips it again in case an older
   host sent it.
2. **The encoder's rate-control buffer is one frame, not half a second.** With half a second,
   motion makes frames 3–5× the average size, and each one takes several frame intervals to
   arrive. At 40 ms RTT the 95th percentile went from 70 to 42 ms.
3. **No periodic keyframes.** The viewer asks for a keyframe when it needs one. The default of
   one every 4 s only added bursts, so now there is one every 2 minutes, as a backstop.
4. **Rate control follows a standing queue, not loss.** At first, any loss or late frame cut the
   bitrate by 20%. At 1% random loss that pinned the host at ~2 Mbit/s with 189 skipped frames.
   Now a cut needs one of three things:
   - even the quickest frame of a 250 ms window waits well past the path's minimum RTT;
   - a capture was skipped because the send pipe was full;
   - loss is over 10%.

   After a cut, the controller holds for a few RTTs while the queue drains. The smoothed RTT is
   not used, because every big frame raises it: it read a 5 Mbit/s link as full at 2 Mbit/s.
   The viewer acknowledges within 1 ms; the default 25 ms ACK delay made one-packet frames
   look queued.
5. **CUBIC stays the default.** msquic's BBR (v1) carries more under heavy random loss, but on a
   stable path it enters ProbeRTT every 10 s. Its minimum RTT refreshes only on a strictly lower
   sample, and ProbeRTT caps the window at 4 packets for 200 ms or more. With the picture moving,
   that is a 250 ms stall every 10 s. `--bbr` on both tools switches to BBR, to compare on real
   links.

## Open items

- **Thin links.** Below ~3 Mbit/s, step down to 30 fps or 720p before the encoder overshoots.
  Also recover from a lost frame more gently than a full keyframe (intra refresh, or a longer
  wait while the frame is still in flight rather than reset).
- **Loss.** Forward error correction for frames on lossy paths. msquic has none, so it would
  sit above it.
- **BBR.** If msquic is ever built from source, a ProbeRTT that keeps half the window (as in
  BBRv2) would remove the stall.
- **First picture.** Remember the encoder that won, per machine, instead of test-encoding
  every candidate at each session start.

## Running it

### On one PC (loopback, no screen capture)

```powershell
$bin = "$env:LOCALAPPDATA\QuicRemoteBuild\qr\Release"
& $bin\qr_host.exe --source synthetic --port 50555 --once     # prints "fingerprint <hex>"
& $bin\qr_impair.exe --listen 127.0.0.1:50556 --to 127.0.0.1:50555 --delay 20 --loss 1   # optional
& $bin\QuicRemoteViewer.exe --connect 127.0.0.1:50556 --pin <hex> --headless --seconds 15 --same-clock --stamp --csv frames.csv
```

`qr_host --log-adapt` prints every bitrate change and its reason. `--fixed-bitrate
--bitrate N` turns rate control off. `--vbv-frames N` changes the encoder's buffer.

### Between two PCs (real desktop, glass to glass)

Neither tool installs anything. Both are console programs that run in the signed-in session.

On the **host PC**:

```powershell
qr_stampwin.exe                    # a barcode window, bottom left, always on top; drag it anywhere
qr_host.exe --port 50555           # the real desktop; prints the fingerprint
```

On the **viewer PC**:

```powershell
QuicRemoteViewer.exe --connect <host-ip>:50555 --pin <hex>
qr_glass.exe --clock <host-ip> --seconds 30 --csv glass.csv
```

`qr_glass` finds the barcode on the viewer PC's own screen, wherever the viewer shows it. For
every new stamp it reports how old it was when that screen was composed. It gets the host's
clock from `qr_stampwin` over UDP 50577 and prints the offset's error bound, half the best
round trip. Allow that port in the host's firewall prompt.

The same pair measures any viewer the same way: TailRemote's browser viewer, or RustDesk. Open
it full screen on the same host and run `qr_glass` again. If the viewer scales the host's screen
down so far that a barcode cell is under ~4 px, start `qr_stampwin --cell 20`.
