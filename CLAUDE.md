# QuicRemote — notes for Claude sessions

QuicRemote is a public AGPL-3.0 fork of [TailRemote](https://github.com/LewisOrton/tailremote) (fork point `4535e56`, v2.1.0). It is being turned into an MSP remote-support tool:

- **Transport:** QUIC (msquic) between the host and a new Windows viewer, through a relay that only forwards ciphertext.
- **Authorization:** every session is authorized by the MSP's management platform with short-lived, single-use signed grants.

**The plan.** Phases, decisions and exit criteria live outside this repo. On Matt's machine the plan is `~/.claude/plans/remote-desktop-quic-fork.md`. Read it before starting a phase, and update its progress section when a phase moves.

## Hard rules

1. **License boundary.** This repo is public and AGPL. The MSP platform, the agent and the relay are closed and live in other repos.
   - They talk to QuicRemote only by starting a process, over a local named pipe, or over the network.
   - Never copy or link code across that line, in either direction.
   - Never put a secret, an internal hostname or a customer detail in this repo. Public CI never signs.
2. **Upstream is pull-only.** TailRemote closes every external pull request. Never open one, never file QuicRemote issues there, and never push to `upstream`.
3. **The brand changes only through `scripts/quicremote/rebrand.py`.** Don't hand-edit TailRemote → QuicRemote in upstream files. CI runs `rebrand.py --check`. New code of ours uses the QuicRemote names directly.
4. **Change upstream files as little as possible.** New work goes in new folders (see Layout). A small hook in an upstream file is fine; a rewrite of one is a merge problem forever.
5. **Commit identity:** `15685958+Slickspacestech@users.noreply.github.com` (set in this clone's `.git/config`). Never commit with a work email. The GitHub login is Slickspacestech (`gh` is signed in).

## Layout

| Path | What | Ours? |
|---|---|---|
| `windows/host/` | Host: capture/encode (`media/`), input (`rtc/Input.cpp`), service + session launch (`Service.cpp`), files (`transfer/`), HTTP (`TailHTTP.cpp`) | upstream, rebranded |
| `windows/panel/`, `windows/installer/` | Tray panel, installer | upstream, rebranded |
| `tailrtc/` | Upstream's C WebRTC stack. QUIC replaces it for the host↔viewer path; it stays for the browser viewer until phase 6 | upstream |
| `web/` | Browser viewer (WebRTC) | upstream, rebranded |
| `macos/`, `linux/` | Not built, not rebranded. macOS comes back in phase 7; Linux is not planned | upstream |
| `scripts/quicremote/` | `rebrand.py`, `sync-upstream.ps1` | ours |
| `qr/protocol/` | C protocol core shared by host and viewer, no allocation: varints, message framing and types (`qr_wire`), relay BIND/BOUND/REJECT and PROBE/SEEN/PUNCH (`qr_relay`), H.264 filler stripping (`qr_h264`) | ours |
| `qr/transport/` | msquic transport (`qr_quic`), the host certificate (`qr_cert`), relay BIND from a UDP socket (`qr_relay_bind`), the viewer's relay proxy with its TCP leg (`qr_relay_proxy`), a direct path's port, punch and own addresses (`qr_direct`) | ours |
| `qr/host/` | Frame sources (`qr_source`: a monitor through upstream's `tv::Desktop`, or a synthetic office scene with the timestamp barcode), capture → encode → QUIC with rate control (`qr_sender`), `qr_host` (console host for measurements) | ours |
| `qr/viewer/` | Media Foundation H.264 decoder (`qr_decoder`), D3D11 renderer (`qr_render`), the session (`qr_receiver`), finding a direct path beside the relay (`qr_direct_path`), `QuicRemoteViewer` | ours |
| `qr/bench/` | Timestamp barcode (`qr_stamp`): drawn into a picture, read back for glass-to-glass delay | ours |
| `qr/tools/` | `qr_spike` (phase 1), `qr_impair` (UDP proxy: delay, jitter, loss, bandwidth, delay spikes), `qr_stampwin` + `qr_glass` (glass-to-glass on two PCs, any viewer) | ours |
| `qr/tests/` | Protocol, H.264 and barcode tests, a fuzz smoke test, loopback transport tests; `e2e/` runs a synthetic host and a headless viewer through `fake_relay.py` (`rejoin_e2e.py`, `direct_e2e.py`, `tcp_e2e.py`) | ours |
| `docs/quicremote/` | Measurements and how to run them | ours |

## Build and test (Windows)

```powershell
$env:CMAKE_GENERATOR = 'Visual Studio 18 2026'   # the CMake on this machine's PATH (WinLibs) defaults to Ninja
./windows/build.ps1 -UnitTests -HttpTests -Cache "$env:LOCALAPPDATA\QuicRemoteBuild"
ctest --test-dir "$env:LOCALAPPDATA\QuicRemoteBuild\build-x64" -C Release --output-on-failure
python tests/windows/test_http_contract.py --host "$env:LOCALAPPDATA\QuicRemoteBuild\build-x64\Release\quicremote-http-test.exe"
python scripts/quicremote/rebrand.py --check .
```

Build notes:

- **Flags.** Release builds use `/GR- /EHs-c-`, so there are no exceptions and no RTTI. That holds for our code too, in any target that links `host` or `media`.
- **CRT.** The static CRT is used (`MultiThreaded`), and `ucrt.lib` is swapped in.
- **Line endings.** The repo relies on `core.autocrlf=true` from the global git config. Don't set it to false in this clone, or every file shows as modified.

### The QuicRemote core (`qr/`)

```powershell
cmake -S qr -B "$env:LOCALAPPDATA\QuicRemoteBuild\qr" -A x64     # fetches msquic into qr/.deps (pinned by SHA-256)
cmake --build "$env:LOCALAPPDATA\QuicRemoteBuild\qr" --config Release
ctest --test-dir "$env:LOCALAPPDATA\QuicRemoteBuild\qr" -C Release --output-on-failure
# test_transport <session|wrong_pin|hold|stop_hold|relay_bind> runs one case
```

ASan: `-G "Visual Studio 17 2022" -DQR_ASAN=ON`, Debug, with that MSVC's `bin\Hostx64\x64` on `PATH` for the ASan runtime DLL. Here only the VS 2022 Build Tools carry the ASan libraries. CI runs both (`.github/workflows/qr.yml`).

ARM64: `-A ARM64`. The msquic package carries an arm64 build, and the compiler's target (`CMAKE_CXX_COMPILER_ARCHITECTURE_ID`) picks which one is imported; both are extracted. The x64 viewer runs emulated on Windows on ARM, where its D3D11/Media Foundation path is far too slow (over a second behind on a Snapdragon X Elite), so ARM technicians need the native viewer. This machine's MSVC has no ARM64 compiler: CI's ARM64 job builds and tests on a `windows-11-arm` runner and keeps the viewer as the `quicremote-viewer-arm64` artifact.

Transport facts that each cost a debugging session:

- **msquic is the OpenSSL build**, not Schannel. Schannel QUIC needs Windows 11 or Server 2022, and hosts include Windows 10 and Server 2016/2019 terminal servers. Schannel also refuses a PKCS#12 credential. The OpenSSL build is one `msquic.dll` with OpenSSL linked in (Apache-2.0; ship `THIRD-PARTY-NOTICES`).
- **The host certificate's PKCS#12 is built by hand** (`buildPkcs12` in `qr_cert.cpp`): key bag + certificate bag, no encryption, no MAC. `PFXExportCertStoreEx` silently leaves out an unnamed (never persisted) CNG key, even with `REPORT_NO_PRIVATE_KEY`, and a named key would be written to disk. OpenSSL accepts a MAC-less PKCS#12 when given no password and pairs key and certificate by `X509_check_private_key`.
- **Never `ConnectionClose` a connection that is still shutting down.** It aborts silently and the CONNECTION_CLOSE frame may never leave, so the peer waits for its idle timeout. `~Session` waits for SHUTDOWN_COMPLETE first, falling back to a silent shutdown after 2 s.
- **A stream started just before its connection ends can miss its own SHUTDOWN_COMPLETE.** Its open handle keeps the connection, and with it `RegistrationClose`, alive forever. `~Session` closes whatever streams are left (`closedByOwner`).
- **Server sessions are freed by a reaper thread** once closed. A thread that uses a Session outside the callbacks must `Retain()` it inside a callback and `Release()` when done. Don't join such a thread from a callback: `StreamStart` from another thread waits on the connection's worker.
- **Relay handoff.** The host sends BIND from its own UDP socket, closes it, and msquic's listener takes the same port. The viewer (build 29) keeps its registered socket in the relay proxy (`qr_relay_proxy`) and msquic connects to the proxy's loopback port. The relay routes raw QUIC by source address and never sees inside it. It forgets a session after `-rd-idle` (60 s) with no traffic, so a host gives up a relayed listen well before that if no viewer arrives.

Media facts from phase 2 (numbers in `docs/quicremote/measurements.md`):

- **Strip H.264 filler.** Media Foundation's CBR encoders (AMD's at least) pad every frame with filler NAL units (type 12) up to the bitrate. Microsoft's decoder MFT then holds a frame that ends in filler until the next one arrives: a whole frame of added delay, and most of the bytes on a still screen. Both ends strip it (`qr_h264_strip_filler`). Polling the decoder, `CODECAPI_AVLowLatencyMode` through `ICodecAPI` and `AVDecNumWorkerThreads` (E_INVALIDARG) did nothing; `MFT_MESSAGE_COMMAND_DRAIN` releases the frame but the decoder then wants a keyframe.
- **One frame of rate-control buffer.** Upstream sets the encoder's VBV to half a second, so motion makes frames several times the average, and each one takes several frame intervals to cross the link. `tv::setVbvFrames(1)` (an opt-in hook in upstream's `Encoder.cpp`, default unchanged) took the 95th percentile at 40 ms RTT from 70 to 42 ms. Below ~3 Mbit/s at 1080p60 the encoder overshoots anyway (it runs out of quality to give).
- **Long GOP.** The viewer asks for a keyframe when it loses its place, so periodic ones are only bursts: `tv::setH264GopFrames(fps * 120)`.
- **Rate control watches a standing queue, not loss, and forgives stalls.** Congestion is one of four things in a 250 ms window:
  - the quickest frame (`SendFrame` to fully acknowledged) waits well past the path's minimum RTT;
  - loss is over 10%;
  - the send pipe was full with acks still flowing, away from a stall;
  - a stall lasted 4 windows.

  A *stall* is a full pipe with almost nothing getting through, little loss (2% or less) and no big frame in flight. That is Wi-Fi, a busy uplink or a VPN hiccup, not a link that is too small. A run of cuts next to a stall, under 3 s and never losing over 2%, goes back to where it started after 2 clean windows. If congestion returns within 1 s of that, the restore is undone and blocked for 20 s. The window that closes a run of cuts can still climb (skipping it halved the bitrate under jitter). Without this, the controller cut at every stall and took seconds to climb back. Bench it with `qr_impair --spike`. The smoothed RTT rises with every big frame and read a 5 Mbit/s link as full at 2. The viewer acknowledges within 1 ms (`maxAckDelayMs`), or one-packet frames look queued.
- **1 ms timers, and no power throttling, in both programs (`KeepFineTimers`).** AMD's MF encoder waits on its own threads. At the default 15.6 ms tick, an encode took 31 ms instead of 12. Windows 11 also ignores `timeBeginPeriod` for a hidden, minimized or occluded process unless it opts out via `ProcessPowerThrottling` (`IGNORE_TIMER_RESOLUTION`). That matters for any host that isn't a visible console, which includes the service.
- **Windows Graphics Capture delivers a frame at most every ~16.7 ms by default.** On a 100 Hz screen, that lands on every second refresh, or ~50 fps. `tv::setCaptureMinUpdateInterval` is a small hook in upstream's `GraphicsCapture.h` that calls `IGraphicsCaptureSession5::put_MinUpdateInterval` (build 26100+, silently skipped before). The host sets it to half a frame, because the frame pool holds 2 and each read drains to the newest. The sender then captures on a fixed grid (deadline += frame interval, on a high-resolution waitable timer), so a faster source doesn't drift the rate.
- **The GPU's video encoder is shared.** A RustDesk session left open on the same host slowed our encodes from 12 to 31 ms. Before benching, check that `Get-Counter '\GPU Engine(*)\Utilization Percentage'` shows no other process on the "video codec" engine.
- **CUBIC, not BBR, by default.** msquic's BBR is v1: ProbeRTT every 10 s on a stable path (its minimum RTT refreshes only on a strictly lower sample) caps the window at 4 packets for 200 ms+, a visible stall. BBR only wins under heavy random loss. `--bbr` on both tools.
- **Measure per picture.** The decoder can hand a picture back a call late, so the viewer keys each picture's header by its sample time (= seq). `--csv` writes a line per picture.

Several displays at once (build 9):

- **A viewer may stream several displays** when WELCOME's `features` has `QR_FEATURE_DISPLAYS`: SUBSCRIBE's appended `mode` is ONLY (the old meaning), ADD or REMOVE, and the host keeps one `VideoSender` per display (own capture, encoder, rate control). **Never re-subscribe a display that is streaming**: the host makes a new sender and its sequence numbers start over (`Receiver::showLocked` sends only ADD/REMOVE when the sets overlap). Frame acks and `Session::Pending` are per display: sequence numbers collide across displays.
- **Viewer:** one decode thread + decoder per display (`Receiver::Stream`; the decoder lives on that thread). Windowed, pictures go to `View` (a `PictureSink`); each `ViewWindow` has a render thread that waits for the swap chain, takes the newest picture of each of its displays, draws and presents, then calls `RecordShown`, so "on screen" is measured at present and pictures replaced before a draw are counted. Several pictures share one back buffer by clearing it, then a `VideoProcessorBlt` per picture with the output target rectangle set to that picture's own rectangle.
- **Never put a window into a lookup table before it exists**: `CreateWindowExW` sends WM_SIZE and friends to the window procedure at once, and a null entry there crashed "a window per display" on its first run.

Capture as SYSTEM (build 11): **upstream falls back to GDI for good** once DuplicateOutput is refused, and as SYSTEM it is refused (E_ACCESSDENIED) on a locked session; a second monitor may accept duplication and never deliver a frame, which upstream also turns into GDI mid-capture. `DesktopSource` (qr_source.cpp) tries DuplicateOutput + AcquireNextFrame on a probe device every 2 s while a display is in software and reopens when a picture comes out; each reopen it causes doubles the wait (per display, to 64 s) until hardware has run 30 s. Don't trust a source's name taken at open: upstream switches mid-source (the sender re-reads `Name()` per frame).

GDI pictures on the GPU encoder (build 13): upstream **drops its D3D device** when it falls back to GDI and hands out CPU NV12 bytes, which went to the software encoder (about 115% of a core for the 1440p lock screen). `DesktopSource::upload` copies them through a staging texture into its own NV12 texture (own device on the display's adapter), so `selectEncoder` gets the hardware MFT (15–25% of a core); any failure turns the upload off for that source and the bytes go to the CPU encoder as before. The sender reopens its encoder when the pictures' input changes (`InputOf`: another device, or CPU bytes) instead of feeding one device's texture to another's encoder.

Sound (build 12, `qr_audio_sender.cpp`, `qr_audio_player.cpp`, `common/qr_audio_jitter.h`):

- **Off until the viewer asks** (AUDIO on), per session; the host captures nothing before that. Needs `QR_PERM_AUDIO` (the secret, or a platform token that allows it) and `QR_FEATURE_AUDIO`.
- **Capture is upstream's `rtc/Loopback.cpp`** (WASAPI loopback of the default speaker + upstream's own CELT-only Opus encoder `shared/TailOpus.c`, 128 kbit/s CBR, 20 ms). It works as SYSTEM, and catches session 0's playback too (the speaker mix is shared). **Loopback delivers nothing while nothing plays**, and upstream then re-syncs its timestamp forward, so the viewer's jitter buffer treats a run-dry followed by a jump as a pause, not network jitter (else every quiet moment would raise the buffer).
- **One Opus packet per QUIC datagram** (`qr_audio_packet`, never retransmitted). `Session::PendingDatagrams` counts only datagrams **waiting to leave**: counting in-flight ones too dropped all audio on any path over ~200 ms RTT. A side's permission to send datagrams can arrive just after CONNECTED.
- **The viewer decodes with libopus** (BSD-3, fetched into `qr/.deps` by SHA-256; xiph's server fails CMake's TLS check on this machine, so it falls back to GitHub and to no TLS verification, the pin vouching for the bytes). `qr_playtest --level 0` plays digital silence, which is enough for loopback to deliver packets, for testing capture with nobody at the PC.

First picture (build 15): `WarmEncoders` (qr_source.cpp) runs upstream's `selectEncoder` per adapter and size when the host starts and when displays change, so the first viewer gets the cached choice instead of 16-frame measurements of every candidate. **The host holds the MTA (`CoIncrementMTAUsage`) and `MFStartup` for its lifetime**: when the last MTA thread calls `CoUninitialize`, COM tears the MTA down and unloads every DLL it loaded (the vendor's encoder DLLs, ~0.7 s to load again on Intel).

