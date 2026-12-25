# Makeup system

Real-time makeup on the TrueDepth face mesh, one renderer on two GPUs, looks
that are pure data, and a studio on the desktop and on the phone.

## Principles

1. **Pigment filters light, it does not replace it.** Work in linear light.
   Translucent products are per-channel transmittance over the wearer's skin
   (Beer–Lambert); opaque products are re-lit by the shading already in the
   camera pixels; shine is added specular from the measured light. Pores,
   creases and shadows survive every product at normal strength.
2. **The wearer's face decides placement.** Mesh regions are measured in
   millimetres on the canonical head; lips, lids and brows are located on the
   camera pixels. Hair, hands and glasses in front of the face stay unpainted.
3. **A look is a document, not a texture.** No per-look image files. Placement
   masks are baked from the document at runtime, so every shape is editable
   live.
4. **One registry.** `makeup::schema()` lists every parameter with its range,
   unit and label. Editors, validation, defaults and IPC all read it.
5. **One shader source.** GLSL in `shaders/makeup/`; the MSL is generated.

## Modules (`src/makeup/`)

| File | Owns |
|---|---|
| `makeup.h` | public surface |
| `look.cpp` | registry, document parse / validate / defaults / v1 migration |
| `library.cpp` | built-in and user looks, live edits, revisions |
| `regions.cpp` | placement masks baked from a look on the canonical head |
| `frame.cpp` | per-frame uniforms and strand/stroke geometry, no GPU calls |
| `gl_backend.cpp`, `metal_backend.mm` | passes only |
| `capture.{h,cpp}` | recorded captures: index, decode, append |
| `link.{h,cpp}` | Studio Link server (desktop) |

`src/arkit_face.*` (face slot) and `src/arkit_eyes.*` (eyelid measurement)
keep their roles.

## Commands (levers)

| Method | Params | Result |
|---|---|---|
| `makeup_schema` | — | `{sections:[{id,label,icon,amount,params:[…]}]}` |
| `makeup_list` | — | `{looks:[{id,name,builtin,dirty,tags,swatches}]}` |
| `makeup_get` | `id` | `{id, look, revision}` |
| `makeup_patch` | `id`, `patch` (RFC 7396) | `{revision}` |
| `makeup_put` | `id`, `look` | `{revision}` |
| `makeup_revert` | `id` | `{revision}` |
| `makeup_save` | `id`, `name?` | `{id}` |
| `makeup_rename` | `id`, `name` | `{}` |
| `makeup_delete` | `id` | `{}` |

Errors name the offending path and the accepted range.

## Studio Link

The phone streams its camera frames and face state to the desktop studio; the
desktop streams look edits back. Both screens show the same look on the same
live face.

**Transport.** The desktop listens on TCP `47820`; the phone connects. TLS 1.2
with a pre-shared key (`TLS_PSK_WITH_AES_128_GCM_SHA256`); no plaintext mode.
PSK identity: the 16-hex-digit pairing id. PSK: 32 random bytes. The server
listens only while the studio is open with the link enabled.

**Pairing.** The desktop shows a QR code:

    popmaker://link?v=1&n=<desktop name>&h=<ip[,ip…]>&p=47820&i=<pairing id>&k=<base64url key>

The phone stores it in the Keychain (this device only) and reconnects by
itself while its studio is open. The desktop stores its key with mode 0600.
"Forget" on the desktop replaces the key and drops the connection. One phone
at a time; a new connection replaces the old one.

**Framing.** `u8 type`, `u32 length` (little-endian), payload. Payloads over
8 MiB, unknown major versions, and malformed messages close the connection.
Unknown types are skipped.

| Type | Dir | Payload |
|---|---|---|
| 1 `hello` | both, first | JSON `{v:1, app, name, device?}` |
| 2 `frame` | phone → desktop | `u32 json_len`, JSON header, `u32 vert_len`, 1220×3 float32 LE, JPEG |
| 3 `look` | both | JSON `{id, look, amount, revision}` — show this look now |
| 4 `library` | both | JSON `{looks:[{id, look, modified}]}` user looks only |
| 5 `ack` | desktop → phone | `u32` last frame number shown |
| 6 `ping` | both | empty; every 2 s of silence, 6 s without data = dead |
| 7 `delete` | both | JSON `{id}` user look removed |

The frame JSON header is a `frames.jsonl` line (docs/ARKIT_REPLAY_QA.md)
without `verts` and `img`, plus `n` (frame number). The phone sends the raw
camera frame, never the made-up one, and keeps at most two unacknowledged
frames in flight: it drops frames instead of building latency.

Look sync: while dragging, senders coalesce to 30 Hz and send the final value.
Last writer wins; a receiver never echoes a look it received. Saved user looks
merge by id, newest `modified` wins; a deletion travels only as `delete`.
