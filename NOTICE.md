# Notice

QuicRemote is a modified version of **TailRemote**, Copyright (C) Lewis Orton, from
https://github.com/LewisOrton/tailremote. It is licensed under the GNU Affero General Public
License version 3 (see [LICENSE](LICENSE)).

- **Fork point:** TailRemote commit `4535e56e3175387865e29c54324155e3ea98a42e` (v2.1.0), 2026-12-14.
- **Modified:** from 2026-12-15 onward, by the QuicRemote authors. The git history of this
  repository records every change. In outline:
  - **Renamed.** Product, binaries, service, paths and identifiers were renamed TailRemote →
    QuicRemote by `scripts/quicremote/rebrand.py`. Files under `macos/` and `linux/` are not
    renamed yet.
  - **No self-update.** The update check was removed, along with the virtual-display-driver
    mirror on tailremote.com.
  - **New work.** The QUIC transport, the Windows viewer and the session-grant checks are new
    work under the same license.

Third-party components and their licences are listed in
[THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md). The QUIC transport in `qr/` adds one more:

- **msquic** (https://github.com/microsoft/msquic), Copyright (c) Microsoft Corporation, MIT
  License, with **OpenSSL** (Apache License 2.0) linked into `msquic.dll`. It is fetched at build
  time from NuGet (`Microsoft.Native.Quic.MsQuic.OpenSSL`, pinned by version and SHA-256) along with
  its `LICENSE` and `THIRD-PARTY-NOTICES`, which go into any package that includes `msquic.dll`.

"TailRemote" is the name of the upstream project. QuicRemote is not affiliated with or endorsed by
its author.
