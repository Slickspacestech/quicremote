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

## Two PCs, first run (build 1)

On 2026-12-15 we ran the real desktop path. The host was a desktop with an AMD Radeon
integrated GPU and a 3440×1440 screen at 100 Hz. The viewer was a laptop with a 2944×1840
screen. They were in different places, joined by a WireGuard tunnel across the internet, with a
ping of 41–400 ms (it swung a lot). Glass to glass, 30 s, while scrolling and dragging windows
on the host:

| Viewer | p50 | p95 | p99 | max (ms) | new pictures/s |
|---|---|---|---|---|---|
| QuicRemote, build 1 | 67.7 | 132.0 | 171.4 | 339.0 | 48 |
| RustDesk (probably relayed) | 75.0 | 136.3 | 184.4 | 333.6 | 28.5 |

The clock offset between the PCs is good to ±21 ms (half the best round trip), so treat each
column as ±21 ms. The QuicRemote viewer drew a picture 36.9 ms (p50) after the host took it.
That is 16.5 ms more than the best one-way time: capture, encode, decode and draw. The network
made up the rest.

This was not like for like. RustDesk was probably relayed, and its frame rate setting was at
its default of 30. A LAN run with RustDesk connected directly comes next. The host's log showed
two problems, both fixed for build 2 (items 6–8 below):

- **48 pictures/s, not 60.** Encoding took 11.6 ms, so the encoder was not the limit. Windows
  Graphics Capture was holding frames back.
- **The bitrate swung between 0.4 and 16.8 Mbit/s.** Every stall on the tunnel cut the bitrate,
  and it took seconds to climb back.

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
   Now a cut needs one of three things (item 8 refines the second):
   - even the quickest frame of a 250 ms window waits well past the path's minimum RTT;
   - a capture was held back because the send pipe was full;
   - loss is over 10%.

   After a cut, the controller holds for a few RTTs while the queue drains. The smoothed RTT is
   not used, because every big frame raises it: it read a 5 Mbit/s link as full at 2 Mbit/s.
   The viewer acknowledges within 1 ms; the default 25 ms ACK delay made one-packet frames
   look queued.
5. **CUBIC stays the default.** msquic's BBR (v1) carries more under heavy random loss, but on a
   stable path it enters ProbeRTT every 10 s. Its minimum RTT refreshes only on a strictly lower
   sample, and ProbeRTT caps the window at 4 packets for 200 ms or more. With the picture
   moving,
   that is a 250 ms stall every 10 s. `--bbr` on both tools switches to BBR, to compare on real
   links.

Items 6–8 came from the first two-PC run, and were then measured on loopback.

6. **1 ms timers, and no power throttling.** AMD's encoder waits on its own threads. At
   Windows' default 15.6 ms timer tick, one encode took two ticks: 31 ms, about 32 pictures/s.
   Windows 11 also ignores a process's 1 ms timer request while the process is hidden,
   minimized or covered. That is why build 1 ran at full speed in a visible console but would
   not have as a service. Both programs now turn power throttling off for themselves (it also
   covers timer resolution) and ask for 1 ms. Encode went from 31 ms back to 11–13 ms.
7. **60 pictures/s on fast screens.** By default, Windows Graphics Capture delivers a frame
   every 16.7 ms at most. On a 100 Hz screen that lands on every second refresh: 20 ms, 50/s.
   The host now sets the session's minimum update interval to half a frame (Windows 11 24H2,
   build 26100, and later; older builds keep the old limit). The sender then captures on a
   fixed 60/s grid, so a 100 Hz source gives 60 pictures/s, not a drifting rate.
   `--capture-min-ms`
   overrides the interval, and `--source-fps` redraws the synthetic scene faster than it is
   sent.
8. **Stalls no longer cut the picture for seconds.** A Wi-Fi hiccup or a busy uplink stops the
   path for a few hundred ms and then delivers the backlog in one burst. Build 1 read each one
   as a full link: it cut the bitrate, held, and climbed back over seconds. That is the 0.4–16.8
   Mbit/s swing above. The controller now tells the two apart:
   - **Stall:** the pipe is full, almost nothing arrives, loss is 2% or less, and no keyframe
     or other big frame is still crossing.
   - **Too small:** acks keep arriving while the pipe stays full. That still cuts.

   A run of cuts next to a stall, under 3 s and without loss, returns to its starting bitrate
   once the link has been clean for half a second. If congestion is back within 1 s, the return
   is undone and not tried again for 20 s. A stall that lasts a second (4 windows) cuts like
   congestion. `qr_impair --spike` makes such a link. The table below is 3 runs of 20 s per row,
   medians, against build 1's controller. Both hosts had the timer fix.

