# Signs the session-token vectors with Erlang's :crypto, the way the platform will, and prints
# them as a C header. SPDX-License-Identifier: AGPL-3.0-or-later
#
#   elixir qr/tests/gen_token_vectors.exs > qr/tests/token_vectors.h
#
# The format is in qr/protocol/qr_token.h. ECDSA signatures are randomized, so each run gives
# different bytes; every run's vectors must pass test_tokens.
defmodule Tok do
  import Bitwise

  # QUIC varints, as qr_write_varint writes them.
  def varint(v) when v < 0x40, do: <<v::8>>
  def varint(v) when v < 0x4000, do: <<0x4000 ||| v::16>>
  def varint(v) when v < 0x40000000, do: <<0x80000000 ||| v::32>>
  def varint(v), do: <<0xC000000000000000 ||| v::64>>

  def payload(f) do
    "QT" <>
      varint(f.version) <>
      varint(f.kind) <>
      f.session <>
      varint(f.device) <>
      varint(f.perms) <>
      varint(f.approval) <>
      varint(f.not_before) <>
      varint(f.expires) <>
      varint(byte_size(f.tech)) <> f.tech <> org(Map.get(f, :org)) <> Map.get(f, :extra, "")
  end

  # The technician's MSP, when the platform sends one.
  def org(nil), do: ""
  def org(o), do: varint(byte_size(o)) <> o

  # ECDSA P-256 over SHA-256 as r || s (what CNG verifies); :crypto gives DER.
  def sign(payload, priv) do
    der = :crypto.sign(:ecdsa, :sha256, payload, [priv, :secp256r1])
    {:"ECDSA-Sig-Value", r, s} = :public_key.der_decode(:"ECDSA-Sig-Value", der)
    <<r::256, s::256>>
  end

  def token(f, priv), do: payload(f) <> sign(payload(f), priv)

  def c_array(name, bin) do
    bytes =
      bin
      |> :binary.bin_to_list()
      |> Enum.map(&"0x#{String.pad_leading(Integer.to_string(&1, 16), 2, "0")}")
      |> Enum.chunk_every(16)
      |> Enum.map_join(",\n    ", &Enum.join(&1, ", "))

    "static const uint8_t #{name}[] = {\n    #{bytes}};\n"
  end
end

key = fn seed ->
  priv = :crypto.hash(:sha256, seed)
  {pub, _} = :crypto.generate_key(:ecdh, :secp256r1, priv)
  {pub, priv}
end

{pub1, priv1} = key.("quicremote token test key 1")
{pub2, priv2} = key.("quicremote token test key 2")

base = %{
  version: 1,
  kind: 1,
  session: :binary.list_to_bin(Enum.to_list(0..15)),
  device: 228,
  perms: 0x7F,
  approval: 0,
  not_before: 1_765_000_000,
  expires: 1_765_043_200,
  tech: "Test Tech"
}

viewer = Tok.token(base, priv1)
<<head::binary-size(20), byte, rest::binary>> = viewer
tampered = head <> <<Bitwise.bxor(byte, 1)>> <> rest

vectors = [
  {"kKey1Pub", pub1},
  {"kKey2Pub", pub2},
  {"kViewerOk", viewer},
  {"kHostOk", Tok.token(%{base | kind: 2, approval: 1, expires: base.not_before + 120}, priv1)},
  {"kExtraFields", Tok.token(base |> Map.put(:org, "Example IT") |> Map.put(:extra, <<1, 2, 3>>), priv1)},
  {"kWithOrg", Tok.token(Map.put(base, :org, "Example IT"), priv1)},
  {"kOrgTooLong", Tok.token(Map.put(base, :org, String.duplicate("x", 129)), priv1)},
  {"kOrgPastEnd", Tok.token(Map.put(base, :extra, <<5, ?a>>), priv1)},
  {"kOtherKey", Tok.token(base, priv2)},
  {"kTampered", tampered},
  {"kVersion2", Tok.token(%{base | version: 2}, priv1)},
  {"kUnicodeTech", Tok.token(%{base | tech: "Zoë Ångström"}, priv1)},
  {"kBigDevice", Tok.token(%{base | device: 4_000_000_000}, priv1)}
]

IO.puts("""
/* Session-token vectors signed by Erlang's :crypto (gen_token_vectors.exs). Do not edit:
   regenerate with  elixir qr/tests/gen_token_vectors.exs > qr/tests/token_vectors.h  */
#pragma once
#include <stdint.h>
""")

for {name, bin} <- vectors, do: IO.puts(Tok.c_array(name, bin))
