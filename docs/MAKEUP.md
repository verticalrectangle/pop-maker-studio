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
5. **One shader source.** GLSL in `shaders/makeup/`; the Metal shaders are
   generated from it. Run `tools/transpile_makeup.py` after every shader change
   and commit `src/generated/makeup_msl.h` with it: Apple builds stop when it is
   older than the GLSL.

## Modules (`src/makeup/`)

| File | Owns |
|---|---|
| `makeup.h` | public surface |
| `look.cpp` | registry, document parse / validate / defaults / v1 migration |
| `library.cpp` | built-in and user looks, live edits, revisions |
| `regions.{h,cpp}` | placement masks baked from a look on the canonical head |
| `frame.{h,cpp}` | per-frame uniforms and strand/stroke geometry, no GPU calls |
| `gl_backend.cpp`, `metal_backend.mm` | passes only |
| `passes.h` | what the backends share: target sizes, blur steps |
| `picture.cpp` | where parts of the face are on a frame, and points to drag |
| `capture.{h,cpp}` | recorded captures: index, decode, append |
| `link.{h,cpp}` | Studio Link server (desktop) |
| `link_wire.{h,cpp}` | Studio Link framing, message checks, pairing URI, TLS settings |

The desktop studio is `src/ui/workspace_makeup.cpp` and `src/ui/makeup/`:
`session` holds the work (look, history, picture, phone) and is the only thing
that changes looks, `render` draws the stage and the look cards, `view` keeps a
part of the face in place, and each panel is one file that builds its controls
from `schema()`. `studio-smoke` tests what needs no window. `pop-maker-studio
--offscreen` runs the app without a display on the real graphics card, driven
over IPC.

`src/arkit_face.*` is the face slot. `src/arkit_eyes.*` measures the eyelids and
brows on each frame's own pixels, `src/arkit_lips.*` follows the lips; everything
that has to sit on them uses that measurement, not ARKit's mesh.

### Lips

The outer border is a line on the skin, so it is carried with the skin instead
of being found again on every frame:

1. **Strip.** Around each border the picture is unrolled along the mesh's own
   lines: 37 columns along the lip, 57 rows of 0.25 mm across it. Two values are
   kept: brightness, and red minus yellow, the direction in which lips differ
   from the skin beside them on light and dark skin and in any light.
2. **Move.** The new strip is laid onto the last one. The difference is how far
   the skin moved against the mesh, which jerks by up to a millimetre on a face
   at rest and is several off in turns and expressions. It is described by six
   numbers per lip: a cubic along the lip outward, shift and stretch sideways.
   When the average fits better up to 5 mm away, or where the landmarks moved,
   the search starts from there.
3. **Average.** Strips are averaged over up to 0.7 s, each column weighted by how
   squarely it faces the camera and how well the frame matched. The faster the
   skin moves, the less of the average is kept.
4. **Border.** On the average the border is the smooth path with the most lip
   inside and the most skin outside. The landmarks pull only weakly: they are
   millimetres off on this step. The drawn line eases toward it, 3 mm/s at rest
   and faster while the average is young.

The opening of the mouth is not on the skin. It is measured between the borders
on every frame: the darkest line while the lips are closed, else the stretch that
is dark or as gray as teeth. A tongue is as red as a lip, so the upper lip may not
grow past its height while the mouth was shut or the landmarks' inner line. Only the height of each lip is smoothed, by how fast
a whole stretch of it changes. The corners are where that line runs out near the
landmarks' corners.

| Situation | What happens |
|---|---|
| First frame, still picture | the border of that one picture; averaging starts |
| Face lost for more than 0.3 s, or time runs backwards | the same |
| Another wearer without a gap | the strips stop matching, the average is dropped within about a second |
| A side turned away | keeps its last border, moved with the mesh |

`makeup-smoke` holds this on a synthetic head, `lip-check` measures it on a
recorded one (docs/ARKIT_REPLAY_QA.md).

## Look documents

A look is one JSON object: `version` (2), `name`, `tags`, `modified` (Unix
seconds, user looks) and one object per section. `makeup_schema` is the
reference for every setting. Anything left out takes its default, and every
section's main amount defaults to 0, so a document only names what it wears.

- `<section>.on` switches a section off without touching its values. The schema
  names it in `toggle`; editors draw it as the section's switch, not as a row.
- `%` settings are stored as fractions: `0.4` is shown as 40 %.
- Colors are how the product reads on light-medium skin (`#deb7ae`). On another
  skin the renderer keeps the product, not the pixel color.
- Files are read leniently (unknown keys dropped, numbers clamped); live edits
  are checked strictly and refused with the path and the accepted range.

