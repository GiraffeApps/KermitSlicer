# Collaborative projects (KermitSlicer)

KermitSlicer turns a slicer session into a shared, project-based workspace for print farms: several
people open the same project, see each other's cursors and selections, and every object move or
settings change reaches everyone in real time. A project holds plates of different sizes, each with
its own printer, and each plate can be marked as printed or sent straight to its printer.

A shared project is the slicer's ordinary project (the 3MF on the plater), shared: everything that
describes the project, its plates and their printers included, lives in that file, and the server
adds only what the file cannot hold (who may open it, which plates were printed, and the live
session). Sharing the project on the plater makes it a shared project; Save on a shared project
publishes it; opening or starting another project leaves it, so another file is never published over
it.

The system has two parts:

- **kermit-server** (`kermit-server/`): a small, separately deployed Python service (FastAPI, SQLite)
  that owns accounts, projects, membership, printers, plates, the project file and the realtime
  relay. It is the only shared state; clients never talk to each other directly.
- **The slicer client** (`src/slic3r/GUI/Kermit/`): login and project dialogs, the realtime session,
  presence rendering on the 3D canvas, and the per-plate printer, printed and send controls.

## Accounts and login

A user signs in with a username and password stored on kermit-server (bcrypt hashes), or with their
PrintSphere account. PrintSphere is an OAuth 2.0 provider, and kermit-server is its confidential
client (authorization code with PKCE S256), so the PrintSphere client secret stays on the server.
Because the slicer is a desktop app, the sign-in runs through the browser and the slicer polls for
the result: the slicer asks kermit-server to start a sign-in and gets a short link and a poll
secret, opens the link in the user's browser, which goes on to PrintSphere's sign-in and consent and
returns to kermit-server's callback. The callback exchanges the code, reads the user from
PrintSphere's userinfo endpoint, creates or updates a local user linked by the PrintSphere subject
(`provider = "printsphere"`, `external_id = sub`) and shows a page telling the user to return to the
slicer. The slicer's next poll collects the kermit-server token. A started sign-in expires after 10
minutes, the link opens once, and the callback must arrive in the browser that opened it (a cookie
set by the link), so a forwarded PrintSphere link cannot sign the wrong person in. The slicer never
sees a PrintSphere password or token; it keeps only the kermit-server token (JWT, HS256, 30 day
expiry) in the app config.

## Data model

| Entity | Fields |
|---|---|
| user | id, username, display_name, color, provider, external_id |
| project | id, name, description, owner_id, file_version, created_at, updated_at |
| member | project_id, user_id, role (`owner`, `editor`, `viewer`) |
| printer | id, project_id, name, target_kind (`printer`, `model`, `type`), printer_preset, printer_model, printer_type, bed_width, bed_depth, bed_height, print_host |
| plate | id, project_id, position, name, target_kind, target_value, printer_id, bed_width, bed_depth, bed_height, printed, printed_by, printed_at |
| project file | the latest 3MF of the project, with its version |
| preset | project_id, preset_type (`print`, `filament`, `printer`), name, JSON body |

The client keeps each plate's printer in the project file (see "Printers per plate" below), not in
the server's `printer` entity or the plate's target fields. Those stay in the API for older clients.

## REST API

All paths are under `/api`; all bodies are JSON unless noted. Authenticated calls send
`Authorization: Bearer <token>`. Errors return `{"detail": "<message>"}` with a 4xx status.

