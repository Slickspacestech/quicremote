# Mints a session token the way the platform will, for tests. SPDX-License-Identifier: AGPL-3.0-or-later
#
#   elixir qr/tests/mint_token.exs --pub
#       prints the test key's public key (hex), for qr_host --grant-key
#   elixir qr/tests/mint_token.exs --device 228 [--perms 0x7F] [--approval 0] [--kind 1]
#       [--ttl 3600] [--not-before-offset 0] [--tech "Test Tech"] [--org "Test MSP"] [--session HEX32]
#       [--out FILE]
#       prints (or writes) the token in hex, for QuicRemoteViewer --grant-file
#
# The key is derived from --seed (default: the test vectors' key 1), so anyone can mint tokens
# for it: a test key only, never one a real PC trusts. The format is in qr/protocol/qr_token.h;
# gen_token_vectors.exs signs the unit-test vectors the same way.
defmodule Mint do
  import Bitwise

  def varint(v) when v < 0x40, do: <<v::8>>
  def varint(v) when v < 0x4000, do: <<0x4000 ||| v::16>>
  def varint(v) when v < 0x40000000, do: <<0x80000000 ||| v::32>>
  def varint(v), do: <<0xC000000000000000 ||| v::64>>

  def payload(f) do
    "QT" <>
      varint(1) <>
      varint(f.kind) <>
      f.session <>
      varint(f.device) <>
      varint(f.perms) <>
      varint(f.approval) <>
      varint(f.not_before) <>
      varint(f.expires) <>
      varint(byte_size(f.tech)) <> f.tech <>
      if(f.org == "", do: "", else: varint(byte_size(f.org)) <> f.org)
  end

  def sign(payload, priv) do
    der = :crypto.sign(:ecdsa, :sha256, payload, [priv, :secp256r1])
    {:"ECDSA-Sig-Value", r, s} = :public_key.der_decode(:"ECDSA-Sig-Value", der)
    <<r::256, s::256>>
  end

  def int(s) do
    case s do
      "0x" <> hex -> String.to_integer(hex, 16)
      _ -> String.to_integer(s)
    end
  end
end

{opts, _, _} =
  OptionParser.parse(System.argv(),
    strict: [
      pub: :boolean,
      seed: :string,
      device: :string,
      perms: :string,
      approval: :string,
      kind: :string,
      ttl: :string,
      not_before_offset: :string,
      tech: :string,
      org: :string,
      session: :string,
      out: :string
    ]
  )

priv = :crypto.hash(:sha256, Keyword.get(opts, :seed, "quicremote token test key 1"))
{pub, _} = :crypto.generate_key(:ecdh, :secp256r1, priv)

if opts[:pub] do
  IO.puts(Base.encode16(pub, case: :lower))
else
  now = System.os_time(:second) + Mint.int(Keyword.get(opts, :not_before_offset, "0"))

  f = %{
    kind: Mint.int(Keyword.get(opts, :kind, "1")),
    session:
      (case opts[:session] do
         nil -> :crypto.strong_rand_bytes(16)
         hex -> Base.decode16!(hex, case: :mixed)
       end),
    device: Mint.int(Keyword.fetch!(opts, :device)),
    perms: Mint.int(Keyword.get(opts, :perms, "0x7F")),
    approval: Mint.int(Keyword.get(opts, :approval, "0")),
    not_before: now,
    expires: now + Mint.int(Keyword.get(opts, :ttl, "3600")),
    tech: Keyword.get(opts, :tech, "Test Tech"),
    org: Keyword.get(opts, :org, "")
  }

  p = Mint.payload(f)
  hex = Base.encode16(p <> Mint.sign(p, priv), case: :lower)

  case opts[:out] do
    nil -> IO.puts(hex)
    path -> File.write!(path, hex <> "\n")
  end
end