| Link (`qr_impair`) | Mbit/s, build 1 → 2 | drawn p50 (ms) | drawn p95 (ms) |
|---|---|---|---|
| direct | 12.96 → 13.09 | 12.0 → 12.1 | 13.7 → 13.5 |
| 250 ms spikes every 3 s, 44 ms RTT | 3.05 → 8.89 | 41.4 → 42.5 | 285.6 → 285.1 |
| the same spikes on a 5 Mbit/s cap | 2.45 → 2.88 | 48.1 → 56.4 | 295.3 → 300.5 |
| 5 Mbit/s cap, 40 ms | 3.31 → 3.35 | 51.9 → 53.3 | 129.1 → 146.2 |
| 2 Mbit/s cap, 60 ms | 1.14 → 1.17 | 59.8 → 61.5 | 153.3 → 223.3 |
| 20 → 3 → 20 Mbit/s steps, 30 ms | 4.49 → 4.21 | 32.0 → 32.3 | 127.7 → 103.8 |
| 40 ms, 1% loss | 5.63 → 4.29 | 43.0 → 42.1 | 106.0 → 107.0 |
| 40 ms, 5% loss | 1.41 → 1.40 | 43.9 → 44.1 | 124.6 → 114.6 |
| 80 ms ±10 jitter, 1% loss | 2.86 → 2.58 | 62.8 → 62.5 | 177.7 → 192.1 |

On the spike link, build 2 sends three times the bitrate at the same delay. The p95 there is
the spikes themselves: 400 ms of every 3 s get 250 ms more delay. On a clean link and under
5% loss nothing changed.

Three runs per row are not enough to tell a 20% difference from noise on a lossy link. At 1%
loss, six runs of each build gave 3.6–5.7 Mbit/s (build 1) and 3.8–5.6 (build 2), so the
5.63 → 4.29 above is not a regression. One rule did cost bitrate. An earlier build 2 spent the
window that closes a run of cuts without climbing. It got about half the bitrate on the
jitter link in 5 interleaved runs (1.46 against 2.90 Mbit/s), so the window now climbs too.
That version also had a lower p95 on the capped links (111.8 at 5 Mbit/s, 142.1 at 2), and
over the same 5 runs at 2 Mbit/s its p95 median was 158 against 207. On the capped links,
build 2 now trades some tail for bitrate (open item below). Spikes on a link already near its
cap cost 8 ms at p50: after each spike the sender goes back to the cap. The max (not shown)
varies too much to compare over 3 runs.

Without the grid, the sender follows the source. Build 1's sender sends 90 pictures/s from a
synthetic scene redrawn 100 times a second. Build 2 sends 60.1/s from a 100/s or 144/s source
at the same delay (drawn p50 12.1 ms).

## Two PCs on one network (builds 1–5)

On 2026-12-15 we ran two laptops on the same office Wi-Fi network (ping p50 3.3 ms, with
spikes to 130–250 ms). The host has Intel UHD Graphics and an NVIDIA RTX 3060 (hybrid
graphics: the Intel GPU drives the panel) and a 2560×1440 screen at 165 Hz. The viewer has a
2560×1440 screen. `qr_stampwin` ran on the host and `qr_glass` on the viewer, with the clock
good to ±1 ms.

First the user ran build 1 against RustDesk connected directly, one at a time, scrolling Edge
by hand:

| Viewer | p50 | p95 | p99 | max (ms) | pictures/s |
|---|---|---|---|---|---|
| QuicRemote, build 1 | 50.5 | 104.3 | 128.5 | 153.3 | 45 (54 when steady) |
| RustDesk, direct | 100.4 | 215.1 | 340.8 | 457.8 | 22 (28–32 when steady) |

After that the runs were scripted, the same each time. There were 30 s of an idle screen
(only the stamp changing), then 30 s while Edge scrolled a long page by itself at 165 Hz.
Each row below is one run:

| Run | idle p50 / p95 | scrolling p50 / p95 / p99 (ms) | pictures/s scrolling | host encode scrolling, p50 / p95 (ms) |
|---|---|---|---|---|
| build 2, Intel driver from 2021 | 47.7 / 65.7 | 65.5 / 77.9 / 84.4 | 37 | 25–39 |
| build 2, current Intel driver | 40.3 / 47.0 | 52.0 / 64.2 / 70.1 | 56 | 15–16 / 21–24 |
| build 3 | 40.7 / 47.4 | 47.4 / 59.4 / 65.4 | 58 | 15 / 20–22 |
| build 3, `--gpu-priority high` | 41.0 / 47.7 | 52.9 / 66.7 / 78.1 | 55 | 15 / 21 |
| build 3, NVIDIA set as preferred GPU | 41.7 / 48.4 | 53.7 / 66.0 / 72.2 | 54 | 16 / 23 |
| build 4 | 42.1 / 49.0 | 61.4 / 74.0 / 85.1 | 33 | 15 / 21 |
| build 5, run 1 | 43.1 / 49.8 | 50.0 / 74.3 / 92.3 | 58 | 15 / 21 |
| build 5, run 2 | 43.5 / 49.8 | 50.3 / 62.4 / 68.7 | 57 | 15 / 22 |

What the runs showed:

