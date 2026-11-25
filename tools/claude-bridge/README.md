# The coding tool's bridge kit

For trying things in SpatiWorld through its bridge (Preferences > SpatiWorld: "Let a coding tool on this
computer work on my objects' scripts"; the viewer's side is `indra/newview/spatiworldbridge.cpp`). Nothing here
is anyone's creation: creations are kept outside this project.

- `swbridge CMD key=json ...` -- one request to the bridge's socket, the answer printed. A value that is not
  JSON is sent as a string; a string with spaces needs JSON quotes: `name=\"a b\"`.
- `slanim.py SPEC.json OUT.anim` -- writes a Second Life .anim from joint rotations in degrees.
- `anims/` -- test animations, played on your own avatar only (`local_anim file=... [at=SECONDS] [stop=true]`;
  `at` holds it still at that moment, without it the animation plays):
  - `rest-pose` (everything at rest, arms out), `poses/` (hard poses for measuring a garment on a body:
    seated, crouched, kneeling, splits, a kick, a bend, an arch with a twist, a neutral stand),
  - `bob` (the body bobbing up and down, the chest held still: keeps a body's breast physics moving),
    `bounce` (the body bouncing and turning), `wave` (slanim's first test).

What the garment tools use most: `fit` (a worn rigged mesh measured against the body; `joints=[...]`: also
posed as if wholly on each joint), `probe` (where something worn hangs to, in a garment's file space),
`local_mesh`, `local_texture`, `local_anim`, `snapshot`, `upload` (opens the window; the owner presses Upload).