**Adding a built-in look:** put `<id>.json` in `models/face/arkit/`, tune it
with `makeup-replay <capture> <out> <file>.json --sheet`
(docs/ARKIT_REPLAY_QA.md), run `makeup-smoke`. Nothing else lists looks: the
build compiles the folder into the engine, for the desktop and for iOS.

**Adding a setting:** a line in `build_schema()`, a field in `Look` and its line
in `resolve()` (`look.{h,cpp}`), then the code that uses it. Editors, IPC and
validation follow the registry.

## Frame

`FrameBuilder::build` turns a face and a look into one uniform block, the
filtered mesh and a list of screen triangles; `Regions::bake` returns which mask
atlases changed. A backend runs these passes, all top row first:

| Pass | Target | Draws | Reads |
|---|---|---|---|
| tone | 1/8, RGBA16F, mips | mesh | camera |
| mean | 2 × 1, RGBA16F, kept | screen | camera, tone, the last mean |
| prep | 1/2, 2 × RGBA16F, mips | mesh | camera, mean, skin map |
| blur ×2 | 1/2, RGBA16F | screen | prep: smoothing size, edge-aware |
| wide ×2 | 1/8, RGBA16F | screen | prep level 2: ~8 mm |
| copy | full | screen | camera |
| face | full, depth less, write | mesh | all of the above, 4 mask atlases |
| liner | full, blended | `eyes` | blur, wide, mean |
| lash | full, blended, depth less-equal, no write | `lashes` | — |
| lips | full, blended | `lips` | camera, wide, mean |

Blending is premultiplied over. The mesh culls back faces. `tone` and `prep`
clear to zero.

- **Mean colors.** Every product is matched to the wearer's mean skin color and mean
  lip luma, so a step in them is a step in the whole face. `mean` averages the
  camera pixels itself: the last mips of a target whose sides are not powers of two
  are not its mean. It keeps the result from frame to frame:

  | Situation | What happens |
  |---|---|
  | First frame, still picture, time runs backwards, face away for more than 0.3 s | this picture's means |
  | The next frame | the means move toward the picture's, two thirds of the way in 0.25 s |
  | A jump of a third or more, which only a change of light makes | followed faster, at once from about twice |
  | Too little of the skin or lips in view | the last means stay; the reference skin if there are none |
  | The same frame again | unchanged |


- **Skin** splits the photo into pores and hairs, blotches, tone and large-scale
  light, and evens out only the middle two. Thin dark or light lines (loose
  hairs) are found by their curvature and left alone. Pixels both darker and
  grayer than the wearer's skin (hair, frames) take no product.
- **Pigment** mixes a sheer part that filters light with an opaque part that
  replaces the skin's color but keeps its shading. `scene_light` puts the scene's
  tint on every opaque color and shine.
- **Lips** are a quad shaped by the measured contour, so their edge does not
  depend on the mesh. The lips' own shading re-lights the product. Inside an open
  mouth the photo shows through, whatever the skin wears; the shaded inside of the
  lips is painted, teeth are not.
- **Lashes and liner** are screen-space strokes whose edges are as soft as the
  photo.

### Metal

`metal_render.mm` draws a `face_fx` entry of the live FX stack (`face_look`,
`params.face_amount`) with `metal_encode`. The passes are the ones above; copy,
face, liner, lash and lips share one render pass, so the picture is written once
and depth stays in tile memory. Resource slots: `tools/transpile_makeup.py`.

- Shaders compile and the canonical head is measured on a background thread when
  the engine starts.
- Masks are baked on the render thread when a look's placement changes, a few
  milliseconds, and travel in that frame's own command buffer. A look switch or a
  slider step is therefore complete in the frame it lands on, and a frame drawn
  twice, for the screen and for a recording, is the same pixels.
- The mesh filter runs in the face's time, not the clock's.
- Entry status: `applied`, `no_face`, `look_missing` or `pso_failed`.
- Cost: `fx_debug` → `makeup`: `cpu_ms`, `bake_ms`, `gpu_ms`, `frame_gpu_ms`
  (median over 120 frames) and each with `_p95`. `gpu_ms` runs from the first
  makeup pass to the end of the last, on GPUs that can time passes;
  `frame_gpu_ms` is the whole frame's command buffer.

## Commands (levers)

| Method | Params | Result |
|---|---|---|
| `makeup_schema` | — | `{sections:[{id,label,icon,toggle,amount,params:[…],shades:[{name,hex}]}]}` |
| `makeup_list` | — | `{looks:[{id,name,builtin,dirty,tags,swatches}]}` |
| `makeup_get` | `id` | `{id, look, revision}` |
| `makeup_patch` | `id`, `patch` (RFC 7396) | `{revision}` |
| `makeup_put` | `id`, `look` | `{revision}` |
| `makeup_revert` | `id` | `{revision}` |
| `makeup_save` | `id`, `name?` | `{id}` |
| `makeup_rename` | `id`, `name` | `{}` |
| `makeup_delete` | `id` | `{}` |
| `makeup_picture` | — | `{face, eyes, lips, cheeks}`, each `[x0, y0, x1, y1]` in 0..1 of the live frame; `{}` without a face |
| `makeup_card` | `id`, `amount?`, `size?` (256), `path` | `{queued: true}`; iOS |

