# ARKit makeup QA — capture, replay, gates

How to judge and tune a makeup look (docs/MAKEUP.md) on a real face without
touching the phone for every iteration.

## 1. Capture (on the phone)

Record screen, front camera:

- **Guided capture** — triple-tap the preview. After a 3 s countdown a
  prompt card walks through twelve conditions: `lens`, `screen`, `down`,
  `chin_down`, `half`, `squint`, `closed`, `blink`, `turn_left`,
  `turn_right`, `smile`, `talk`. The card sits where the step wants the eyes
  (top for the lens, bottom edge for `down`), and a strong buzz starts each
  step — it tells closed eyes to open. Each step is a 1 s lead-in for
  reading, then a 2–3.5 s hold: ~43 s, ~1,300 frames at 30 fps, ~500 MB, as
  `arkit_capture_<unix-ts>/`. Triple-tap again (or Stop) ends it early and
  keeps what was recorded.
- **Flag** — the flag button in the top bar (while a makeup look is live)
  saves the last 3 s at 20 fps as `arkit_flag_<unix-ts>/`. It buffers the
  raw camera images and converts them exactly as the live frames, so a
  moment that looked wrong replays exactly. Long-press it for the face
  overlay.

Both write `fNNNN.jpg`, the exact portrait BGRA frame the engine received
for each recorded ARFrame, and `frames.jsonl`, one ARFrame per line: `t`,
`w`, `h`, `verts` (1220×3, anchor space, m), `model` / `view` / `proj` /
`eye_l` / `eye_r` (column-major 4×4), `blend` (52, MediaPipe order),
`exposure` {`duration`, `offset`}, `light` {`dir`, `intensity`, `ambient`,
`kelvin`, `sh`}, `img` (absent when the phone skipped an encode under load),
`eyes_ms` (the phone's eyelid measurement time on that frame, present while
a look was live — capture with a look on to record it); guided captures add
`cond` (the step) and `settled` (false during its lead-in). A hint reports
the saved directory. Both tools print the phone's measurement cost
(`phone: … median, p95`) next to their own.

## 2. Pull it (phone on the Mac's USB/Wi-Fi, no unlock needed)

```sh
ssh macbookpro.local 'xcrun devicectl device info files \
  --device 00008140-0008641C1E90801C --domain-type appDataContainer \
  --domain-identifier xyz.epsilver.popmakerstudio --subdirectory Documents' | grep arkit_
ssh macbookpro.local 'xcrun devicectl device copy from \
  --device 00008140-0008641C1E90801C --domain-type appDataContainer \
  --domain-identifier xyz.epsilver.popmakerstudio \
  --source Documents/<fixture> --destination ~/arkit_fixtures/<fixture>'
```

Keep fixtures out of `/tmp` (wiped on reboot); Linux tools expect them in
`~/arkit_fixtures`. They show a real face: never commit or upload them.

## 3. Replay

On Linux, with the desktop renderer on the real GPU and no window:

```sh
ninja -C build makeup-replay
./build/makeup-replay ~/arkit_fixtures/<fixture> /tmp/rev egirl
./build/makeup-replay ~/arkit_fixtures/<fixture> /tmp/rev everyday,my_look.json --sheet --crop eyes
./build/makeup-replay ~/arkit_fixtures/<fixture> /tmp/rev soft_glam --mp4 --time
```

A look is an id or a JSON file; several, separated by commas, are drawn on the
same frames. Editing the file and running again needs no rebuild.

| Option | |
|---|---|
| `--every N` | every Nth frame (default 15) plus each guided step's middle frame and the strongest blink, open jaw, smile and head turn |
| `--frames 45,120` | exactly these, by the number in `fNNNN.jpg` |
| `--amount X` | 0–2, 1 = as designed |
| `--raw` | also `fNNNN_raw.png`, untouched |
| `--sheet` | one image: a row per frame, bare face first, then each look |
| `--crop PART` | `eyes`, `lips`, `cheeks`, `jaw`, `forehead` or `face`, enlarged by `--zoom` (2) |
| `--split X` | bare face left of X (0–1) |
| `--solo SECTION` | only one section of the look, e.g. `blush` |
| `--overlay` | UV checker, lash lines and lip contour instead of makeup |
| `--mp4` | the whole capture as video, bare face beside the first look |
| `--skin X` | darken (−1) or lighten (1) the wearer's skin; a rough test of a look on other complexions |
| `--time` | GPU and CPU time per frame |
| `--steady` | no images: does the makeup change color while the skin does not (below) |

Frames are always reached through the ten before them, so the temporal filters
are in the state the live app would have.

`--steady` draws every frame of the capture, each look and its base alone, and
compares colors from one frame to the next:

```sh
./build/makeup-replay ~/arkit_fixtures/<fixture> /tmp/rev goth,soft_glam --steady --verbose
```

Thirteen patches of skin, both lips and the skin as a whole are averaged in the
bare and in the made-up picture. Between two frames the made-up color may change
0.5 of 255 levels more than the bare one (lips 1, lipstick deepens their own
shading). The limit is 2.5 (lips 4) where the light on the face really changes:
the bare skin moves by more than 2 levels, or the head turns more than 2°; for
the lips also when the mouth moves. The table counts both kinds of pairs and
names the worst; `--verbose` lists every fault. It fails when there is one.

