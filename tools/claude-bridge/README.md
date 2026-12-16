# The coding tool's bridge kit

For trying things in SpatiWorld through its bridge (Preferences > SpatiWorld: "Let a coding tool on this
computer work on my objects' scripts"; the viewer's side is `indra/newview/spatiworldbridge.cpp`). Nothing here
is anyone's creation: creations are kept outside this project.

- `swbridge CMD key=json ...` -- one request to the bridge (its socket, or a viewer on another computer: below), the answer printed. A value that is not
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

## From another machine

The bridge is a Unix socket only the user who runs the viewer can open
(`$XDG_RUNTIME_DIR/spatiworld/bridge.sock`). The viewer can also answer on a TCP port: its network door. It is
shut unless you open it, and everything about it is a setting of the viewer (Advanced > Show Debug Settings, or
`user_settings/settings.xml` in the viewer's settings folder, `~/.spatiworld_x64`); nothing of any one network
is written into the program.

| Setting | Default | What it is |
|---|---|---|
| `SpatiWorldBridgeTcpPort` | `0` (shut) | The port. With only this set the door is on the loopback address: for tools on the same computer. |
| `SpatiWorldBridgeTcpListen` | `127.0.0.1` | This computer's addresses to listen on, separated by commas: an address (`192.0.2.10`), or a range (`100.64.0.0/10`, Tailscale's) for every address this computer has in it. |
| `SpatiWorldBridgeTcpCallers` | `127.0.0.0/8` | Where a caller may come from: addresses or ranges (`192.0.2.0/24`). Anyone else is dropped unheard. |
| `SpatiWorldBridgeTcpToken` | empty | The token every caller must give. Whenever the door listens on anything but loopback one is always asked: if this is empty then, the viewer makes one at random (64 hex digits), writes it here, and you read it from the debug settings or the settings file. Set with loopback only, it is asked there too. |

An example, for a viewer reached over a private network at `viewer.example.ts.net` (`192.0.2.10`):
`SpatiWorldBridgeTcpPort` 4000, `SpatiWorldBridgeTcpListen` `127.0.0.1, 192.0.2.10`, `SpatiWorldBridgeTcpCallers`
`127.0.0.0/8, 192.0.2.0/24`. A change to any of the four is taken at once. The bridge answers once someone is
logged in; before that the port is shut. The token is all that stands between that network and your objects and
L$: keep it as you would a password, and empty the setting to have a new one made.

- **HTTP**: one request per connection, the answer is the response body; the token goes in an `Authorization` header.
  `curl -s -H 'Authorization: Bearer TOKEN' -H 'Content-Type: application/json' -d '{"id":1,"cmd":"upload","file":"/path/X.glb","calculate":true}' http://viewer.example.ts.net:4000/`
  The type must be `application/json` and there must be no `Origin` header (a web page cannot speak here);
  anything but POST is refused, and a wrong or missing token is answered 401. Some commands take minutes
  (`fit`, `upload calculate=true`): give curl `-m 300`.
- **Lines**: connect to the port and speak as on the socket, one JSON object a line, answers matched by `"id"`,
  as many requests as you like on one connection. The first line must carry the token: `{"token": "TOKEN"}` alone
  (answered `{"ok":true}`), or a `"token"` key in the first request. Without it the connection is told so and shut.
  `printf '%s\n' '{"token":"TOKEN"}' '{"id":1,"cmd":"shape"}' | nc -q 300 viewer.example.ts.net 4000`
- **`swbridge`** from another computer: put `{"host": "viewer.example.ts.net", "port": 4000, "token": "TOKEN"}` in
  `~/.config/spatiworld/bridge.json` (`chmod 600`); without that file it speaks to the socket.

A request is `{"id": N, "cmd": "NAME", ...the command's own keys}`; what `swbridge CMD key=value` sends is the
same object. **Every file a command names is opened by the viewer, so it is a path on the viewer's machine**,
not on the caller's: copy the file there first (`scp`), or use a folder both see.

The same care holds from any machine: an account may be private, so no `snapshot`, `dump_ui` or anything that
tells names unless its user says so, and `upload press=true` spends L$ -- only on the user's word.

## Uploading a model

`upload file=HIGH.glb` (or .dae) opens the viewer's model upload window on the file, as before. With any of these
the window is also filled, one step after another, as the owner would fill it:
- `lods=["X_LOD2.glb","X_LOD1.glb","X_LOD0.glb"]` -- Medium, Low and Lowest, each loaded from its file as a LOD
  tab's "Load from file" does, once the high LOD is in (up to three, in that order);
- `skin=true` -- "Include skin weights" (fails if the model has none); joint positions stay off;
- `physics=lowest|low|medium|high|cube|hexagon|box` -- the Physics tab's shape (a worn piece needs only a cheap one);
- `calculate=true` -- presses "Calculate weights & fee" and waits for the region's answer.

The reply has `fee` (L$), `land_impact`, `streaming_cost`, `physics_cost`, `server_cost`, `upload_allowed`,
`no_model_errors`, `errors` (the log's error and warning lines) and `log` (the window's whole log). Nothing is paid.

`upload press=true fee=N` -- a call of its own, later, sent only once the owner has said yes to that price: presses
Upload on the window as it stands. It fails unless a fee has been calculated for the window as it stands (any change
clears it) and N is that fee, and unless the window itself allows Upload. Answered when the window closes on
success (`uploaded`), or with the log when it fails. Never sent in a test: it costs L$.

## Hair and other unrigged things under a garment

