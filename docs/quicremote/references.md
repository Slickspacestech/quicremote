# What RustDesk and TailRemote do, and what QuicRemote took

QuicRemote is a TailRemote fork with its own transport (QUIC through msquic) and its own native
viewer. RustDesk is the reference for a remote desktop that stays clean and dependable on poor
links. This page compares the three, as of December 2026, for one question: **why did build 29
show more blocks, smears and soft text than RustDesk on Wi-Fi and thin links, and what did
build 30 change?**

- RustDesk is AGPL-3.0, like this fork. It was read for ideas only; no code was copied.
- The RustDesk revision read was `dff642df1`.
- The TailRemote revision read was v2.2.0. Our fork point was v2.1.0.

Measurements are in [measurements.md](measurements.md).

## RustDesk: why the picture stays clean

1. **No encoded frame is ever lost.**
   - Its transports (TCP, KCP, SCTP) are all reliable and in order.
   - The server never drops an encoded frame. When the network falls behind, it skips
     *capture*: it waits until every connection has taken the previous frame
     (`video_service.rs`).
   - VP9 drops frames inside the encoder (`rc_dropframe_thresh`), so the encoder's
     references stay consistent.
2. **The client never decodes past a hole.**
   - Keyframes bypass its queue.
   - After a decode error or a queue overflow, it discards everything until a new keyframe
     (`client.rs`, `io_loop.rs`).
3. **Recovery means a new encoder.** RustDesk never forces an IDR. A refresh tears down the
   capturer and the encoder, so the next frame is certainly a keyframe (`service.rs`).
   Otherwise the GOP is endless.
4. **Frame rate gives way before quality.**
   - A delay probe once a second steers the frame rate (1–120) and a bitrate ratio
     (`video_qos.rs`).
   - The client caps the frame rate at 0.8–0.9× its own decode rate.
   - Quantizer ranges are bounded.
   - The codec order is H.265, then H.264, then AV1, then VP9. H.265 and VP9 degrade into
     *softness* rather than blocks. That softness reads as "lower resolution", but RustDesk
     never rescales (`rc_resize_allowed` is a TODO in `vpxcodec.rs`).
5. **A still screen keeps sharpening.** It re-encodes the last frame in bursts of 20–60 at up
   to 30 a second, starting 100 ms after the last change (`static_refresh.rs`), so text is
   sharp within a second.
6. **One device, one thread.** Capture, colour conversion and encode run on one D3D11 device
   and one thread, while the captured frame is still held.
7. **4:2:0 by default.** 4:4:4 is opt-in and software-only (VP9/AV1).

## TailRemote: where the speed comes from

- Capture follows the display's own refresh, with smoothed timestamps.
- An encoder probe at start-up picks the encoder.
- A GCC-style bandwidth estimator, with burst pacing on a clean LAN.
- Playout delay adapts to the RTT.
- The cursor is drawn locally.
- Settle frames at 35/50/70/95/120/150 ms after a change, each allowed up to 8× the per-frame
  bitrate.

**Much of TailRemote's clean picture comes from the browser.** Its viewer is libwebrtc, which:

- releases only complete frames;
- freezes on a missing reference;
- asks for a keyframe (PLI).

**A native viewer has to do all of that itself.**

**Fixed upstream after our fork point:**

- **Leased encoder input textures** (cd88168, 45a81b8): each sample carries its pool slot's
  token, and a slot is reused only after the asynchronous encoder has let go of it.
  - Before this, a slot still queued in the encoder could be overwritten.
  - The result was a garbled picture that later frames built on until the next keyframe.
- A re-probe from GDI back to GPU capture.
- A secure-desktop check once per frame.
- Whole-frame stale drops, with keyframe requests limited to one per 500 ms.

## QuicRemote before build 30

