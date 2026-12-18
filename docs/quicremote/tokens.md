# Platform session tokens

A host started with the platform's public key takes a session only with a token the platform
signed for that PC. The token also sets what the technician may do. This replaces the shared
control secret for managed PCs. The secret still works on a host that has no platform key, as
before.

## Format

`qr/protocol/qr_token.h` is the authority. Briefly:

```
token     = payload || signature
payload   = "QT" | version | kind | session (16 bytes) | device_id | permissions | approval
            | not_before | expires | tech [| org]
signature = ECDSA P-256 over SHA-256(payload), r || s (32 bytes each, big-endian)
```

| Field | Meaning |
|---|---|
| `version` | 1. A higher one is refused, never guessed at. |
| `kind` | 1 = viewer token (the viewer sends it in HELLO's `grant`). 2 = host token (for starting a listener for one session; not used yet). |
| `session` | The platform's id for the session, 16 random bytes. |
| `device_id` | The platform's id for the PC. It must equal the host's `--device-id`. |
| `permissions` | `QR_PERM_*` bits. The host grants what it can offer, masked by these bits. A token without `QR_PERM_VIEW` is refused. Two bits are session flags rather than permissions (build 32, see below). |
| `approval` | 0 = unattended. 1 = ask the person at the PC first (see Ask first below). |
| `not_before`, `expires` | Unix seconds. 60 s of clock difference is allowed either way. |
| `tech` | The technician's name, UTF-8, at most 128 bytes. It is logged and shown on the PC. |
| `org` | Optional (build 23): the technician's own MSP, UTF-8, at most 128 bytes. The PC says "*tech* from *org*". On a client shared between MSPs it isn't the PC's MSP, which is why it travels in the token and not in the PC's brand. A token without it is still good. |

**Session flags** (build 32), in `permissions`; a host before build 32 ignores them:

- `QR_PERM_OWN_USER` (bit 8, `0x100`): the person connecting is the PC's own user working from
  elsewhere, not a technician, and `tech` is their name. The session notice says "*tech* is using
  this PC remotely" and the privacy screen "*tech* is using this PC remotely" (while no technician
  also holds privacy mode). `org` is not shown for them.
  From build 33 the PC locks when such a session ends, however it ends (privacy mode staying on
  until it has), and Ctrl+Alt+Delete at the PC under privacy mode ends it (as it ends any session).
- `QR_PERM_PRIVACY_START` (bit 9, `0x200`): privacy mode goes on as the viewer is let in, as if it
  had asked (with `QR_PERM_PRIVACY` only). The viewer may still turn it off. A viewer back after a
  lost connection or a host restart keeps its own choice, and a second (direct) path takes no hold.
- Like the permissions, the host and viewer tokens of one session must both carry a flag.

All numbers are QUIC varints, as on the wire, and each text field is a varint length then the
bytes. Fields after `org` are covered by the signature and ignored, which leaves room for a later
platform to add some.

**Signing on the platform (Erlang/Elixir):** `:crypto.sign(:ecdsa, :sha256, payload, [priv, :secp256r1])`
returns DER. Convert it to `r || s` with
`:public_key.der_decode(:"ECDSA-Sig-Value", der)` → `<<r::256, s::256>>`. The public key the host
needs is the uncompressed point (`04 || X || Y`, 65 bytes) that
`:crypto.generate_key(:ecdh, :secp256r1, priv)` returns, written as hex.

## Host

```
qr_host --device-id 228 --grant-key <130 hex digits> [--grant-key <next key>]
```

- **Up to 4 keys at once**, so a key can be rotated: add the new one, move the platform to it,
  then drop the old one.
- **With a key, the secret is not used.** A HELLO that carries no valid token is refused with an
  ERROR (`QR_ERR_GRANT`, or `QR_ERR_DENIED` for Ask first) that gives the reason. The host closes
  the session 2 s later. It doesn't close straight away, because a QUIC close aborts every
  stream, including the ERROR still in flight.
- **Before the host accepts a HELLO, a session gets nothing but ping replies.** That includes the
  picture. Without a key, a viewer with no secret may still watch, as before.
- The service passes its host arguments through, so `qr_host --install-service --device-id N --grant-key HEX`
  makes a managed service.
- A viewer token can be used again until it expires, so a window can reconnect after a
  sign-out. `GrantVerifier::UseOnce` exists for host tokens, which must start one session only.

## Ask first

With `approval` 1, the host asks before it gives the session anything, including the picture.
`qr/host/qr_ask.cpp` shows a small top-most prompt on the PC: "*tech* from *org* wants to connect
to this PC" (for example "Jordan Tech from Example IT wants to connect to this PC"), what
they'll be able to do, a countdown, and **Allow** / **Don't allow** buttons, under the PC's MSP's
brand (below).

