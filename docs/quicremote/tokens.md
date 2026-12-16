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
            | not_before | expires | tech
signature = ECDSA P-256 over SHA-256(payload), r || s (32 bytes each, big-endian)
```

| Field | Meaning |
|---|---|
| `version` | 1. A higher one is refused, never guessed at. |
| `kind` | 1 = viewer token (the viewer sends it in HELLO's `grant`). 2 = host token (for starting a listener for one session; not used yet). |
| `session` | The platform's id for the session, 16 random bytes. |
| `device_id` | The platform's id for the PC. It must equal the host's `--device-id`. |
| `permissions` | `QR_PERM_*` bits. The host grants what it can offer, masked by these bits. A token without `QR_PERM_VIEW` is refused. |
| `approval` | 0 = unattended. 1 = ask the person at the PC first (see Ask first below). |
| `not_before`, `expires` | Unix seconds. 60 s of clock difference is allowed either way. |
| `tech` | The technician's name, UTF-8, at most 128 bytes. It is logged, and later shown on the PC. |

All numbers are QUIC varints, as on the wire. Fields after `tech` are covered by the signature
and ignored, which leaves room for a later platform to add some.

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
`qr/host/qr_ask.cpp` shows a small top-most prompt on the PC: "*tech* wants to connect to this
PC", what they'll be able to do, a countdown, and **Allow** / **Don't allow** buttons.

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

## Viewer

```
QuicRemoteViewer --connect H:P --pin HEX --grant-file token.hex
```

The file holds the token as raw bytes or as hex. When the PC refuses, the viewer prints the
reason, shows it in a message box (windowed) and exits with code 5. It never tries to reconnect
after a refusal.

## Testing

- **Unit:** `test_tokens` checks tokens signed by Erlang (`qr/tests/token_vectors.h`, regenerated
  by `elixir qr/tests/gen_token_vectors.exs > qr/tests/token_vectors.h`). It covers every
  flipped bit, truncation, key rotation, the time window and single use. `fuzz_protocol` parses
  random tokens.
- **By hand:** `elixir qr/tests/mint_token.exs --pub` prints the test key, and
  `elixir qr/tests/mint_token.exs --device 228 --out t.hex` mints a token
  (`--perms`, `--approval`, `--kind`, `--ttl`, `--not-before-offset`, `--tech`). **The test key is
  derived from a public string: anyone can mint tokens for it.** Never give it to a PC that
  matters.

Loopback run (synthetic source, 2026-12-16): a good token was accepted, and a view-only token
gave view only. The host refused, each with its own reason: wrong device, expired, Ask first, a
host token, another key's signature, no token, and the old secret.

## Not built yet

- **Host tokens:** the agent asks the service to listen for one session (named pipe), and the
  service checks the token with `UseOnce`.
- **Managed mode without a LAN listener:** register with the relay for that session only.
- **The technician's name on the PC** (the privacy notice and a "connected" notice).
