# ARKit makeup QA — capture, replay, gates

How to judge and tune an ARKit makeup look (architecture: pms-ios
`docs/ARKIT_NATIVE_PLAN.md`) on a real face without touching the phone for
every iteration. Everything below runs from the Linux box via
`ssh macbookpro.local` except the capture itself.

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

## 2. Pull it to the Mac (phone on USB/Wi-Fi, no unlock needed)

```sh
ssh macbookpro.local 'xcrun devicectl device info files \
  --device 00008140-0008641C1E90801C --domain-type appDataContainer \
  --domain-identifier xyz.epsilver.popmakerstudio --subdirectory Documents' | grep arkit_
ssh macbookpro.local 'xcrun devicectl device copy from \
  --device 00008140-0008641C1E90801C --domain-type appDataContainer \
  --domain-identifier xyz.epsilver.popmakerstudio \
  --source Documents/<fixture> --destination ~/arkit_fixtures/<fixture>'
```

Keep fixtures out of `/tmp` (wiped on reboot).

## 3. Replay

```sh
cd ~/dev/pop-maker-studio
scripts/build_mac.sh        # headless engine (= the iOS configuration) + gates in build-mac/
export PMS_ASSET_ROOT=$HOME/dev/pms-ios/Engine/EngineAssets
export PMS_SHADER_DIR=$HOME/dev/pms-ios/Shaders/msl
mkdir -p /tmp/rev
./build-mac/arkit-native-replay ~/arkit_fixtures/<fixture> /tmp/rev egirl 1.0 --raw --lids
```

Every recorded frame renders (the vertex filter runs in time) and has its
eyelids measured, as the phone does while a look is live. PNGs are written
for every 15th frame (`--every N`), the max-blink, max-jaw-open, max-smile
and max-yaw frames, and in a guided capture each condition's middle settled
frame (printed as `conditions: lens f0045 …`); `--frames i,j` picks exact
frames.
`--raw` adds the untouched frame as `fNNNN_raw.png` for before/after review;
`--lids` draws the measured lids (green upper, cyan lower), so a wrong eye
is visibly a wrong measurement (lines off the lids) or wrong rendering
(lines right, makeup off them). The tool fails if the look does not report
`applied` on a picked frame.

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

- Colors, amounts, liner/lash shape: edit the look JSON in pms-ios
  `Engine/EngineAssets/models/face/arkit/<id>.json` and re-run the replay —
  no rebuild.
- Mask geometry (blush/shadow placement, lip region, freckles, highlights):
  `tools/gen_arkit_makeup.py --assets <pms-ios>/Engine/EngineAssets`
  (numpy + Pillow; runs on Linux), then replay.
- Renderer: `src/arkit_makeup.mm`; `ninja -C build-mac arkit-native-replay`.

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
- **Skin**: pores and shading visible through blush and smoothing; no seam
  at the mesh edge; eyes, brows and lips are never smoothed.
- **Light**: lip gloss is broken up by the lips' texture (no white sticker),
  never a stripe along the mouth seam; the nose tip catches the shine.
- **Hard frames**: yaw (no pigment past the silhouette), smile (lips and
  blush stretch with the skin), blink.

## 6. Gates (before pushing engine or look changes)

Linux: `cmake --build build --target engine-smoke && ./build/engine-smoke`.

Mac: `scripts/build_mac.sh --run` — `engine-smoke`, then
`arkit-native-replay synth` (E-Girl on the canonical head: pigment only
inside the face, blink moves the eye makeup and not the lips, yaw keeps it
attached, `face_overlay` renders, an unknown look reports `look_missing`),
then `metal-render-test`. Then the iOS device build. Ship engine →
`origin/dev`, pms-ios (incl. `Engine/EngineAssets/models/face/arkit/`) →
`origin/main`.