- **Asked only when someone can answer.** That means a user is signed in to the host's session
  and it isn't locked (`CanAsk`, `WTSSessionInfoEx`). Otherwise the host refuses at once with
  `QR_ERR_DENIED`: "nobody is signed in at the PC to ask", or "the PC is locked: its user has to
  unlock it, then connect again".
- **Never answered by a key.** The prompt doesn't take the focus (`WS_EX_NOACTIVATE`,
  `MA_NOACTIVATE`) and has no default button. Enter or Space typed into another app can't answer
  it; only a click does.
- **Refused** when nobody answers in time (`--ask-seconds`, default 45), the person clicks Don't
  allow or closes the prompt, or the PC locks or signs out while it's up. That last case stops
  anyone at the lock screen from answering. The technician gets the reason.
- **While it waits, the viewer gets a NOTICE**, and another every 10 s with the time left. The
  session gets nothing else until Allow.
- **The prompt runs on its own thread**, which calls `Host::grant` (the same path as an
  unattended HELLO) or `Host::refuse`. `reap` drops the prompt, joining that thread, before it
  releases the session, so the thread never uses a freed session.
- `qr_askclick` (tools) finds the prompt, prints where it is and what it says, and clicks Allow
  or Don't allow with a real mouse click. It's for test PCs nobody is using.

## Platform settings and the brand (build 23)

The platform's agent configures the service before every session (`qr_ctl.h` `op=configure`,
`qr/host/qr_platform.h`), so a PC needs no keys or ids on its command line: the installer runs
`qr_host --install-service --no-listen` and the agent does the rest.

| Field | Meaning |
|---|---|
| `grant_keys` | The platform's public keys, hex, comma-separated, at most 4. Empty = none (the service takes no platform sessions). |
| `device_id` | The platform's id for the PC. Keys need one. |
| `brand_name` | The PC's MSP as its users know it, UTF-8. Control characters and direction overrides are removed; at most 60 characters. |
| `brand_color` | `#RRGGBB`: a strip down the left edge of the PC's windows. |
| `brand_logo` | A PNG, JPEG, BMP or GIF on a local drive, at most 1 MB. |

- **A missing field changes nothing**; the `brand_*` fields go together, so the agent sends the
  whole brand every time. Everything is checked before anything changes, keys included.