| # | What it did | Effect |
|---|---|---|
| 1 | The viewer gave up on any frame missing for 500 ms and asked for a keyframe. The host never abandons a sent frame (one QUIC stream per frame, never reset), so the frame would still have arrived. The keyframe then had one frame's budget | Blocks and keyframe storms on lossy or thin links |
| 2 | Encoder input textures were reused round-robin, unleased. Direct input (build 28) drew straight into them | Garbled pictures that persisted until a keyframe |
| 3 | Constrained Baseline H.264: CAVLC, no 8×8 transform | Softer text, more bits for the same quality |
| 4 | Hardware `QualityVsSpeed` 0 (build 28). Upstream uses 50 | Lower quality per bit |
| 5 | Only the frame rate gave way, and only below 5 Mbit/s. There was no quantizer cap | Blocks, not softness |
| 6 | A replacement sender restarted its sequence at 0, and the viewer guessed restarts. A retired sender kept sending until it was reaped | Rare lasting corruption on display switches |
| 7 | Frames flagged as concealed by the decoder were shown. "Keyframe" meant the encoder's clean point, not a checked IDR | Garbage until the next IDR |
| 8 | A failed send was a silent hole, and the decode loop spun while it waited | A freeze then a keyframe, and wasted CPU |
| 9 | Still refinement stopped after 6 + 8 resends, then one every 2 s | Text stayed soft after scrolling |

**Ruled out:**

- Viewer tearing: it uses a flip-model swap chain without the tearing flag.
- A colour mismatch: both ends use BT.709 limited range.
- Unsynchronised uploads on the cross-GPU and GDI paths.

## Build 30

Every change has a switch for A/B tests. The flags are documented at the top of
`qr_host_main.cpp` and `qr_viewer_main.cpp`.

| Change | From | Switch |
|---|---|---|
| Fidelity measurement: the host dumps the luma it encodes, the viewer compares what it decoded (PSNR); a loopback A/B bench | — | `--dump-y`, `--psnr`, `qr/tools/bench_loopback.py` |
| Leased encoder pool (upstream v2.2.0), extended to direct input | TailRemote | none (it is the fix) |
| H.264 High profile; `QualityVsSpeed` back to 50 | TailRemote's WebRTC path | `--h264-profile`, `--quality-vs-speed` |
| The viewer waits for a slow frame, jumps to a later keyframe across a hole, catches up when more than 1 s behind, asks for a keyframe at most every 3 s | RustDesk | (always; tested by `test_frame_queue`) |
| Pictures the decoder concealed are not shown; decoding resyncs at the next keyframe | RustDesk | `--no-corruption-check` |
| One sequence per viewer and display across replacement senders; retired senders are muted | — | none |
| A keyframe must hold an IDR, or the encoder is reopened | RustDesk | none |
| A failed send makes the next frame a keyframe | — | none |
| A requested keyframe may spend several frames' worth of bits | — | `--key-budget N` |
| Quantizer cap where the encoder takes it | RustDesk | `--max-qp N` (off by default) |
| Picture size steps down to 75% / 50% on a thin link | — | `--ladder full` (off by default) |
| Still refinement continues until the encoder has nothing left to sharpen | RustDesk, TailRemote | `--still-refines`, `--refine-done-bytes` |
| The viewer's scaler asks for quality | — | `--vp-quality` |

**Why the size ladder is off by default:**

- WebRTC keeps the resolution for screen content and gives up frame rate instead, and RustDesk
  never rescales.
- A smaller picture makes still text soft as well as moving content.
- Our rate controller climbs only while the encoder fills its budget, so on a 5 Mbit/s link it
  sat near 2 Mbit/s and the ladder stepped down where it didn't need to.

It stays available for side-by-side tests on real links.

## Next, from this comparison

- **HEVC when both ends can.** It is RustDesk's first choice, degrades into softness, and needs
  about 30% fewer bits. The viewer needs an FFmpeg D3D11VA decoder, because Media Foundation's
  HEVC decoder is a Store extension.
- **FFmpeg encoders** (NVENC under the service), then intra refresh instead of whole IDRs where
  the encoder has it.
- **Decode-rate feedback** from the viewer to cap the host's frame rate, for slow viewers.
- **A text mode**: 4:4:4 HEVC where the encoder and decoder support it.
- **Playout smoothing** that adapts to the RTT on jittery Wi-Fi. That fixes judder, not
  artifacts.
