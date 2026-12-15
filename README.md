# QuicRemote

QuicRemote is a remote desktop for managed IT support. It is a fork of [TailRemote](https://github.com/LewisOrton/tailremote) by Lewis Orton, reworked for MSPs (managed service providers) that support Windows PCs:

- **Transport:** QUIC instead of WebRTC. Sessions run end to end encrypted through a relay that only ever forwards ciphertext.
- **Viewer:** a native Windows viewer for technicians. Each remote monitor gets its own window, and it can paste the clipboard as keystrokes.
- **Sessions are authorized and audited by the MSP's management platform.** The PC accepts a session only with a short-lived, single-use, signed grant for that PC.

## Status

This is early work. Today the Windows host behaves like TailRemote 2.1.0 with two changes:

- It is renamed to QuicRemote. Its service, paths, window classes, firewall rules and binaries no longer collide with a TailRemote install.
- It never contacts an update server. The MSP's agent installs and updates it.

The QUIC transport, the viewer and the relay are being built now.

## Privacy

QuicRemote sends nothing to its authors and has no telemetry.

| What | When |
|---|---|
| Connections | Only between the devices taking part in a session. Today that is directly or over Tailscale, as in TailRemote; later, through the MSP's relay. |
| The only download | The [Virtual-Display-Driver](https://github.com/VirtualDrivers/Virtual-Display-Driver) package from that project's own GitHub release, checked against a pinned SHA-256. It happens only when a virtual display is requested. |
| Updates | None from QuicRemote itself. Your IT provider installs new versions. |

## Building (Windows)

You need:

- Visual Studio 2022 or 2026 (Build Tools is enough) with the C++ workload and the Windows SDK
- CMake 3.24 or later
- Python 3

```powershell
./windows/build.ps1 -UnitTests -HttpTests
ctest --test-dir "$env:LOCALAPPDATA\QuicRemoteBuild\build-x64" -C Release --output-on-failure
```

If the CMake on your PATH defaults to Ninja (MinGW/WinLibs builds do), set `$env:CMAKE_GENERATOR = 'Visual Studio 18 2026'` (or `17 2022`) first.

## License and source

QuicRemote is licensed under the [GNU AGPL-3.0](LICENSE), like TailRemote, and the source of every build is in this repository. [NOTICE.md](NOTICE.md) records what came from where. Upstream's own README is kept at [docs/upstream/README.md](docs/upstream/README.md).

TailRemote's author does not accept pull requests. Please don't send QuicRemote changes there, and don't report QuicRemote problems to TailRemote.
