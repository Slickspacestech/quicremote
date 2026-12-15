# QuicRemote troubleshooting (for people and AI agents)

QuicRemote is installed and managed by an IT provider (MSP), so most problems go to that provider.

## Where things are on Windows

| What | Where |
|---|---|
| Program | `C:\Program Files\QuicRemote\QuicRemote.exe` (host, service and tray panel) |
| Command line | `quicremote.com` next to it: `quicremote status` prints the state; redact names and addresses before you share it |
| Service | `QuicRemote` ("QuicRemote Remote Unlock Service") |
| Settings | `%ProgramData%\QuicRemote\settings.json` |

## Common checks

1. **Is the service running?** Run `sc query QuicRemote`.
2. **Is the tray host running in your session?** Run `quicremote status`.
3. **Updates.** QuicRemote never updates itself. If a version is wrong, your IT provider redeploys it.

## Reporting a problem

Tell your IT provider. Include:

- the redacted `quicremote status` output
- the time it happened
- what you were doing

Developers can open an issue at https://github.com/Slickspacestech/quicremote/issues.

**Don't report QuicRemote problems to the TailRemote project.**

The upstream TailRemote guide is kept at [docs/upstream/SKILL.md](docs/upstream/SKILL.md). Much of it still applies to the host, but not its download and update links.