| Method and path | Purpose |
|---|---|
| `GET /api/health` | liveness, `{"ok": true, "version": "..."}` |
| `GET /api/auth/providers` | `{"password": true, "printsphere": {"enabled": bool, "name": "PrintSphere"}}` |
| `POST /api/auth/register` | `{username, password, display_name?}` → `{token, user}` |
| `POST /api/auth/login` | `{username, password}` → `{token, user}` |
| `POST /api/auth/printsphere/start` | → `{login_id, poll_secret, url, expires_in}`; `url` is the link to open in the browser (404 when PrintSphere is not configured, 429 after 20 starts per address in 5 minutes) |
| `GET /api/auth/printsphere/go/{login_id}` | browser: 302 to PrintSphere's authorize page (single use) |
| `GET /api/auth/printsphere/callback` | browser: PrintSphere's redirect target (`code`, `state` or `error`); answers with an HTML page |
| `POST /api/auth/printsphere/poll` | `{login_id, poll_secret}` → 202 `{status: "pending"}`, 200 `{token, user}` once (the sign-in is then forgotten), or 410 `{detail}` when it expired or failed, with the reason |
| `GET /api/me` | current user |
| `GET /api/projects` | projects the user belongs to |
| `POST /api/projects` | `{name, description?}` → project |
| `GET /api/projects/{id}` | `{project, members, printers, plates}` |
| `PATCH /api/projects/{id}` | `{name?, description?}` (owner, editor) |
| `DELETE /api/projects/{id}` | owner only |
| `POST /api/projects/{id}/members` | `{username, role}` (owner) |
| `DELETE /api/projects/{id}/members/{user_id}` | owner, or the member leaving |
| `GET/POST /api/projects/{id}/printers` | list, add |
| `PATCH/DELETE /api/projects/{id}/printers/{pid}` | edit, remove |
| `GET/POST /api/projects/{id}/plates` | list, add |
| `PATCH/DELETE /api/projects/{id}/plates/{pid}` | edit (including `printed`), remove |
| `GET /api/projects/{id}/file` | latest 3MF (`application/octet-stream`), header `X-Kermit-File-Version` |
| `PUT /api/projects/{id}/file` | upload a new 3MF; optional header `X-Kermit-Base-Version`; → `{version}` |
| `GET /api/projects/{id}/presets` | `[{preset_type, name, updated_at}]` |
| `GET/PUT/DELETE /api/projects/{id}/presets/{type}/{name}` | one preset's JSON body |

Every mutating call also pushes a `meta` event to the project's realtime room, so open clients
update without polling.

## Realtime protocol

The client opens `GET /ws/projects/{id}?token=<jwt>` (WebSocket, `wss` behind TLS). Every frame is a
JSON object with a `type`.

Server to client:

- `welcome`: `{you: {session_id, user}, peers: [peer], file_version, seq, state}` on connect.
  `peer` is `{session_id, user, cursor, selection}`. `state` is the list of ops accepted since
  `file_version` was uploaded, which a joining client replays on top of the downloaded file.
- `peer_join` `{peer}`, `peer_leave` `{session_id}`.
- `cursor` `{session_id, pos: [x, y, z], plate}`: the peer's pointer on the build plane in world mm.
- `selection` `{session_id, objects: [index, ...]}`.
- `preview` `{session_id, file_version, objects: [{object, instances}]}`: another client's objects
  while it drags them, for live display only.
- `op` `{seq, session_id, user_id, file_version, op}`: an accepted edit from another client.
- `ack` `{client_seq, seq}` / `nack` `{client_seq, reason}` to the sender of an op.
- `meta` `{kind: "project" | "members" | "printers" | "plates" | "file" | "presets", data}`.
- `pong`.

Client to server: `hello` (optional, `{client: "KermitSlicer x.y"}`), `cursor`, `selection`,
`preview` `{objects: [{object, instances: [[16 doubles]]}]}` (at most 64 objects, each with at least
one instance; ignored from viewers), `op` `{client_seq, file_version, op}`, `ping`.

An `op` is one of:

- `{kind: "transform", object, instances: [[16 doubles, column-major]]}`
- `{kind: "config", scope: "print" | "printer" | "filament", printer?, values: {key: serialized}}`;
  `printer` is the sender's selected printer preset, and a client applies `printer` scope values only
  while it has the same printer selected, since the plates of a project can use different printers
- `{kind: "object_config", object, values: {key: serialized}}`
- `{kind: "rename", object, name}`