- **The old graphics driver was the biggest single cost.** With Intel's 2021 driver, encoding
  took 25–39 ms per frame while Edge scrolled. The current driver took 15–16 ms, which lifted
  the frame rate from 37 to 56 pictures/s and cut the p50 by 13 ms.
- **GPU priority did not help on Intel.** The `--gpu-priority high` run raised the process's
  GPU scheduling class (as OBS does), but scrolling still took 15 ms to encode. One run varies
  from the next by ~6 ms at p50 (47.4–53.7 ms across the three build 3 runs), so single runs
  can't show anything smaller. The switch stays, defaulting to `normal`.
- **On a hybrid laptop, capture runs on the GPU that drives the panel.** Setting the RTX 3060
  as the preferred GPU for `qr_host.exe` changed nothing: the log still said "captured on Intel
  UHD Graphics". Encoding on the NVIDIA card would mean copying every frame across to it.
- **Most of the idle 40 ms is the screens, not QuicRemote.** The viewer put each picture on
  screen 16.5 ms (p50) after the host captured it. The rest happens outside QuicRemote, and
  RustDesk pays it too:
  - on the host, drawing the stamp, composing it at 165 Hz and Windows Graphics Capture
    handing it over;
  - on the viewer, composing the picture, scanning it out at 60 Hz, and `qr_glass` capturing it.
- **Intel's encoder sometimes refuses a frame.** In 2 of the 3 build 3 runs, the async encoder
  turned down a frame it had asked for (`MF_E_NOTACCEPTING`, 0xC00D36B5). Build 2 then
  encoded in software for the rest of the session, at 10 pictures/s on this screen. Item 10
  below fixes it.
- **Build 4 cut the frame rate on a LAN.** Scrolling started with a burst over the 20 Mbit/s
  target, and build 4 took that for a thin link. It dropped to 30 pictures/s and never came back,
  because pictures at 30 are bigger. Build 5 steps the frame rate only below 5 Mbit/s (item 15).
  Build 5 run 1's p95 includes a ~3 s dip in the link during the scroll.
- **Every encoder error came right after a bitrate raise**, and the encoder set its mean before
  its maximum (item 16). A stress run proved it: the link swung between 20 and 2 Mbit/s every
  5 s (`qr_impair` on the viewer), with the real desktop, idle and then scrolling. Over 140 s
  each:

  | Build | bitrate changes | encoder errors | pictures/s | arrived p50 / p95 / max (ms) |
  |---|---|---|---|---|
  | 3 | 219 | 3 (`MF_E_NOTACCEPTING`) | 13.9 | 42.8 / 437.5 / 2240.8 |
  | 5 | 208 | 0 | 17.9 | 30.6 / 410.5 / 1050.4 |

  Both runs sent ~200 keyframes, one every 0.7 s. On a link that keeps collapsing, a full
  keyframe after every loss is the next cost (see "Thin links" under open items).
- **A Wi-Fi spike.** In one run the round trip rose to 50–67 ms for ~3 s. Rate control cut from
  20 to 2.7 Mbit/s and was back at 20 within ~15 s.

### What changed for builds 3–5

9. **An encoder error no longer means software for the session** (build 3). The host reopens
   the hardware encoder, and gives up on it only after 3 failures in a row. After a minute on
   software it tries the hardware again.
10. **A refused frame is retried** (build 4). The encoder waits up to 250 ms for the async
    encoder to ask for input again, emptying its output meanwhile, then tries once more.
11. **Thin links lower the frame rate** (builds 3 and 4). A cut steps 60 → 30 → 20 → 15 → 10
    pictures/s when the encoder's smallest picture at the current rate won't fit the target.
    The encoder's bitrate is scaled by configured ÷ current rate, so each frame's budget stays
    the same. There is no cut for 3 s after an encoder opens, because opening blocks the send
    pipe and looks like a thin link: one build 3 run spent its first 12 s at 30. The rate
    climbs back once the busiest picture of the last few seconds fits. Climbing on the last
    window alone went up on a quiet moment and straight back down.
12. **Faster recovery after a long bad stretch** (build 3). The bitrate climbs 1.25× a window
    while it is under 60% of what a clean window carried in the last 30 s.
13. **`--gpu-priority normal|high|realtime`** (build 3). high and realtime need
    SeIncreaseBasePriorityPrivilege (an elevated host or the service). The host log names the
    GPU it captures and encodes on.
14. **`qr_glass` leaves out stamps that decode to an impossible time**, and says when stamps
    stop arriving.
15. **Frame-rate steps only on thin links** (build 5). Item 11 applies only below
    max(4 × the minimum, ¼ of the maximum bitrate), 5 Mbit/s by default. Above that, the
    frame rate climbs back whatever the picture size.
16. **Bitrate changes reach the encoder safely** (build 5). When raising, the maximum and the
    VBV buffer change before the mean; when lowering, after it. `setBitrate` only records the
    target, and the next frame applies it once the encoder asks for input. Intel's async
    encoder reads the settings on its own thread, so it could see a mean above the maximum.