On the Mac, `arkit-native-replay` renders through the whole engine and Metal,
with the same looks, frame numbers and file names (`--amount`, `--every`,
`--frames`, `--raw`, `--overlay`, `--time`):

```sh
scripts/build_mac.sh        # headless engine (= the iOS configuration) + gates in build-mac/
export PMS_ASSET_ROOT=$HOME/dev/pms-ios/Engine/EngineAssets
export PMS_SHADER_DIR=$HOME/dev/pms-ios/Shaders/msl
./build-mac/arkit-native-replay ~/arkit_fixtures/<fixture> /tmp/rev egirl --raw --lids
```

`--lids` draws the measured lids (green upper, cyan lower), so a wrong eye is
visibly a wrong measurement (lines off the lids) or wrong rendering (lines
right, makeup off them).

`tools/makeup_parity.py` draws the same frames with OpenGL here and Metal on the
Mac, compares them pixel by pixel and fails outside its limits (listed in
`--help`). Run it after changing a shader, a pass or a backend.

```sh
tools/makeup_parity.py /tmp/parity --ssh "ssh macbookpro.local" --mac-dir '~/dev/pop-maker-studio'
```

`lip-check` puts numbers on the lips, without a GPU:

```sh
ninja -C build lip-check
./build/lip-check ~/arkit_fixtures/<fixture> --verbose
./build/lip-check ~/arkit_fixtures/<fixture> --marked border.json --skin -1
```

Every point of the border drawn on one frame is carried to the next by the skin
under it, by its own optical flow, and its distance to the border drawn there is
reported for frames at rest (no part of the mouth moves 3 px) and in motion. At
1080×1440 a face at rest stays within 0.3 px median and 1 px p95. `--marked`
compares with borders marked by hand, `{"187": [[445, 862], …]}` in frame px;
keep those files with the fixture. `--skin` and `--light` change the picture
before it is measured.

The eyelid measurement alone runs anywhere, no GPU (Linux: `build/`):

```sh
./build/arkit-eyes-check ~/arkit_fixtures/<fixture> /tmp/eyes --every 15
```

It writes `fNNNN_eyes.png` overlays (ARKit's rims yellow, detected lids
green/cyan, corrected rims magenta) and `eyes.jsonl`, and for a guided
capture a table over each condition's settled frames: frames, how many were
measured, the per-eye weight (trust: how squarely the eye faces the camera),
the mean rim correction per eye (mm), the p95 of the largest per-vertex
correction, and the frame its overlay shows.

## 4. Iterate

- A look: edit its JSON (`makeup_schema` lists every setting) and replay.
- Placement: `src/makeup/regions.cpp`, in millimetres on the canonical head.
- Geometry and light: `src/makeup/frame.cpp`. Color: `shaders/makeup/`.

## 5. What to look for

- **Placement**: liner and lash roots sit on the real upper lash line — also
  with lowered lids / gaze down, where ARKit's rim rides onto the lid (no
  bare lid between ink and eye) — and the liner flows into the wing as one
  stroke; the fringe moves with the lid and never hooks up the lid. Check
  every condition's frame: half-closed (the liner stays on the lid seam),
  closed (one clean fringe along the seam, no forked liner, the short lower
  lashes below the seam, nothing on the closed lid), squint, chin down, both
  head turns; open eyes keep the lower lashes on the real lower lid, never
  over the eyeball. Lipstick follows the
  wearer's real lip edge
  (plus the look's overline, smooth, no JPEG-block steps) and never paints
  teeth, tongue or the skin around a small mouth; blush sits on the apples;
  brows untouched.
- **Skin**: pores, freckles and loose hairs survive smoothing; no edge where the
  mesh ends at the jaw or forehead; eyes, brows and lips are never smoothed.
- **Light**: gloss is broken up by the lips' texture, never a stripe along the
  mouth seam; highlighter builds on shine that is already there; shimmer glints
  with head motion and holds still between frames; no product color looks cut
  out of another photo's light.
- **Other wearers**: `--skin -1` and `--skin 1` keep every product visible and
  none of them chalky.
- **Hard frames**: yaw (no pigment past the silhouette), smile (lips and
  blush stretch with the skin), blink.

## 6. Gates (before pushing engine or look changes)

Linux: `ninja -C build engine-smoke makeup-smoke`, then run both. `makeup-smoke`
covers documents, the library, the levers, masks and rendering on a synthetic
head: no pigment outside the face, no change of color while the head drifts, new
light settles, a blink moves the eye makeup and not the lips, the lip border
stays on the skin while the mesh jerks, an empty look changes nothing, GL state
restored.
`tools/transpile_makeup.py --check` compiles the shaders as SPIR-V and says when
the Metal ones are out of date.

Mac: `scripts/build_mac.sh --run` — `engine-smoke`, then
`arkit-native-replay synth` (every built-in look on the canonical head: pigment
only inside the face, blink moves the eye makeup and not the lips, yaw keeps it
attached, switching looks and redrawing a frame give identical pixels, the
makeup commands, `face_overlay`, a missing look reports `look_missing`; prints
the cost of switching and dragging), then `metal-render-test`. Then
`tools/makeup_parity.py`, then the iOS device build. Ship engine →
`origin/dev`, pms-ios → `origin/main`; looks and makeup shaders are inside the
engine library.