Privacy mode (build 14, `qr/host/qr_privacy.cpp`): PRIVACY / PRIVACY_STATE, `QR_PERM_PRIVACY` (granted with CONTROL), `QR_FEATURE_PRIVACY`; off at the start of every session, each session holds it and the last hold ends it (the session ending releases it in `reap`).

- **The notice is a top-most window that capture leaves out** (`WDA_EXCLUDEFROMCAPTURE`). Before Windows 10 2004 (build 19041) that flag silently acts as `WDA_MONITOR` and the technician would see black too: the build is checked with `RtlGetVersion` and older Windows refused.
- **Layered + `WS_EX_TRANSPARENT` + `HTTRANSPARENT`**, so the technician's injected clicks reach the windows under it, and **alpha 254, not 255**: Chromium apps count a fully opaque window over them as occlusion and stop drawing.
- **Local input: low-level hooks on the privacy thread drop everything except our own injected input**, recognised by `kInjectedTag` in `dwExtraInfo` (set in `InputInjector::sendInputs`; every injection must go through it). The thread does nothing but its message loop: a hook that misses `LowLevelHooksTimeout` is dropped by Windows. Ctrl+Alt+Del can't be blocked; the secure desktop and shell bands above top-most (Start, notifications) still show on the PC.
- **Test it with nobody watching:** the headless viewer's `--luma` (brightness of the decoded picture about once a second) with `--privacy-at S --privacy-off-at S`, and something redrawing on the host's screen (`qr_stampwin`); an idle screen sends almost no new pictures and proves nothing.