## Files beside video (build 10)

File data used to go out with a fixed 16 MB unacknowledged window. msquic sends video first, but
once file data is in the network it sits in the same bottleneck queue, and CUBIC fills it. In
build 7, between the two test PCs, a 7.3 MB send raised the video's ack p95 to ~150 ms. Build 10
paces file data by the round trip (`qr/common/qr_bulk_pacer.h`). It grows a window of its own
while the smoothed RTT is within max(5 ms, min RTT / 8) of the minimum, and cuts it past twice
that. Files give way before the video's own rate control reacts at max(15 ms, min RTT / 2).

Loopback bench: synthetic host, headless viewer, `qr_impair --delay 10 --rate 20000 --queue 100`
(20 Mbit/s each way, 100 ms drop-tail queue). The viewer sends a 30 MB file 8 s in
(`--send PATH --send-at 8 --status-log`; host `--files-to DIR`). Both sides take
`--no-bulk-pacing` for the old behaviour. Two runs each:

| | Host cuts for "queueing" | Worst video second during the send | File |
|---|---|---|---|
| Not paced | 15, 16 | 10 fps 0.2 Mbit/s; 30 fps 0.3 Mbit/s | done in < 11 s* |
| Paced | 1, 2 | 56 fps 13.4 Mbit/s; 58 fps 14.8 Mbit/s | 8.3 Mbit/s; 3.9 Mbit/s |

\* "Sent" means handed to msquic, and up to 16 MB was still in flight then.

- **Not paced:** the file goes the other way from the video, but the video's acknowledgements
  queue behind it on the viewer's uplink. The host read ~70 ms of queue and cut the video to
  1.75 Mbit/s and 20 fps for about 20 s.
- **Paced:** the video was untouched. Files get what the video leaves. Here the video sat at its
  20 Mbit/s cap and filled the downlink, and the file's round trip sees that queue too, which
  can't tell the direction apart. So the file got 4–8 Mbit/s of the idle 20 Mbit/s uplink. An
  office desktop's video is usually a few Mbit/s, which leaves files far more.

## Sound (build 12)

Loopback, synthetic host with `--audio-tone` (a 20 ms Opus packet per QUIC datagram, 128 kbit/s),
headless viewer `--sound` (decoded and counted against the clock, played nowhere), 15 s each,
video streaming beside it:

| Link (`qr_impair`) | Packets | Concealed (lost) | Ran dry | Skipped | Buffer at the end |
|---|---|---|---|---|---|
| Direct | 751 | 0 | 0 | 0 | 60 ms |
| 20 ms delay, 10 ms jitter, 3% loss | 723 | 19 | 1 | 0 | 80 ms |
| 15 ms delay, 4 Mbit/s, 100 ms queue | 743 | 2 | 1 | 0 | 80 ms |
| 120 ms delay, 20 ms jitter | 712 | 0 | 0 | 0 | 60 ms |
| 300 ms stall every 4 s | 747 | 0 | 3 | 31 | 120 ms |

A stall longer than the buffer always leaves a gap; after it the backlog beyond 240 ms is skipped
so the sound doesn't stay late. Between the test laptops, the SYSTEM service's real loopback
capture (the PC playing digital silence from session 0 through `qr_playtest`) sent 750 packets
in 15 s, all played, none lost.

## Lock screen on the GPU encoder (build 13)

The SYSTEM service on a locked laptop (2560x1440, Intel UHD) has to capture with GDI. Until
build 12 those pictures were also encoded on the CPU; build 13 copies them to a GPU texture for
the hardware encoder. Headless viewer on the other laptop, 45 s, the lock screen showing:

| Build | Encoder | qr_host CPU | Encode p50 | New pictures/s | Glass |
|---|---|---|---|---|---|
| 11–12 | software | about 115% of a core | n/a | about 10 | n/a |
| 13 | h264_mf (GPU) | 13–27% of a core | 8–11 ms | 9.3 | drawn p50 13.3 ms after capture |

The first picture after a switch to GDI takes about 1.8 s while the host measures its encoders;
the choice is cached per adapter and size, so the next switch is quick.

## Privacy mode (build 14)

The SYSTEM service on an unlocked laptop (htlt01, 2560x1440, Intel UHD) with `qr_stampwin`
redrawing on its screen; headless viewer on the other laptop with `--luma --privacy-at 12
--privacy-off-at 27`, 40 s. The luma is the mean of a 1-in-16 sample of the decoded picture:

| Time | Privacy | Mean luma | Near black |
|---|---|---|---|
| 1.6–9.4 s | off | 44 | 1% |
| 11.0–24.9 s | on | 43–44 | 1% |
| 25.9–38.6 s | off | 44 | 1% |

527 new pictures (13.9/s) throughout, so capture kept running while the notice was up and
left it out (were it captured, the picture would read about 16 and 100% near black). That the
notice shows on the PC's own screens and that its keyboard and mouse are blocked needs a person
at the PC.