`makeup_card` draws a look over the newest camera frame, crops a square around the
face and writes it to `path` as a JPEG, all off the calling thread. It ends with
the event `{type: "makeup_card", id, revision, path, ok}`. One at a time.
| `makeup_import` | `path` or `text` | `{id}` a new user look, unsaved |
| `makeup_export` | `id`, `path` | `{path}` |
| `makeup_studio` | — | everything the desktop studio shows: look, source, view, history, phone |
| `makeup_studio_set` | any of `open`, `look`, `source`, `frame`, `time`, `condition`, `playing`, `loop`, `frozen`, `zoom`, `compare`, `split`, `bare`, `solo`, `section`, `amount` | the same |
| `makeup_studio_undo`, `makeup_studio_redo` | — | the same |
| `makeup_studio_link` | `action`: `start`, `stop`, `forget`, `record_start`, `record_stop` | the same |
| `makeup_studio_snapshot` | `path`, `before_after?` | `{path, w, h}` |

Errors name the offending path and the accepted range.

## Studio Link

The phone streams its camera frames and face state to the desktop studio; the
desktop streams look edits back. Both screens show the same look on the same
live face.

**Transport.** The desktop listens on TCP `47820`; the phone connects. TLS 1.2
with a pre-shared key (`TLS_PSK_WITH_AES_128_GCM_SHA256`); no plaintext mode.
PSK identity: the 16-hex-digit pairing id. PSK: 32 random bytes. The server
listens only while the link is on; it is off until the user turns it on, and
then comes back with the studio.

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
without `verts` and `img`, plus `n` (frame number). `n` rises by one for every
frame the phone wanted to send, so a gap is a frame it dropped. While no face
is tracked `vert_len` is 0 and the header needs only `t`, `w`, `h` and `n`.
The mesh is ARKit's own: the desktop measures the eyelids itself. An `ack`
covers every frame up to its number. The phone sends the raw
camera frame, never the made-up one, and keeps at most two unacknowledged
frames in flight: it drops frames instead of building latency.

When a connection starts the desktop sends its library and its look, and that
look wins: the phone sends its own only once the wearer changes it.

Look sync: while dragging, senders coalesce to 30 Hz and send the final value.
Last writer wins; a receiver never echoes a look it received. Saved user looks
merge by id, newest `modified` (Unix seconds) wins; a deletion travels only as
`delete`.

**Limits.** `hello` 4 KiB, `look` 256 KiB, `delete` 1 KiB, frame header 64 KiB,
pictures up to 4096 px a side, JSON 32 levels deep. TLS and `hello` must finish
within 5 s. Ids are file names: no `/`, `\`, control characters or leading dot.

### Phone side (Network.framework)

These settings negotiate exactly the desktop's OpenSSL configuration:

```swift
let tls = NWProtocolTLS.Options()
let o = tls.securityProtocolOptions
sec_protocol_options_set_min_tls_protocol_version(o, .TLSv12)
sec_protocol_options_set_max_tls_protocol_version(o, .TLSv12)
// TLS_PSK_WITH_AES_128_GCM_SHA256; CipherSuite has no name for it.
sec_protocol_options_append_tls_ciphersuite(o, tls_ciphersuite_t(rawValue: 0x00A8)!)
// Key: the 32 decoded bytes. Identity: the 16 hex digits as UTF-8, no NUL.
sec_protocol_options_add_pre_shared_key(o, dispatchData(key), dispatchData(Data(id.utf8)))
let tcp = NWProtocolTCP.Options()
tcp.noDelay = true
tcp.connectionTimeout = 5
let connection = NWConnection(host: host, port: port, using: NWParameters(tls: tls, tcp: tcp))

func dispatchData(_ d: Data) -> dispatch_data_t {
    d.withUnsafeBytes { DispatchData(bytes: $0) } as dispatch_data_t
}
```

A refused handshake arrives as `.waiting`, not `.failed`, and the connection
would retry by itself: cancel it and look at the error. `.tls(-9864)` (unknown
PSK identity) means the desktop has forgotten this phone and `.tls(-9820)` (bad
MAC) that the key is another one; both need a new scan. Anything else is a
network problem worth retrying.

### Testing without a phone

```sh
link-smoke                                   # protocol, security and capture tests
link-smoke serve --assets .                  # the desktop end; prints the pairing URI
link-phone-sim '<pairing uri>' <capture_dir> # streams a capture like the phone
```
