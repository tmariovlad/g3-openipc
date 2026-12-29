# wfb-ng debug capture format (`-D` UDP output)

Vectors are produced by `tools/make_vectors.sh` at generation time. Nothing in this
format is stored in the repository (no keys, no packet dumps).

## Layout under the output directory

```text
OUT_DIR/
  index.json          # list of case directory names
  <case>/
    meta.json         # parameters and expected cleartext (hex)
    gs.key            # RX keypair (gs secret + drone public), mode 0600, ephemeral
    drone.key         # TX keypair (drone secret + gs public), mode 0600, ephemeral
    packets.wfbv      # captured datagrams from loopback UDP (-D port)
```

## `meta.json`

JSON object fields:

| Field | Meaning |
|-------|---------|
| `k`, `n` | Reed–Solomon FEC sizes passed to `wfb_tx -k`/`-n` |
| `epoch` | `-e` argument (64-bit) |
| `link_id` | `-i` argument (low 24 bits) |
| `radio_port` | `-p` argument |
| `input_port` | `-u` UDP port fed to `wfb_tx` |
| `debug_port` | `-D` loopback capture port |
| `payloads` | array of `{ "seed": int, "len": int }` — one UDP datagram each, in order |
| `wlan_label` | dummy interface name required by `wfb_tx` (not used on air with `-D`) |

Cleartext bytes for each payload: `numpy.random.Generator(PCG64(seed)).integers(0, 256, len).tobytes()`.

## `packets.wfbv`

Binary stream:

1. Magic ASCII `WFBV1\0` (6 bytes).
2. Repeated records: `uint32_be byte_length` then `byte_length` bytes = one UDP
   payload as sent by `wfb_tx` in debug mode (`UdpTransmitter`).

Each datagram is `wrxfwd_t` (17 bytes, little-endian host layout as in
`third_party/wfb-ng/src/wifibroadcast.hpp`) followed by the wfb-ng air payload
**without** radiotap or 802.11 headers — either:

- `wsession_hdr_t` + `crypto_box` ciphertext (session announce), or
- `wblock_hdr_t` + `crypto_aead_chacha20poly1305` ciphertext (data/FEC shard).

This matches what `wfb_rx` reads after stripping `wrxfwd_t` in `network_loop()`.

## Tool build

`wfb_tx` and `wfb_keygen` are built from vendored `third_party/wfb-ng` into a
directory outside the mod tree (see `make_vectors.sh`). `wfb_tx` is always run
with `-D <port>` so no monitor-mode injection occurs.