Objects are addressed by their index in the project's model. Index addressing stays valid because
every structural change (adding, deleting or reordering objects) is published as a new project file:
the editor uploads the 3MF, the server bumps `file_version`, clears the op log and sends
`meta {kind: "file"}`, and the other clients reload the file. The server rejects (`nack`) an op whose
`file_version` is not current, so an edit can never land on the wrong object after a reload.

Ops are last-writer-wins per object and per config key; the server orders them with `seq`. Cursor,
selection and preview frames are not persisted (a drag streams `preview` frames and ends with one
`transform` op that carries the final placement), and cursors are throttled to about 30 frames a second by
the sender and interpolated by the receiver, which keeps remote pointers smooth.

## Client behaviour

- Remote cursors are drawn as arrow pointers in each user's color with a name tag, projected from
  the shared world position onto the local camera, and eased toward each new sample so they glide
  rather than jump.
- Objects selected by others get an outline box in that user's color and a label.
- Local edits are sent as ops the moment they finish (end of a drag, a settings field commit);
  remote ops are applied without adding entries to the local undo stack.
- Structural edits upload the project file after a short debounce; other clients reload it in
  place and keep their camera.
- Each plate has a printed flag (drawn as a badge under the plate) and a send button beside the
  plate's other icons that slices that plate and uploads it to the plate's printer.

## Printers per plate

Each plate of any project, shared or not, can use its own printer (`Kermit/PlatePrinters`). A plate's
printer is a printer preset, optionally with the physical printer (and so the print host) it is sent
to. A project whose plates all use the printer selected in the sidebar stores nothing, as before;
once one plate uses another printer, every plate records its printer in the 3MF's plate metadata
(`kermit_printer_preset`, `kermit_physical_printer`). When the plates go back to a single printer the
entries are dropped again, so such projects stay plain OrcaSlicer projects.

- Making a plate the current one selects its printer in the sidebar before the plate's print is
  applied, so slicing, the preview, Slice All and sending always use the plate's printer. Each plate
  keeps its own sliced result, which stays valid across the switch when nothing else changed.
- A plate whose printer has another bed takes that bed's size on the canvas (a rectangle from the
  same corner as the selected printer's bed); plates are spaced by the largest bed, so switching
  printers does not move them.
- Each plate shows its printer on a card drawn flat just behind the bed's back-left corner,
  above the plate name and off the bed so it never covers the bed's own markings, with the photo of
  the printer model that the printer list of the setup wizard uses and a colour per printer.
  Clicking the card opens a menu of the installed printers and physical printers, which changes
  that plate alone.
- Each printer of the project has its own filament slots: the filament presets, their colours and the
  per-slot project settings (purge volumes, nozzle maps, mixed filaments). What is loaded differs per
  machine (an AMS on one, a single spool on another), so switching to a plate's printer puts that
  printer's slots in the sidebar, the way Orca's "Remember printer configuration" does for printers in
  general but kept per project. Objects keep their filament numbers and paint when the slot count
  changes, so they always read the slots of their own plate's printer. Each plate stores its printer's
  slots in the 3MF (`kermit_printer_filaments`, JSON); the selected printer's slots are also the
  project's ordinary filament settings, so other slicers open the file as before.
- The icons, number and name beside a plate keep clear of the bed model's border, which on some
  printers reaches past the printable area; the border is measured once the model loads.
- The bed-type texts and the printer's bed model are laid out for the selected printer, which is
  always the current plate's, so a plate with a bed of a different size never shows them. Picking a printer in the sidebar asks whether it
  is for the current plate or for every plate; a printer picked elsewhere (the printer settings tab)
  applies to the current plate.
- Selecting a plate's printer is not an edit of the printer's settings: the session takes the new
  presets as its baseline instead of sending them. While every plate uses the selected printer, the
  selected printer is part of the project's structure, so changing it publishes the file and everyone
  follows; with a printer per plate, only changing a plate's printer does.
- A plate whose printer is not installed keeps its printer and its size from the selected printer's
  bed, and the person is told which printer to add.