Platform tokens (build 16, `qr/protocol/qr_token.c`, `qr/host/qr_grant.cpp`, [docs/quicremote/tokens.md](docs/quicremote/tokens.md)): `qr_host --device-id N --grant-key HEX` takes only a token the platform signed (ECDSA P-256, verified with CNG) for that device, and the token's `permissions` mask what the host grants. The secret is not used then.

- **Refuse with an ERROR, close 2 s later** (`Host::refuse`, closed in `reap`): a QUIC close aborts every stream, so closing at once would drop the ERROR that says why. The viewer ends on the ERROR (`Receiver::Refused`), shows the reason and never reconnects.
- **Nothing before an accepted HELLO** (`Host::accepted`, checked at the top of `OnControl`; pings excepted). SUBSCRIBE never checked permissions, which was fine while view-only was free; with a key, seeing the screen needs a token too.
- **Ask first** (token `approval` 1, `qr/host/qr_ask.cpp`): a prompt on the PC, asked only when a user is signed in and unlocked, closed (refused) if the PC locks while it's up. It never takes the focus and has no default button, so a key can't answer it. Its thread calls `grant`/`refuse`; **`reap` drops the prompt before releasing the session** (its thread holds the raw `Session*`).
- **Sessions through the relay** (build 17, [docs/quicremote/tokens.md](docs/quicremote/tokens.md)): the service's `\\.\pipe\QuicRemoteHost` (`qr_service.cpp` `ControlServer`, SYSTEM + Administrators, first-instance) takes `session_start` with a **host token** (checked with `UseOnce`) and forwards `op=listen` to the host child over a SYSTEM-only pipe whose client end the child inherits (`--control-handle`). The child binds to the relay per session (`Host::listeners`, `Session::owner` says which listener a connection came through) and accepts only that session's viewer. **`Server::Stop` waits for its sessions, so `reap` stops a listener only after its entries are gone, and outside `mu`.** `qr_ctl` is the test client.
- **Links** (build 19): `quicremote://connect?relay=&relay_token=&pin=&grant=&session=&name=` from the platform opens the viewer (`qr/viewer/qr_link.cpp`, registered per user by `--register-links KEY`). **A link is untrusted input from any web page**: it is taken only when its grant verifies against a `--trust-key` key, is a current viewer token and matches the relay token's session; `--link` must stay the last argument. `test_link` covers it.
- **Sessions that end on their own** (build 21): `op=sessions` (service and host child) lists the open platform sessions, those whose viewer is in (`connected`, build 22: a granted, unrefused entry through the listener) and the last hour's ended ones with a reason (`EndedSessions`, `kEndReasons` in `qr_ctl.h`). A `Listener`'s `endReason` is set by whatever ends it (first wins: `refuse`, `op=end`, the notice's End) and `reap` falls back to `no_viewer` / `viewer_gone` as it moves the listener from `listeners` to `ended` under `mu`, so a session is never in neither list. go-agent `internal/quicremote` `Watch` polls it.
- **The PC's "connected" notice** (build 20, `qr/host/qr_notice.cpp`): who is connected and **End session**, from the host's main loop (`Host::updateNotice`, after `reap`). End is a flag the main thread acts on under `mu`, sending `QR_ERR_ENDED` like `op=end`. Never shown with the synthetic source (so local tests make no window); `--no-notice` turns it off.
- **Platform settings and the brand** (build 23, `qr/host/qr_platform.h`, `qr/host/qr_brand.h`, [docs/quicremote/tokens.md](docs/quicremote/tokens.md)): the agent's `op=configure` sets the keys, device id and the PC's MSP brand (name, colour, logo). The service checks everything before changing anything, keeps it in `ProgramData\QuicRemote\platform.txt` (wins over its arguments), copies the logo into that folder under a content-hash name (the SYSTEM host never decodes a user-writable file), and forwards the merged settings to the child (`--platform-file` at launch: argv is ANSI, a brand name may not be). The token's optional `org` (the technician's own MSP) makes "*tech* from *org*" on the notice and the Ask-first prompt; the brand is the PC's MSP, never the token's. `GrantVerifier` is now locked (`SetKeysHex` replaces keys all-or-nothing while sessions verify) and `Host::deviceId` is atomic. The notice, prompt and privacy screen read `CurrentBrand()` when they draw and redraw on `BrandVersion()`. `AlphaBlend` needs msimg32.
- **Coming back** (build 25, [docs/quicremote/tokens.md](docs/quicremote/tokens.md)): a listener remembers the SHA-256 of the token it admitted (`Listener::admitted`) and, for 90 s after its viewer *lost* the connection (`OnClosed` with a non-zero `QUIC_STATUS` = transport close), keeps waiting and lets that token back in expired (`GrantVerifier::Verify(..., checkTime = false)`); refusing anyone else no longer ends it. The service carries sessions across a host-child restart (`qr/host/qr_carry.h` `SessionCarry`, under `gCarryOpMu` with every `AskChild` that touches sessions): `op=sessions` `rejoin=HEX:port:sha` before `StopChild`, then `op=listen rejoin=1 port= grant=` to the new child from `RejoinThread`, and `active` lists carried sessions meanwhile so the agent keeps them. The relay refuses the rebind (token expired) but keeps the old registration, so **both sides must bind from their old local port**. The viewer reconnects through the relay for 2 min with a countdown box (`ReconnectBox`). The service also keeps the inbound firewall rule "QuicRemote host (relay)" (`qr/host/qr_firewall.cpp`, INetFwPolicy2): the msquic socket isn't the one that bound to the relay, so stateful UDP doesn't cover it. Loopback test: `qr/tests/e2e/rejoin_e2e.py`.
- **Direct connections** (build 26, [docs/quicremote/tokens.md](docs/quicremote/tokens.md)): QUIC has no NAT traversal, and msquic can't send from a listener's port or share one port between two client connections (a spike, msquic 2.6), so a direct path takes **fresh ports on both ends**: each end PROBEs the relay from a new UDP socket to learn where it's seen (SEEN), the host PUNCHes the viewer's address from its socket, closes it and starts a second `Server` on that port (`Listener::direct`), and the viewer connects from its own probed port (`DirectPath`, `qr_direct_path.cpp`). Addresses travel in `PATHS` on the relayed connection; LAN addresses only between ends seen at one public address. Gated by `QR_PERM_DIRECT` (0x80) in both the token and the listener's `permissions`. **Both connections stay up**: the viewer `Park()`s the one it leaves (streams, sound and clipboard stopped, sink not forgotten) and `Resume()`s the other; the host's SUBSCRIBE handling marks the other entry (`Entry::siblings`) `standby` and retires its senders; `reap` doesn't start the 90 s rejoin wait while a sibling is alive. The viewer moves back when the direct connection closes or goes 3 s without a PONG while the relayed one answers, then retries at 15/30/60/120/300 s. **Never stop a direct `Server` under `mu` or from a prep thread** (Stop waits for session holds that `reap` releases): they go to `retiredDirect` and `reap` stops them once no entry uses them. The host keeps the firewall rule "QuicRemote host (direct)" to exactly the viewers and ports of the live direct listeners (`updateDirectRule`, under `fwMu`, never `mu`); `--no-firewall` for tests. Loopback test: `qr/tests/e2e/direct_e2e.py` (`fake_relay.py` `nat`, `seen_viewer=`, `blackhole_direct`, `noprobe`).
- **Transport stats in the host log** (build 27): every 2 s while a viewer streams, `printNet` adds a `net direct|relayed [(standby)]` line per viewer connection after the picture lines: msquic's RTT, cwnd and MTU, packets sent/lost/coming back (and ACK frames among them), and the average time the acknowledged frames waited on congestion, pacing, connection flow, stream ids and stream flow. The waits come from `QUIC_PARAM_STREAM_STATISTICS`, read inline at each frame stream's `SEND_SHUTDOWN_COMPLETE` and summed in `Session` atomics (`LinkStats`). `Session::Stats` is a `GetParam` that waits for msquic's thread: call it outside `mu`. Seconds of "ack" with few losses and no waits means the acknowledgements themselves come back late (the RTT shows it): the path or the viewer's end, not the host's sending.
- **hwcodec's techniques on the Media Foundation path** (build 28; RustDesk's hwcodec read as AGPL, ideas only, no code). Host flags turn each off for A/B tests (header of `qr_host_main.cpp`), set process-wide through `tv::setEncoderTuning` before `WarmEncoders`:
  - `CODECAPI_AVScenarioInfo = DisplayRemoting` and hardware `QualityVsSpeed` 0 (`--no-scenario`, `--quality-vs-speed N`).
  - **Direct input**: the encoder's 4 NV12 pool textures are render targets (`Encoder::inputTarget()`), the sender calls `FrameSource::SetTarget` before each `Next`, and `Desktop::setConvertTarget` draws the colour pass straight into it (RTVs cached per target, at most 8; the video-processor fallback copies). `Desktop::texture()` returns `converted_`, wherever the last picture went. `Encoder::encode` uses a texture already in its pool without copying, and a still resend reuses the last slot (`lastSubmitted_`). The synthetic source copies into the target, only so the headless tests cover that path (stamps catch a wrong slot). `--no-direct-input`.
  - **Bounded async waits**: `EventWaiter` (BeginGetEvent + a manual-reset event); an encoder silent for `--encoder-wait-ms` (1000) fails and the sender reopens it; the destructor drains a pending request after Shutdown.
  - **Still resends**: 6 settle, then `--still-refines` (8) at 250 ms, then every 2 s (upstream: 250 ms for ever). Repeats stay out of `producedBps`.
  - **Low-rate boost is off** (`--hw-boost`): hwcodec asks for up to 2x below 2 Mbit/s because their encoders undershoot; ours overshoot (see `adapt`), and the measured version (`VideoSender::boost_`, ≤ 4 Mbit/s, fill 35–75% raises, > 95% lowers, any cut resets) chased easy pictures on AMD. Needs QP to tell easy pictures from an encoder holding back.
  - **Out-of-process encoder probe** (`qr_encoder_probe.h`): `WarmEncoders` runs `qr_host --probe-encoders` per adapter/size in a kill-on-close job (30 s, no crash dialog, only its pipe and NUL inherited — the host holds the service's inheritable pipes). The candidate whose `open` stage never finished is marked bad (`tv::markEncoderBad`) and the child reruns without it; the pick seeds `tv::seedEncoderChoice`. Cached in `encoders.txt` beside `--log` (else LocalAppData) keyed by `GpuSignature` (vendor-device-subsys-rev-UMD driver version) + size + fps. Only crashes and hangs count as bad, never an ordinary open failure (often a busy GPU). `--no-encoder-probe`. `test_encoder_probe` is its own child and crashes/hangs it through a test-only callback.
  - **Viewer copy-out** (`H264Decoder` `copyMode`): each DXVA picture is copied into a ring of 4 of our own textures and the decoder's sample released at once, so a held picture never leaves the decoder short of surfaces (which would stop the stream being read and show on the host as long acks). Auto on Qualcomm (0x5143), `--decoder-copy` / `--no-decoder-copy`; the ring has no bind flags, like the software path's pool, which the renderer's video-processor input views take everywhere.
- **UDP-hostile networks: the relay's TCP leg** (build 29). A Qualcomm FastConnect 7800 Wi-Fi driver (1.0.4458.2600, Snapdragon X laptops) applies receive segment coalescing to UDP: back-to-back datagrams of one flow reach the socket as one, and QUIC can't split them (short headers carry no length), so msquic counts them undecryptable and drops them: a black or crawling picture in a viewer on that PC, relayed or direct. `Disable-NetAdapterRsc -Name "Wi-Fi"` cures that PC; `netsh int udp set global uro=disabled` does not. The viewer now copes by itself:
  - **Relay proxy** (`qr/transport/qr_relay_proxy.cpp`): through a relay, msquic connects to `127.0.0.1:LoopbackPort()`; the proxy owns the socket registered with BIND (kept across reconnects: `Rebind()` replaces the old re-BIND from `relayPort`) and binds a **standby TCP leg** to the relay's port number at the start, while the token is fresh (frames: u16 big-endian length + datagram, first a BIND; `qr_relay.h`). A datagram from the relay over `QR_RELAY_MAX_DATAGRAM` (1500) means merging: the proxy drops it and moves to TCP; the relay answers a role over the leg it last sent data on, so the host never notices. UDP to the relay answering nothing at all → the TCP leg is bound at once and carries the session. `--relay-tcp` forces TCP. A relay without TCP legs leaves it on UDP, and the title says so.
  - **Direct paths**: merging shows as msquic `RecvDecryptionFailures` (`LinkStats::recvDecryptFailures`); 3 on the active direct connection → back to the relay, `UseTcp`, and no more direct paths this run (`udpMangled`). Proven on loopback by `tcp_e2e.py` E (`fake_relay.py` `merge_direct`).
  - **Viewer log**: started without a console (QuicRemoteViewerW, from a link), stdout/stderr go to `%TEMP%\QuicRemote\viewer.txt` (previous run `viewer.prev.txt`, a second viewer `viewer-<pid>.txt`) with a status line every 10 s, readable with the platform's endpoint file reads.
  - **Copy-out safety**: the copy-out ring is made with the decoder surface's own bind flags (then shader resource, then none); a picture that fails to draw is recorded (`Receiver::DrawFailed`, "draw errors" in the report) and turns copy-out off (`H264Decoder::StopCopyOut`) instead of a silent black window.
  - Loopback test: `qr/tests/e2e/tcp_e2e.py` (`fake_relay.py` TCP legs, `merge_viewer`, `merge_direct`, `udp_viewer_down`, `notcp`); unit test `test_relay_proxy`.
- **Signatures are `r || s`**, what `BCryptVerifySignature` takes; Erlang's `:crypto.sign` gives DER, converted with `:public_key.der_decode(:"ECDSA-Sig-Value", ...)`. `qr/tests/mint_token.exs` mints tokens with a **public test key**: for tests only.

Service facts from build 8 (`qr/host/qr_service.cpp`):

- **The sign-in screen, the lock screen and UAC need a SYSTEM process in the console session**, on the input desktop. The service (LocalSystem, session 0) duplicates its token, sets `TokenSessionId` and `CreateProcessAsUser`s `qr_host` on `winsta0\default`. Capture and input threads move with `syncThreadInputDesktopDetailed`; `SetThreadDesktop` fails with ERROR_BUSY on a thread that owns a window or hook, so neither the sender nor the injector thread may create one. On the test laptop the lock screen itself is the Default desktop (LockApp); Winlogon is the credential prompt and UAC.
- **Only the service process sends Ctrl+Alt+Del** (`SendSAS`, with `SoftwareSASGeneration` bit 1): the host signals a SYSTEM-only named event and the service calls it.
- **The certificate goes to the child through an inherited pipe** (`PROC_THREAD_ATTRIBUTE_HANDLE_LIST`, one handle), never a file or the command line, so the pin survives a sign-out but not a reboot.
- **Files as the service are read and written impersonating the session's user** (`WTSQueryUserToken`, `ImpersonateLoggedOnUser` on the file worker threads). A token that can't be impersonated refuses files rather than falling back to SYSTEM.
- **`_wfopen_s`/`_wfreopen_s` deny other writers *and* readers of a file opened for writing.** The service log uses `_wfsopen(..., _SH_DENYWR)` so scripts can read it; the host's `--log` uses `_wfreopen` twice (stdout and stderr), because a process without a console has no stderr descriptor to `_dup2` onto.

## Signing

Signing uses Azure Artifact Signing, the same account the go-agent uses:

```powershell
az login
./windows/release.ps1 -ArtifactSign
```

`-ArtifactSign` reads the dlib and `metadata.json` from `..\go-agent\signing`; set `QUICREMOTE_SIGNING_DIR` to point elsewhere. Unsigned builds come from CI.

## Syncing upstream

```powershell
./scripts/quicremote/sync-upstream.ps1           # or -Ref <sha> to take less
```

It rebuilds the `upstream-rebranded` branch as `rebrand(upstream)` and merges that into `main`.

Resolving conflicts:

- `README.md` and `SKILL.md` stay ours automatically (`.gitattributes` `merge=ours`).
- Files `main` deleted on purpose are upstream's workflows, issue templates and `FUNDING.yml`. Keep them deleted.
- Every other conflict is real: re-apply our change on top of upstream's.

Then build, run the tests and commit.

## What changed from upstream so far

- **Renamed:** service `QuicRemote`, `%ProgramData%\QuicRemote`, `QuicRemote.exe` / `quicremote.com` / `QuicRemote.Setup.exe`, mutexes, window classes and firewall rules. It no longer collides with a TailRemote install.
- **No self-update:** `updater::kManifestUrl` is empty, so background checks are skipped and manual checks say updates come from the IT provider.
- **Virtual display driver:** downloaded only from the Virtual-Display-Driver GitHub release, with its SHA-256 pinned. Phase 5 moves it to the MSP's storage.
- **CI:** `windows.yml` (build, tests, rebrand check, unsigned package) and `ci-checks.yml` (web, TailRTC).
