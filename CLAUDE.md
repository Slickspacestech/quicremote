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
| `qr/protocol/` | C protocol core shared by host and viewer, no allocation: varints, message framing and types (`qr_wire`), relay BIND/BOUND/REJECT (`qr_relay`) | ours |
| `qr/transport/` | msquic transport (`qr_quic`), the host certificate (`qr_cert`), relay BIND from a UDP socket (`qr_relay_bind`) | ours |
| `qr/tools/qr_spike.cpp` | Spike: a host that sends synthetic frames, a viewer that measures them, direct or through the relay | ours |
| `qr/tests/` | Protocol tests, a fuzz smoke test, loopback transport tests | ours |
| `viewer/` (planned) | `QuicRemoteViewer.exe`, the native C++ Windows viewer | ours |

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

Transport facts that each cost a debugging session:

- **msquic is the OpenSSL build**, not Schannel. Schannel QUIC needs Windows 11 or Server 2022, and hosts include Windows 10 and Server 2016/2019 terminal servers. Schannel also refuses a PKCS#12 credential. The OpenSSL build is one `msquic.dll` with OpenSSL linked in (Apache-2.0; ship `THIRD-PARTY-NOTICES`).
- **The host certificate's PKCS#12 is built by hand** (`buildPkcs12` in `qr_cert.cpp`): key bag + certificate bag, no encryption, no MAC. `PFXExportCertStoreEx` silently leaves out an unnamed (never persisted) CNG key, even with `REPORT_NO_PRIVATE_KEY`, and a named key would be written to disk. OpenSSL accepts a MAC-less PKCS#12 when given no password and pairs key and certificate by `X509_check_private_key`.
- **Never `ConnectionClose` a connection that is still shutting down.** It aborts silently and the CONNECTION_CLOSE frame may never leave, so the peer waits for its idle timeout. `~Session` waits for SHUTDOWN_COMPLETE first, falling back to a silent shutdown after 2 s.
- **A stream started just before its connection ends can miss its own SHUTDOWN_COMPLETE.** Its open handle keeps the connection, and with it `RegistrationClose`, alive forever. `~Session` closes whatever streams are left (`closedByOwner`).
- **Server sessions are freed by a reaper thread** once closed. A thread that uses a Session outside the callbacks must `Retain()` it inside a callback and `Release()` when done. Don't join such a thread from a callback: `StreamStart` from another thread waits on the connection's worker.
- **Relay handoff.** Each end sends BIND from its own UDP socket, closes it, and msquic takes the same port: the host's listener, or the viewer's `QUIC_PARAM_CONN_LOCAL_ADDRESS`. The relay routes raw QUIC by source address and never sees inside it. It forgets a session after `-rd-idle` (60 s) with no traffic, so a host gives up a relayed listen well before that if no viewer arrives.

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