- **The service keeps them** in `ProgramData\QuicRemote\platform.txt` (SYSTEM and Administrators
  only, the control protocol's own format), which wins over `--grant-key`/`--device-id`, and hands
  them to its host: `--platform-file` when it starts it, `op=configure` while it runs. The same
  settings again write nothing (`changed=0`).
- **The logo is copied** into that folder as `logo-<first 8 bytes of its SHA-256, hex>`, after a
  check of its size and first bytes, so the host (SYSTEM) only ever decodes a file that SYSTEM and
  Administrators alone can change, and a new logo is a new path. Older copies are removed.
- **Where it shows:** the session notice (title bar, colour strip, logo or name at the top, "*tech*
  from *org* is connected to this PC"), the Ask-first prompt, and the privacy screen ("Your *MSP*
  technician is working on this PC", logo on a light panel). Without a brand they say QuicRemote.
- Tested on loopback (2026-12-16, synthetic host with `--control-pipe`): `--platform-file` read at
  start; configure set keys, id and brand (UTF-8 name from a file); a bad key, keys without an id
  and a relative logo path were each refused with nothing changed; `grant_keys=` unmanaged it.

## Viewer

```
QuicRemoteViewer --connect H:P --pin HEX --grant-file token.hex
```

The file holds the token as raw bytes or as hex. When the PC refuses, the viewer prints the
reason, shows it in a message box (windowed) and exits with code 5. It never tries to reconnect
after a refusal.

### Links from the platform (build 19)

The platform's Connect opens a link in the technician's browser:

```
quicremote://connect?relay=H:P&relay_token=HEX&pin=HEX&grant=HEX&session=HEX&name=TEXT
```

`QuicRemoteViewer --register-links KEY[,KEY]` makes this viewer open such links for the current
user (`HKCU\Software\Classes\quicremote`, no admin needed); the command it registers is
`"<viewer>" --trust-key KEY[,KEY] --link "%1"`. `--unregister-links` removes it.

Any web page can open a `quicremote://` link, so a link is taken only when (`qr_link.cpp`):

- its grant is a **viewer** token signed with one of the trusted keys and current (the same
  checks as the host's, `GrantVerifier`);
- the grant, the relay token (version 1, viewer role) and `session` name one session;
- the relay is `host:port`, the pin 64 hex digits.

Otherwise nothing is opened and the viewer says why. Without that, a page could point the viewer
at a host of its own choosing, which would then get the technician's keystrokes and clipboard.
`--link` must be the **last** argument (one browser-supplied argument), so a link that smuggles
in a quote can't add options; `--link` with `--connect`, `--relay`, `--pin`, `--secret` or
`--grant-file` is refused. `name` (the PC's name) only titles the window; the name the PC is
shown is the technician's, from the signed grant. Remembered window placement is keyed by the
token's device id. When a link's session never starts (the relay refused, or the PC wasn't
reached in time) the viewer says so rather than vanishing.

Tested on loopback (2026-12-16, relay + a synthetic-source host): a good link streamed; a grant
for another session was refused before anything was sent; a wrong pin never connected.

## Testing

- **Unit:** `test_tokens` checks tokens signed by Erlang (`qr/tests/token_vectors.h`, regenerated
  by `elixir qr/tests/gen_token_vectors.exs > qr/tests/token_vectors.h`). It covers every
  flipped bit, truncation, key rotation, the time window and single use. `fuzz_protocol` parses
  random tokens.
- **By hand:** `elixir qr/tests/mint_token.exs --pub` prints the test key, and
  `elixir qr/tests/mint_token.exs --device 228 --out t.hex` mints a token
  (`--perms`, `--approval`, `--kind`, `--ttl`, `--not-before-offset`, `--tech`, `--org`, `--session`). **The test key is
  derived from a public string: anyone can mint tokens for it.** Never give it to a PC that
  matters.

Loopback run (synthetic source, 2026-12-16): a good token was accepted, and a view-only token
gave view only. The host refused, each with its own reason: wrong device, expired, Ask first, a
host token, another key's signature, no token, and the old secret.

## Sessions through the relay (build 17)

A managed PC needs no open port. For each session the platform signs a **host token** (kind 2,
for this PC, with a fresh 16-byte session id) and gives it to the agent, which asks the service
to listen for that one session:

```
agent ──pipe──▶ service (SYSTEM) ──inherited pipe──▶ qr_host (console session)
                  checks the host token              binds to the relay for that session,
                  (UseOnce)                          accepts only that session's viewer
```

- **`\\.\pipe\QuicRemoteHost`** belongs to the service: SYSTEM and Administrators only, this
  PC only, one instance created first-instance (so nobody else can take the name), one request
  per connection. Messages are `key=value` lines ending with a blank line
  (`qr/host/qr_ctl.h`); a reply has `ok=1`, or `ok=0` and `error=`.
- **`op=session_start`** `host_token=HEX relay=HOST:PORT relay_token=HEX`. The service checks the
  token (kind, device, time, signature) and uses it once, then asks the host child to listen. The
  reply has `session`, the relay's `port`, the certificate `fingerprint` the viewer must pin, and
  `version` (from build 18). The fingerprint changes whenever the service restarts or renews its
  certificate, so the platform takes it from this reply, never from an earlier one.
- **`op=session_end`** `session=HEX` closes that session's viewer and its listener. The viewer
  gets an ERROR `QR_ERR_ENDED` ("the session was ended from the platform") 2 s before the close,
  says so, doesn't reconnect, and exits with code 0.
- **`op=sessions`** (build 21) says which platform sessions are still open and which ended in
  the last hour, and why: `active=HEX,HEX`, `connected=HEX` (build 22: the viewer is in, past
  Ask first), `ended=HEX:reason,HEX:reason`, `host=1` (`host=0`:
  no host is running, so it has no sessions). The reasons are `viewer_gone`, `no_viewer`,
  `ended_at_pc`, `ended_by_platform`, `denied` (Ask first said no, or nobody could be asked) and
  `refused` (the viewer's token); a listener is in one list or the other, never neither. The
  agent asks every 5 s while a session is open and tells the platform once it ends, so a session
  that ends without the platform (the viewer closed, nobody came, End session on the PC) doesn't
  stay open there.
- **`op=status`** gives the version, the fingerprint, whether the service is managed, the host
  child's pid and session, and how many sessions and listeners the child has.
- **The host child gets its own channel**: the service makes a SYSTEM-only, first-instance pipe
  under a random name, opens its client end inheritable, and passes it as `--control-handle`
  (the child inherits that handle and the certificate pipe and nothing else). The child takes
  `op=listen` / `op=end` / `op=status` / `op=sessions` on it.
- **A listener takes one viewer, for its own session.** The viewer's token must name the same
  session, and the host token's `permissions` and `approval` bound what the viewer gets. A
  listener nobody reaches within 45 s is closed, and so is one whose viewer left (one whose
  viewer lost the connection waits 90 s for it, build 25).
- `--no-listen` runs the host with no LAN listener, so the relay is its only way in.
  `--control-pipe NAME` gives a host started by hand the same channel, for tests.
- `qr_ctl [--pipe NAME] key=value ...` sends one request (`key=@file` reads the value from a
  file) and exits 0 when the reply has `ok=1`.

Through the real service on a test PC (2026-12-16, relay on loopback): a token for another PC,
a viewer token used as a host token and the same host token used twice were refused, each with
its own reason. The right one started a listener; a headless viewer came through the relay and
got the lock screen at 2560x1440; `session_end` closed both.

`op=sessions` on loopback (synthetic host, 2026-12-16): a viewer that left after 4 s gave
`viewer_gone`, a viewer token for another PC `refused`, `op=end` `ended_by_platform`, and a
session nobody reached `no_viewer` after 45 s. `ended_at_pc` and `denied` need the PC's own
windows and wait for a test PC.

## Coming back: a lost connection, a new user (build 25)

A session survives the host restarting and the network dropping for a while, without the
technician clicking Connect again.

- **The viewer reconnects on its own** when the connection was lost rather than closed or
  refused: for up to 2 minutes through a relay (5 minutes direct), with a small "Reconnecting to
  *PC*…" window showing the time left and a Cancel button. Through a relay it binds again from
  the **same local port**; its relay token has expired by then, the relay refuses the new bind but
  keeps the old registration, which forwarding keeps alive. If the PC doesn't come back the viewer
  says so and exits. `--reconnect` turns this on for a headless viewer, for tests.
- **The host keeps a listener whose admitted viewer lost the connection** (a transport close:
  idle timeout or unreachable, never a close by either side) for 90 s, and lets that viewer back
  in with the **same token, even expired**: the host remembers the SHA-256 of the token it
  admitted and checks only the signature, device and session of a token with that hash. Any other
  token is checked in full, and refusing it no longer ends a session whose viewer is coming back.
  With Ask first, the same viewer coming back to the same host isn't asked again; after a host
  restart (a new user at the PC) it is.
- **A new console user restarts the host child** (switching user, signing out, the sign-in screen
  after a restart of the session). Before stopping it the service asks it for each session's relay
  port and admitted token hash (`op=sessions` `rejoin=HEX:port:sha,…`), keeps them for 90 s
  (`qr/host/qr_carry.h`), and once the new child is up sends it `op=listen` with `rejoin=1`,
  `port=` and `grant=`. The new child binds to the relay from that port; with the relay token
  expired the bind is refused, but the relay still has the old registration, so it listens
  anyway. While a session is carried the service lists it in `active` (with `host=1`, even
  between children), so the agent doesn't end it. A session nobody takes back within 90 s ends
  as `host_stopped`; a certificate renewal ends its sessions as `host_stopped` at once (the pin
  changes, so the viewer couldn't come back).
- **Windows Firewall**: the host's QUIC socket isn't the socket that bound to the relay, so its
  firewall state doesn't cover the relay's packets, and with no inbound rule they are dropped
  (the viewer sees a black window and gives up). The service adds an inbound rule for its own
  program (the host child is the same file), UDP, from the relays it was given (the last 8),
  all profiles: **"QuicRemote host (relay)"**, group "QuicRemote". It is updated with each
  session and removed when the service stops. When Group Policy makes local rules not apply, or
  blocks every inbound connection, the service logs it.

A PC restart is not covered: the service's state and both relay tokens are gone, and the
platform has to start a new session.

Tested on loopback (2026-12-16, `qr/tests/e2e/rejoin_e2e.py`: a synthetic host, a headless
viewer and `fake_relay.py`): forwarding black-holed for longer than the relay's idle timeout,
the viewer came back with its expired token; a second host listening again on the first one's
port let the same expired token in and refused another expired token for the same session.
`test_carry` covers the service's side.

## Direct connections beside the relay (build 26)

QUIC has no NAT traversal of its own, so a session through the relay finds a direct path the way
the relay registration does, on fresh UDP ports, and keeps the relayed connection as a standby.

- **Who may**: the viewer token's `QR_PERM_DIRECT` (bit 7, `0x80`) and the listener's
  `permissions`. A platform that mints `0x7F` keeps every session relayed. `--no-direct` on the
  host or the viewer turns it off there.
- **Where the ends are**: a new relay message, `PROBE` (`00 51 52 04 | nonce(8) | token(58)`, the
  body of a BIND), answered with `SEEN` (`00 51 52 05 | nonce(8) | family(1) | addr(16) |
  port(2)`: family 4 or 6, an IPv4 address in the first 4 bytes, port big-endian) or `REJECT`.
  Either role's token is accepted, expired up to a day ago (a session carried over a lost
  connection still finds a path); nothing is registered. SEEN is smaller than PROBE, so a
  spoofed PROBE gains nothing. A relay without PROBE never answers: after 5 tries the viewer
  stays relayed for the session.
- **`PATHS`** (`0x22`, either way, on the relayed connection): `attempt`, `flags`
  (`SAME_SITE` 1, `READY` 2, `GIVE_UP` 4), then up to 8 addresses, each `kind` (`PUBLIC` 1,
  `LAN` 2), `family`, the address (4 or 16 bytes) and the port. Unknown flags and kinds are
  ignored, so a later build can add some.
  1. The viewer probes from a fresh port and sends `PATHS{attempt, [PUBLIC: where the relay saw
     it]}`.
  2. The host probes from its own fresh port, sends `PUNCH` (`00 51 52 06 | nonce(8)`, 12 bytes)
     from it to the viewer's address (which opens its NAT to the viewer's replies), closes it,
     adds the viewer's addresses to the **"QuicRemote host (direct)"** firewall rule (UDP, this
     program, to exactly the direct ports; Windows Firewall keeps UDP state per socket, so the
     punch doesn't count for msquic's) and listens on that port. It answers `READY` with its
     public address, and when both ends are seen at one public address, `SAME_SITE` and its own
     LAN addresses as well.
  3. On one site the viewer sends its LAN addresses (`SAME_SITE`) and the host lets those in too
     before answering `READY` again. LAN addresses are never shared between two sites.
  4. The viewer connects: each LAN address for 1.5 s from any port, then the public one for 4 s
     from the port the relay saw, with HELLO `caps` `QR_CAP_PATH`. The host takes the same
     token on both connections.
- **Moving over**: when the direct connection is in, the viewer subscribes on it; the host
  moves the streams there and the relayed connection waits as the standby (still pinged). If the
  direct connection closes, or stops answering for 3 s while the relayed one answers, the viewer
  moves back at once and tries again after 15, 30, 60, 120 then 300 s. A direct path that held
  for a minute starts that count again. If the relay goes instead, the session carries on
  direct; if both go, the reconnect above takes over.
- **On the host**: one direct listener per session; one nobody used goes after 20 s, one whose
  connection went goes with it (and with it its addresses in the rule). The service removes the
  rule when it starts and when it stops. `op=sessions` lists in `direct` the sessions carried by
  a direct connection now. `--no-firewall` leaves the rule alone (tests on one PC).

Limits: a symmetric NAT (carrier-grade NAT, many mobile networks) on both ends gives every
destination its own port, so the address the relay saw is wrong for the other end and the
session stays relayed. One end behind it is usually fine, since the other end's address is
right. LAN addresses are IPv4 only.

Tested on loopback (2026-12-16, `qr/tests/e2e/direct_e2e.py`; `fake_relay.py` plays the
network: a forwarding "NAT" port for the host's direct path, another loopback address for the
viewer): the session moved to the direct path; with that path cut it was back on the relay
after 3 s and direct again on the next try; with the relay cut for longer than its idle timeout
it carried on direct; a direct path that never opened, a relay without PROBE and a token without
`0x80` all stayed relayed; on one site the viewer came in on a LAN address. `test_direct` covers
PROBE, SEEN, REJECT and the punches.

## Not built yet

- **The platform's side** is built but not deployed (Brightpass `RemoteDesktop`, a branch): it
  signs the tokens, mints the relay's, pushes `rd_session_start` / `rd_session_end` to the agent
  and hands the technician the link above.
- **An installer** for the viewer that registers the links with the platform's key.
- **The technician's name in the privacy notice** (it says "your technician").

## On the PC during a session (build 20)

While a technician is connected the PC shows a small notice at the bottom right of its main
display (`qr_notice.cpp`): who is connected (the name from the platform's token, or "A
technician"), whether they can use the mouse and keyboard, and **End session**. Like the Ask-first
prompt it never takes the keyboard focus and has no default button; it can be dragged but not
closed. It stays in the picture, so the technician sees it and doesn't click it by accident. It
is hidden while privacy mode covers the screens and goes when the last technician leaves.

End session ends every session the way the platform's `session_end` does: the viewer gets
`QR_ERR_ENDED` "the person at the PC ended the session" and closes 2 s later. The host shows the
notice only with the desktop source; `--no-notice` leaves it out.