## First picture (build 15)

How long the first picture takes, from its capture to the viewer's screen (headless viewer, the
other laptop, the SYSTEM service on each):

| Host | Before | Build 15 | Where the time went |
|---|---|---|---|
| ENLT01, locked (GDI, Intel UHD) | 1,768 ms | 412 ms | encoder picked in 211 ms |
| htlt01, unlocked (DXGI, Intel UHD + RTX 3060) | 4,342 ms (first viewer), 1,699 ms (later) | 543 ms | encoder picked in 436 ms (was 1,164 ms) |

Two causes. Upstream opens every encoder candidate and measures it on 16 frames when the first
picture is already waiting (3.4–5.8 s on htlt01, where it also tries the RTX's MFT and fails);
the host now does that at start, per adapter and size, in the background. And with no viewer,
the warm-up thread was the process's only MTA thread: leaving it tore the MTA down, which
unloads every DLL COM loaded, so the next open loaded Intel's encoder DLLs again (~0.7 s). The
host now holds the MTA (`CoIncrementMTAUsage`) and Media Foundation for its lifetime.

## Picture fidelity (build 30)

Builds 28 and 29 showed more blocks, smears and soft text than RustDesk on Wi-Fi and thin
links. [references.md](references.md) has the comparison and the changes. Delay alone can't
show a garbled picture, so build 30 first added a fidelity measurement:

- The host's `--dump-y N DIR` writes the luma of every Nth picture as the encoder gets it.
- The viewer's `--psnr DIR` (same PC) compares what it decoded with it.
- **p5 PSNR** is the 5% worst pictures; **min** is the single worst.
- Under ~30 dB a picture looks visibly blocky or smeared.

`qr/tools/bench_loopback.py` ran both builds, interleaved, 5 runs per row, 20 s each.

**Setup.**

- Laptop with a Ryzen 5 5600H (AMD's H.264 Media Foundation encoder), 2026-12-17.
- Synthetic 1080p60 office scene, with the barcode.
- Every 10th picture compared.

**Links** (`qr_impair`):

| Link | Shape |
|---|---|
| direct | plain loopback |
| loss1 | 40 ms RTT, 1% loss |
| cap5 | 5 Mbit/s, 40 ms RTT |
| cap2 | 2 Mbit/s, 60 ms RTT |
| steps | 20 ↔ 2 Mbit/s every 5 s |
| spike | 250 ms stalls every 3 s |
| wifi | 60 ± 10 ms, 1% loss, 8 Mbit/s |

Medians:

| Link | Build | Mbit/s | drawn p50 / p95 (ms) | keyframes asked | PSNR p5 / min (dB) | pictures < 30 dB |
|---|---|---|---|---|---|---|
| direct | 29 | 12.6 | 18.0 / 22.4 | 1 | 57.6 / 27.3 | 1 |
| | 30 | 8.2 | 17.8 / 22.8 | 0 | 61.3 / 55.4 | 0 |
| loss1 | 29 | 2.0 | 37.0 / 123.2 | 2 | 34.9 / 25.7 | 2 |
| | 30 | 7.0 | 37.7 / 96.6 | 0 | 55.6 / 51.2 | 0 |
| cap5 | 29 | 3.2 | 80.0 / 213.8 | 2 | 32.9 / 24.8 | 3 |
| | 30 | 2.5 | 65.1 / 97.3 | 0 | 48.3 / 25.9 | 1 |
| cap2 | 29 | 1.1 | 107.4 / 386.3 | 3 | 32.3 / 27.3 | 2 |
| | 30 | 1.5 | 95.2 / 282.7 | 0 | 42.3 / 32.8 | 0 |
| steps | 29 | 2.5 | 45.3 / 484.8 | 4.5 | 29.2 / 25.6 | 3 |
| | 30 | 3.0 | 40.9 / 623.1 | 0 | 40.8 / 31.3 | 0 |
| spike | 29 | 9.0 | 39.8 / 288.7 | 2 | 44.5 / 24.8 | 2 |
| | 30 | 7.2 | 40.2 / 288.0 | 0 | 56.5 / 48.8 | 0 |
| wifi | 29 | 2.4 | 64.3 / 217.5 | 2 | 35.8 / 25.5 | 2 |
| | 30 | 4.3 | 74.1 / 167.6 | 0 | 50.6 / 44.5 | 0 |

(One build 29 `steps` run never connected, because the bench reused a port that was still
taken. It is left out of that row, and the bench now retries such a run.)

What the table says:

- **Build 29's worst pictures were 24–27 dB on every link, even direct.**
  - Those were the starved keyframes it asked for after giving up on a frame, plus the
    pictures built on them.
  - Build 30 asks for none. Every link's worst 5% is 12–21 dB better, except where the cap
    leaves no room (2 Mbit/s: +10 dB).
- **Under loss and on Wi-Fi, build 30 also uses the link.**
  - Build 29's keyframe requests kept knocking the rate controller down: 2.0 and 2.4 Mbit/s.
  - Build 30 settles at 7.0 and 4.3.
- **Direct uses fewer bits** for a better picture: 8.2 vs 12.6 Mbit/s. That is High profile
  and `QualityVsSpeed` 50.
- **The cost is the tail after a sudden drop.**
  - On `steps`, drawn p95 is 623 ms against 485 ms.
  - Build 29 skipped a frame that was late by 500 ms. Build 30 waits for it, as RustDesk
    does, and catches up with a keyframe only when it is more than a second behind.
  - Under random loss and on Wi-Fi, the tail is shorter than before.
- **The first keyframe** gets 4 frames' worth of bits (`--key-budget`). In 2 runs before the
  rest of build 30, it went from 29.8 to 54 dB on a direct link, and from 29.9 to 46.5 dB at
  5 Mbit/s.
  - AMD's encoder sizes a keyframe by the bitrate, not by the buffer size: raising
    `CODECAPI_AVEncCommonBufferSize` alone changed nothing.

### Flags measured along the way (fewer runs)

- **`--max-qp 38`**: no measurable effect on these links.
- **`--ladder full`** (75% / 50% picture size):
  - On `cap2` in one run, drawn p50 went from 106 to 66 ms.
  - It also stepped down on `cap5`, where the picture didn't need it. The rate controller
    climbs only while the encoder fills its budget, and it sat near 2 Mbit/s on the 5 Mbit/s
    link even while busy.
  - It stays off by default (`--ladder fps`) until real links show which is better.
- **Still refinement.**
  - Setup: build 30 only, 5 runs per row, 30 s, `--no-stamp --steady-caret`, so the scene's
    idle 4.8 s are truly still. Every picture compared.
  - Fixed 8 resends (build 29), adaptive (up to 30, stop under ~2 KB) and endless (`-1`)
    differed by under 1 dB: still pictures p50 44.0 / 44.5 / 44.5 dB on `direct`, 43.0 /
    42.5 / 43.6 on `cap2`.
  - AMD's resends never came out under 2 KB, so the adaptive stop never fired, and adaptive
    behaved like "30 resends". The encoder's still picture is about as good as it gets after
    the first few.
  - Check the stop on Intel before relying on it.

## HEVC and FFmpeg's encoders (Phase 5d)

**Setup.** The same laptop and scene as build 30 (Ryzen 5 5600H, AMD Radeon, synthetic 1080p60,
every 10th picture compared), FFmpeg `n9.1-qr2`, 2026-12-17.

**HEVC against H.264, both from AMD's Media Foundation encoder** (5 interleaved runs, 20 s).
H264F is H.264 decoded by the viewer's FFmpeg decoder instead of Media Foundation's.

| Link | H.264 Mbit/s | drawn p50 | p5 / min dB | H264F p5 / min | HEVC Mbit/s | drawn p50 | p5 / min dB |
|---|---|---|---|---|---|---|---|
| direct | 8.6 | 15.4 | 60.6 / 55.6 | 61.3 / 55.6 | 8.0 | 14.1 | 55.4 / 50.1 |
| loss1 | 6.9 | 39.6 | 55.4 / 52.2 | 55.6 / 51.5 | 5.9 | 37.5 | 49.9 / 43.6 |
| cap5 | 3.0 | 64.6 | 48.9 / 41.9 | 48.2 / 29.0 | 2.9 | 59.4 | 42.2 / 32.6 |
| cap2 | 1.6 | 94.9 | 41.2 / 35.0 | 43.2 / 38.4 | 1.4 | 96.0 | 31.3 / 24.6 |
| steps | 3.1 | 39.3 | 43.8 / 30.4 | 40.8 / 29.8 | 2.7 | 43.9 | 36.0 / 27.9 |
| spike | 7.2 | 38.8 | 58.2 / 54.9 | 57.6 / 53.2 | 6.6 | 37.4 | 51.5 / 46.2 |
| wifi | 4.5 | 76.6 | 51.9 / 41.6 | 52.2 / 50.1 | 4.5 | 69.3 | 49.2 / 43.5 |

- AMD's HEVC is 1–7 ms faster to the screen, and **3–10 dB worse** on every link, worst on the
  thin ones. `--codec h264` stays the default; HEVC is for a GPU whose HEVC encoder measures
  better.
- The FFmpeg decoder draws H.264 as Media Foundation's does.

**AMD's encoder through FFmpeg (`h264_amf`), rate control** (1 run, 10 s; `--ffmpeg-opts`):

| AMF setting | direct Mbit/s | direct p5 / min dB | cap2 p5 / min dB |
|---|---|---|---|
| Media Foundation (for comparison) | 7.5 | 59.9 / 55.6 | 41.7 / 40.2 |
| `rc=cbr`, the hwcodec setting | 4.5 | 39.1 / 23.1 | 34.5 / 23.1 |
| `rc=cbr` with `--vbv-frames 4` | 4.3 | 37.6 / 34.8 | 31.2 / 26.7 |
| `rc=vbr_latency` | 4.7 | 43.6 / 27.0 | 35.0 / 27.0 |
| `quality=quality`, `--vbv-frames 4` | 4.2 | 45.6 / 35.4 | 40.3 / 35.4 |
| `enforce_hrd=0` | 4.5 | 43.3 / 43.0 | 42.6 / 40.2 |
| **`rc=hqcbr`** | 8.9 | **57.0 / 55.6** | **40.0 / 39.7** |

- Plain CBR keeps every picture inside a one-frame buffer, so it uses half the bitrate and the
  first keyframe comes out at 23 dB. AMD's Media Foundation encoder sizes its keyframes by the
  bitrate and ignores the buffer (build 30), which is why it never showed this.
- High-quality CBR matches Media Foundation, so it is the AMF default.

**Media Foundation against FFmpeg AMF (`hqcbr`), H.264 and HEVC** (3 runs, 15 s):

| Link | MF H.264 p5 / min | AMF H.264 p5 / min | MF HEVC p5 / min | AMF HEVC p5 / min |
|---|---|---|---|---|
| direct | 60.6 / 55.6 | 60.2 / 55.6 | 55.4 / 49.6 | 55.0 / 49.8 |
| cap5 | 51.1 / 42.4 | 49.7 / 45.6 | 49.8 / 33.5 | 44.4 / 39.2 |
| cap2 | 41.7 / 39.1 | 40.1 / 39.7 | 34.4 / 26.8 | 37.6 / 36.1 |
| wifi | 50.4 / 48.7 | 52.4 / 51.4 | 47.4 / 43.9 | 46.2 / 37.9 |

- AMF and Media Foundation are within ~2 dB of each other. AMF's worst pictures are better on
  the thin links, and its drawn p95 on `cap2` was 262 ms against 375.
- AMF opens in ~30 ms; Media Foundation's pick took 0.5–3.5 s here. Both encode at about the
  same speed.
- So on AMD, FFmpeg brings no better picture. It stays opt-in (`--ffmpeg-encoders all`), and the
  default drives only NVIDIA's encoder through FFmpeg (NVENC below).

**NVIDIA's encoder through FFmpeg (`h264_nvenc`), against NVIDIA's Media Foundation encoder.**
A laptop with an RTX 3060 (the synthetic scene drawn on it, `--synthetic-gpu nvidia`), 2 runs
of 15 s per row, 2026-12-17. Media Foundation runs NVIDIA's encoder as upstream does: VBR with a
minimum QP of 20.

| Encoder | direct Mbit/s | direct p5 / p50 / min dB | cap2 fps | cap2 drawn p95 | cap2 p5 / p50 dB |
|---|---|---|---|---|---|
| Media Foundation | 0.64 | 48.1 / 49.4 / 34.0 | 36 | 83 ms | 41.8 / 48.2 |
| NVENC `rc=cbr`, the hwcodec setting | 3.8 | 50.9 / 56.0 / 27.8 | 19 | 577 ms | 32.6 / 54.4 |
| **NVENC `rc=vbr`, `qmin=20`** | 0.59 | 48.2 / 49.8 / 27.8 | 38–55 | 134 ms | 40.7 / 48.2 |
| NVENC `rc=vbr`, `qmin=16` | 0.83 | 50.9 / 52.8 / 27.8 | 38 | 133–326 ms | 40.6 / 51.2 |
| NVENC HEVC, `rc=vbr`, `qmin=20` | 0.67 | 50.3 / 51.9 / 27.2 | 45–56 | 69–102 ms | 40.1 / 50.4 |

- CBR spends the whole budget on a still screen (QP 2, six times Media Foundation's bits), and
  on a 2 Mbit/s link its frames queue: 19 fps, over half a second to the screen at p95. FFmpeg
  applies NVENC's `qmin` only in VBR, so VBR with a floor of 20 is the NVENC default; it matches
  Media Foundation's bits and picture.
- A floor of 16 gives 3 dB more for 40% more bits on a clean link. NVIDIA's HEVC is 2 dB better
  than its H.264 at the same floor (unlike AMD's), for 15% more bits.
- The 27.8 dB minimum is the first keyframe. NVENC holds a keyframe to its buffer; NVIDIA's
  Media Foundation encoder runs over. With `--key-budget` 4 / 8 / 16 the first keyframe was
  27.8 / 34.5 / 44.2 dB on the clean link. On `cap2` (3 runs each):

| | first picture on screen | drawn p95 | p5 / min dB |
|---|---|---|---|
| Media Foundation, budget 4 | 903–915 ms | 79–145 ms | 41.6 / 34.0 |
| NVENC, budget 4 | 321–338 ms | 119–261 ms | 37.4 / 27.8 |
| **NVENC, budget 8** | 546–554 ms | 74–269 ms | 42.6 / 34.5 |

- So NVENC gets twice `--key-budget`: Media Foundation's first keyframe quality, still on screen
  ~350 ms sooner, because NVENC opens in ~40 ms where Media Foundation's pick takes ~270 ms.
- The encoder's own periodic keyframe got no budget at all: with `--ffmpeg-opts g=600` (one every
  10 s) it came out at 25.2 dB. The host now asks for it on the frame the encoder would make it,
  with the budget: 34.5 dB on the clean link. On `cap2` it stays ~25 dB, since 8 frames at that
  link's ~1 Mbit/s is only ~17 KB for a 1080p keyframe; the still refinements sharpen it.
- With the new defaults (2 runs each): direct 0.56 Mbit/s, p5 / min 48.6 / 34.5 dB, first picture
  on screen in 68 ms (Media Foundation 302 ms); `cap2` p5 42.6–44.6 dB, first picture 555–585 ms
  (Media Foundation 908–941 ms).
- AMD, later the same day: `rc=hqcbr` makes AMD's runtime turn on its pre-analysis, which then
  stopped returning frames on the test laptop (plain CBR still worked, same driver). The host's
  self-test caught it and used Media Foundation. AMF stays opt-in.

## Open items

- **Thin links.** The frame rate now steps down (item 11), and build 30 waits for a frame in
  flight instead of resetting. A smaller picture is built but off (`--ladder full`). Recovering
  with intra refresh instead of a full keyframe needs the FFmpeg encoders.
- **Rate control on capped links.** It climbs only while the encoder fills its budget, so on a
  5 Mbit/s link it sits near 2–3 Mbit/s even while busy. That under-use also stops the
  picture-size ladder from being trusted.
- **Hybrid laptops.** Capture and encoding run on the integrated GPU. Encoding on the discrete
  GPU would need a cross-adapter copy each frame. On Intel UHD it might save ~10 ms of encode
  time while a browser scrolls. Try it only if such laptops turn out to matter as hosts.
- **Loss.** Forward error correction for frames on lossy paths. msquic has none, so it would
  sit above it.
- **BBR.** If msquic is ever built from source, a ProbeRTT that keeps half the window (as in
  BBRv2) would remove the stall.
- **First picture.** Remember the encoder that won, per machine, instead of test-encoding
  every candidate at each session start (0.5 s on loopback, 0.9 s on the two-PC run).
- **Path changes.** The queue test compares against the session's minimum RTT, which never
  resets. If the route gets longer mid-session (a VPN reconnects, Wi-Fi to LTE), every frame
  looks queued and the bitrate sinks to the floor. The minimum should be taken over a window
  (say 10 s), as BBR does.
- **Capped links.** Build 2 climbs again as soon as a run of cuts is over, and after a stall it
  goes back to the bitrate it had, even at the link's cap. Under jitter and loss that is
  right; on a 2–5 Mbit/s link it costs tail delay (p95 above). It could climb back only to
  just under the last rate that ran without a queue. Bench a change with 5 or more runs per
  side, old and new alternating: 3 runs mislead.

## Running it

### On one PC (loopback, no screen capture)

```powershell
$bin = "$env:LOCALAPPDATA\QuicRemoteBuild\qr\Release"
& $bin\qr_host.exe --source synthetic --port 50555 --once     # prints "fingerprint <hex>"
& $bin\qr_impair.exe --listen 127.0.0.1:50556 --to 127.0.0.1:50555 --delay 20 --loss 1   #
optional
& $bin\QuicRemoteViewer.exe --connect 127.0.0.1:50556 --pin <hex> --headless --seconds 15
--same-clock --stamp --csv frames.csv
```

`qr_host --log-adapt` prints every bitrate change and its reason. `--fixed-bitrate
--bitrate N` turns rate control off. `--vbv-frames N` changes the encoder's buffer.
`--source-fps N` redraws the synthetic scene N times a second, independently of `--fps`, the
send rate.

`qr_impair` takes `--delay MS` (each way), `--jitter MS`, `--loss PCT`, `--rate KBIT`,
`--rate-steps A,B,C --step-seconds S` and `--spike MS --spike-every S --spike-len MS`. The
last adds MS of delay, both ways, for the final `--spike-len` ms of every `--spike-every`
seconds. Packets keep their order, so the backlog arrives in one burst, as after a Wi-Fi
stall.

The host's GPU encoder is shared with anything else on that PC. A RustDesk session left
connected to it slowed our encode from 12 to 31 ms. Check that nothing else is using the
"video codec" engine (Task Manager's GPU graph, or `Get-Counter '\GPU Engine(*)\Utilization
Percentage'`) before trusting a run.

### Between two PCs (real desktop, glass to glass)

Neither tool installs anything. Both are console programs that run in the signed-in session.

On the **host PC**:

```powershell
qr_stampwin.exe                    # a barcode window, bottom left, always on top; drag it
anywhere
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