`fit prim=ID unrigged=true` -- measures against what is worn unrigged as well (hair made of prims under a raised
hood), its faces where they are drawn at that moment. `fit` looks at rigged mesh alone otherwise. Such a body is
marked `unrigged` in the reply, and has no weights to give; `skip` and `only` work on it as on the others.

## The skin's weights under a garment

`fit prim=ID weights=true [dry=true] [reach=0.06] [skip=[ids]] [only=[ids]] [classic=true]` -- besides what
`fit` says, the body's own bone weights at each of the garment's points, so the garment can be weighted as the
skin under it is. For each point (where it is now, before any push) the nearest skin within `reach` is found
among the same bodies `fit` measures against (alpha-0 faces left out, `skip`/`only` as given), and the weights of
that triangle's three corners are mixed by where on it the nearest skin point lies. Each corner's weights are
decoded as the viewer's skinning decodes them (joint = the whole part, weight = the rest, normalised), the joints
named from that body's own joint list.

In the reply, in the order of `at` (which is given with `weights=true` even when `dry`):
- `skin_joints` -- the joint names the entries use;
- `skin` -- one entry per point: up to 8 `[joint index into skin_joints, weight]`, largest first, summing to 1;
  empty where no skin is within reach, or where the nearest is the classic body (it carries no mesh weights);
- `skin_d` -- the signed distance to that skin point (below zero: inside it; null: none in reach);
- `skin_body` -- which of `bodies` it is, -1 for none or the classic body.

Only values at the garment's own points come out: there is no command or option that lists a body's vertices,
triangles or weights.

## The shape you wear

For measuring a garment on several bodies. Everything goes the way the appearance editor does it (its sliders,
its Save, Save As and Undo Changes), on the shape worn now.

- `shape [names=[...]]` -- the worn shape's sliders: `sliders` is a list of `id`, `name` (the viewer's own,
  e.g. `breast size`), `label` (as the editor shows it, `Breast Size`), `tab` (body, head, eyes, ears, nose, mouth, chin, torso, legs), `value` (where the
  slider stands, 0 to 100, as the editor shows it) and `weight`, `min`, `max` (what the shape keeps). Also
  `item` (the shape's inventory id: keep it to wear the shape again), `modifiable`, `copyable`, `unsaved`.
  Only the sliders the editor shows for a body of the avatar's sex. Nothing else of the avatar is told.
- `shape_set sliders={"Breast Size":70,"37":55} [weights=true] [save=true | save_as=NAME [folder=...]]` --
  moves sliders, by id, or by name or label whatever the capitals, to a place from 0 to 100 (`weights=true`: to a weight between min and
  max). All are checked before any is moved. Seen at once in this viewer, and `fit` measures against it.
  Not saved, the avatar stays "being edited", as with the editor open: nobody else sees the change, and what
  the avatar looks like is not sent on until `shape_save` or `shape_revert`. So end with one of them.
- `shape_save [as=NAME [folder=...]]` -- saves what was moved into the worn shape, or as a new shape that is
  then the one worn (in the old one's folder, or moved to `folder`). Replies the worn `item` (and `was`).
- `shape_revert` -- the sliders back where the shape was last saved.
- `shape_wear item=ID-or-PATH` -- wears a shape from the inventory in place of the worn one. Sliders moved
  and not saved are dropped (`dropped_unsaved`).
- `shape_new name=NAME [folder=...]` -- a new shape, the viewer's default one, made and worn: for when the
  worn shape cannot be modified or copied.

Four test bodies from the one worn: `shape` (keep `item`), then for each `shape_set sliders={...}
save_as="test slim" folder="Body Parts/test shapes"`; afterwards `shape_wear item=...` each in turn, and at the
end the first `item` again.

## The inventory

A folder or an item is said by its id, or by its path from the top of the inventory: `Clothing/Summer/blue
dress` (`/` alone is the top; capitals matter only when two names differ by them; of a folder of the inventory's own
and a folder of yours with the same name, the name means the inventory's own; otherwise two things of one name,
or one with a `/` in its name, are said by id). Replies carry `item` or `folder` (ids) and `path`.

- `inv_list folder=... [depth=1..4]` -- what is in a folder: `folders` and `items`, each item with `name`,
  `type` (shape, skin, shirt, alpha..., object, texture, notecard...), `worn`, `link_to` and `may` (c, m, t:
  what you may do with it: copy, modify, transfer). At most 2000 entries (`more` says it was cut short).
- `inv_find folder=... name=TEXT [exact=true] [type=shape|object|folder|...]` -- what in a folder, and in all
  inside it, has TEXT in its name. At most 200.
- `inv_mkdir folder=... name=NAME` -- a new folder in a folder (one of that name already there is answered
  instead, `was_there`).
- `inv_copy item=... to=FOLDER [name=NEW NAME]` -- a copy of an item (not of a folder, nor of a link).
- `inv_move item=... to=FOLDER` -- an item or a folder moved. To the Trash is how something is thrown away
  (nothing is ever purged from here); what is worn is taken off first.
- `inv_rename item=... name=NEW NAME` -- an item or a folder renamed.
- `inv_wear item=... [replace=true]` -- wears clothing, a body part or an object (added to what is worn
  unless `replace`; a body part always replaces). An object's reply has `object`, its id in the world.
- `inv_takeoff item=...` -- takes clothing or an object off.

What these never do, because an account may be private: a listing or a search is of the folder it is told and
never of the whole inventory (the top is listed one deep only, and never searched); calling cards, which are
named after other people, are left out of both; nothing says whose inventory it is, who made a thing or who
had it before.
