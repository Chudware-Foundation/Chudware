# GUI workspaces

The tabbed workspaces and auxiliary panels around the modeling view. General GUI structure is
in [gui-architecture.md](gui-architecture.md); visual rules (`ui::kit`, colors, metrics) are
in [gui-theme-layout.md](gui-theme-layout.md).

`AppState::Workspace` (`host/src/core/app_state.h`) has ten values (Model, Drawing, Simulate,
Electronics, Manufacture, PLM, PartsLibrary, AI, ReverseEng, Firmware) and is append-only
because the status bar indexes by value. Each workspace is drawn from the frame loop in
`host/src/app.cpp`. `CHUDWARE_SHOT=workspaces` cycles the first eight; ReverseEng and Firmware
have their own scenarios.

## File map

| Workspace | Files | Notes |
|---|---|---|
| Parts Library | `host/src/ui/parts/` | Local parametric standards sort first; live CAD search results show file and license. Saved parts (link and/or CAD file, `parts_saved.cpp`) never contact the vendor. Data: `contracts/parts.md` |
| Assembly | `host/src/ui/asm_panels.cpp/.h` | Mates, component insertion, BOM, exploded view |
| CAM | `host/src/ui/cam/cam_panel.cpp/.h`, `cam_mirror.cpp/.h` | Explorer / Job Manager / NC Output rail; all previews render in the native viewport |
| ECAD | `host/src/ui/ecad/` | KiCad project hub with read-only schematic/PCB preview; edit in desktop KiCad, schemas in `contracts/ecad/` |
| PLM | `host/src/ui/plm/`, `host/src/ui/file_explorer.cpp` | Versioning, releases, document control (`contracts/plm.md`); the left column's Changes tab and Explorer change dots surface vault status |
| Reverse Engineering | `host/src/ui/reveng/` | Gaussian reconstruction plus the measured-CAD wizard (`contracts/reveng.md`) |
| AI / Activity | `host/src/ui/ai/`, `host/src/ui/copilot/` | Sessions, chat (main or one sub-agent's) and the session overview; events per `contracts/agent_events.md` |
| Drawing | `host/src/ui/drawing_panel.cpp/.h` | Renders only the core-compiled drawing contract (sheet frame, views, annotations) with ISO 128 paper-space weights; never host-drawn borders or title blocks. PDF/SVG/DXF export |
| Simulation | `host/src/ui/sim_manager.cpp/.h`, `host/src/ui/sim/` | Study JSON, CRUD, command routing, forms, run dispatch, results, viewport picks |
| Piping / Hydraulics | `host/src/ui/piping_panel.cpp`, `host/src/ui/hydraulic_panel.cpp`, `host/src/ui/sim/` | Simulate-only tabs; commands route through `SimManager::handleCommand` |
| Firmware | `host/src/ui/firmware/fw_workspace.cpp/.h` | Sources, build console, Emulate scenario editor, UART/GPIO viewer |
| Manufacture | `host/src/ui/manufacture/` | Devices, runs, approvals, attention; capability-truth chips and gate reports |

## Shared rules

The Explorer tree reserves a lane for its scrollbar so file rows and revision badges do not
overlap the drag target. The left-pane tabs are Explorer, Feature Manager and Changes (the
working folder's uncheckpointed vault changes grouped by kind, preview cards, and the checkpoint
composer; the tab carries the last scan's count); the project graph remains available in the PLM
workspace. Explorer rows mark an uncheckpointed change with a tone dot (the tooltip names it), and
the tiles breadcrumb ends in a Back button (also Backspace and the mouse Back button). Opening a part or assembly from the Explorer
switches the pane to its Feature Manager once the tab is active; tab bodies slide/fade in over
`anim::kBase` (`layout.cpp`, an alpha pass over that frame's body vertices only while it runs).

Workspace home (`workspace_home.cpp`): having no document open is a normal state. The app starts
in it (nothing is created at launch) and returns to it when the last tab closes. In Model the left
and Copilot columns widen (`workspaceHomeBlend`, user widths restored after), the Explorer shows
tiles, and the viewport draws no datums or triad: it is frosted behind a card with the agent's
status, any open in flight, and New Part / New Assembly / Open. A document becoming active returns
the pane to the Feature Manager. In every workspace the origin datums need a document, and
`commandAvailability` disables the modelling commands with "Open or create a part first."

Assembly Feature Manager order: document header (folds only when the assembly has equations),
Mates, Components, Reference. Material and the Add Folder control are part-only. The Mates section
starts with Add Mate (the ribbon's Mate form); each mate row has suppress and delete buttons, and
right-clicking the section header offers Suppress All and Unsuppress All. These buttons wait while a
rebuild is in flight, because a second edit would carry a stale revision.

- Per-document state lives on `AppState::DocTab`; global state on `AppState`.
- Panels render from `AppState`; engine data arrives through the per-frame drain in
  `host/src/core/engine_events.cpp`.
- Workspace kits (`ui::reveng::kit`, `plm_hub.h`, `parts_widgets.h`) are thin wrappers over
  `ui::kit`; panels use them and size from `ui::metrics` density tokens.
- During an agent run every call that stays on the agent lane returns `worker_lane_busy`; the
  session-free provider/model discovery, sign-in/out and key calls, `ai_roles_*`,
  `subscription_*` and `skills_*` do not — hostd serves them from a separate service worker
  (`contracts/worker_rpc.md`, "Service lane"), so they work live during a run. The UI still
  detects a refusal with `core::workerLaneBusy` and phrases it via `ui::userFacingRpcError`;
  raw worker/lane/RPC text is never shown. A busy lane (a run, or an interactive sign-in
  holding the service worker) is a wait, never a failure: callers keep what they last showed,
  set no error state and ask again at their normal cadence (see `core::workerMethodAbsent`
  for the strict absent-method test that latched polls must use).
- Optional-backend absence keeps setup editable and blocks Run with an explanation; physics is
  never substituted.

## Ribbon and sketch editing

The ribbon measures each group against the available width at the current UI scale. Labeled
rows give way to icon rows and then a single overflow menu. Keep the measurement and drawing
paths on the same column widths, including split-button arrows. Use `CHUDWARE_SHOT=ribbon`
and `CHUDWARE_TAB` to inspect an individual tab, or `CHUDWARE_SHOT=sketch` for an active edit.

Groups shrink from the right, so the least used group of a tab goes last (`kTabGroupOrder`). On the
Sketch tab, Modify and Relations keep their labels until every other group is down to icons. The
last choice of each split button and the hidden optional tabs (`kOptionalTabs`) are saved under
`view_prefs` in `config.json`. `CHUDWARE_SHOT=ribbon_choices` checks both with real clicks.

**Add Relations** works before or after picking entities. Ctrl-click changes the selection
while the panel stays open. **Display/Delete** manages existing relations. Both open in the left
column. When space permits, the ribbon also offers shortcuts for valid relations; when it does not,
selecting entities shows them in the left column until the offer is closed.

## Left column

The tabs are Explorer, Feature Manager, Configurations and Changes. The Feature Manager tab shows,
in this order, an open feature form, the last opened tool (`kLeftTools` in `layout.cpp`: Add
Relations, Display/Delete Relations, Measure, Equations) or the feature tree. A covered tool waits
and comes back. A tool's window code returns early while `leftToolDocked()` is true and floats
otherwise: with the column hidden, in a workspace without the Feature Manager, or when it is opened
during a form. Equations can also be popped out; `view_prefs.equations_float` remembers it.
`CHUDWARE_SHOT=left_column` checks all of this with real clicks.

## AI / Activity and Copilot chat

- The AI page has three columns: the sessions, the chat, and the session overview (the open
  document, what the session is doing, its plan, sub-agents, files, usage and checkpoints; a
  section with nothing to show is not drawn). A medium window shows the first and last in turns
  beside the chat, a narrow one shows one of the three. The Electronics workspace uses the chat
  composer for circuit design.
- Opening a document never leaves the AI page: every opener goes through `showDocWorkspace`
  (`core/doc_tabs.cpp`), and the overview previews it (`ai/doc_preview.cpp`). Only a deliberate
  step leaves, such as "Open in workspace" or a workspace tab.
- Choosing a sub-agent in the overview puts its chat in the chat column (`ai/subagents.cpp`),
  under a banner that names it and its session and leads back. A running sub-agent gets the
  message itself (`agent_steer` with `subagent_id`, or `subagent_steer` for a managed one); for a
  finished one the main agent passes it on. Its chat is read from the agent runtime's own journal
  beside the session file (`ai/omp_transcript.h`), off the UI thread, and never written to.
- `CHUDWARE_SHOT=ai_page` checks all of this with real clicks.

- `ai_workspace.cpp` draws the shell; `agent_dag.cpp` owns per-conversation traces (an agent
  tree plus each agent's step timeline, capped at 2000 steps). `subagents.cpp` merges the
  trace's sub-agents with the registry's and with the chats kept from earlier turns.
- Sessions scope to the active project (`convProjectDir(st)`), whose
  authority is `AppState::workspaceDir`. Usage the backend does not report is labelled
  "Not reported", never estimated.
- `conversations.cpp::bindActiveConversationProject` restamps a conversation's project on each
  turn. Chat autosave uses immutable snapshots and one ordered, coalescing writer; index
  publication follows transcript durability.
- Pasted images insert `[Image #N]` at the caret; sent images render at their reference
  positions. Tool-returned images render at the tool's completion position in the chat.
- Tool rows nest under whoever made them (`activity_timeline.cpp`, `NestIndex`): a call
  bridged from an Eval goes under that Eval's row, any other sub-agent call under the sub-agent's
  `subrun:<id>` card; owned rows are not drawn at top level. The owner shows "N calls · M failed ·
  last <tool>" and, opened, its 50 latest calls (indented, drawn like top-level rows) under an
  "N earlier calls" line. The index is rebuilt only when a call or card row changes, never per
  frame or per row; copy/export still lists every row.
- Magic keywords are matched only by `ui/copilot/magic_keywords.h` (standalone prose, never in
  code spans); OMP applies their meaning, the GUI only presents them.
- Composer spell check and completion: word logic is GL-free in `ui/copilot/spell_check.*`
  (code spans, paths, identifiers and ALLCAPS are never checked); `composer_spell.cpp` draws
  the squiggles, the ghost completion (Tab accepts) and the right-click correction menu.
  Word lists live in `assets/dict/`: `en_US.txt` is generated by
  `scripts/build_spell_dictionary.py` (SCOWL + Moby frequency tiers), `engineering.txt` is
  hand-maintained, and "Add to dictionary" appends to `<appdata>/spell_words.txt`.
- `ask_user` batches (`ui/copilot/ask_answers.*`) render as cards at the point they were
  asked. "Jump to latest" is a layout footer with a constant reserved height, never an overlay.
- Messages sent while a turn runs pin under it (`ui/copilot/pending_stack.cpp`). A steer the
  agent has not read yet offers Edit / Cancel: both call `agent_withdraw_steer`; taken back, it
  becomes the first queued message (Edit opens it in place, Cancel returns it to the composer),
  and a steer the agent already read stays put with a toast. Queued messages offer Edit / Send
  now / Cancel. The actions are always drawn at a resting ink and brighten on hover.
- Scenarios: `copilot_ui`, `copilot_showcase`, `chat_inline`, `chat_evidence`, `composer_spell`,
  `projectchat`, `steerstatus`, `toolnest` (the nested sub-agent / Eval transcript), `chatstore` (chats
  that stay in their session files until they are opened; self-checking). Run them with
  `CHUDWARE_ENGINE_DAEMON=0` and isolated
  `HOME`/XDG paths; parallel runs need distinct `CHUDWARE_SESSIONS_DIR` values and displays.
- `copilot_showcase` is the offline visual tour of the column (transcript rows, pinned queued
  messages, Artifacts, Sessions, Quick settings, a ~320 px pass and a light-theme pass). Every
  capture runs the ui audit and fails on conflicts/overflows in Copilot windows; captures and
  `report.json` land in `CHUDWARE_COPILOT_SHOWCASE_OUT` (default
  `scratch/copilot_showcase_shots`, artifact files under `assets/`). The light pass needs
  `CHUDWARE_THEME` unset (the env otherwise fixes the theme): run once per theme value.

## CAM and Manufacture

- There is no CAM dock window or private preview canvas. Manufacture's pinned left rail has six
  tabs: Explorer, Job Manager, NC Output, Devices, Run, Attention. Rail bodies draw directly
  into the rail's child window and are designed for the ~360 dp column.
- The Offline/Live mode strip is reserved chrome: `ui::manufactureModeBarHeight(st)` is folded
  into `dockTopY` before `setOverlayBand()`, so it never covers geometry.
- Tone convention: Offline Simulation is the safe state and reads calm; Live Machine is the
  hazardous state and is the only one with the error wash and a danger button.
- `CamMirror` owns the typed job mirror plus render-ready world-space batches with global
  timing; tree revision changes invalidate generated paths. `viewport_panel.cpp` is the only
  geometric presentation path; `camDrawViewportHud()` adds controls over the same view.
- CAM UI state is one process-level active job pinned to its source part document; mutations
  use the mirrored revision and clear derived simulation/post/audit state.
- Tests: `host/tests/test_cam_mirror.cpp`; scenarios `cam` and `manufacture`.

## Project management

PLM opens on Home, which answers whether the work is saved, what is in the project and what
to do next. A sidebar names every page in three groups: Design (Files, Product map, History,
Releases), Plan (Planning, Team) and More (Compare, Source control, Project
settings). It keeps only its icons when the pane is narrow. The shell
(`plm_workspace.cpp`) draws each page's title and one line of help, so a page body starts with
its own content. Pages name, picture and date things through `plm_ui.h` rather than printing
file paths, type codes or timestamps.

Source control shows the folder's own Git repository (`services/plm/gitscm.py`). Markdown files
open as a page with a Source view beside it: `ui/markdown_doc.*` parses (no ImGui, tested by
`test_markdown_doc`) and `ui/widgets/markdown_view.*` draws. Links and pictures resolve inside the
repository only, and pictures on the web show their description instead of being downloaded.
Untracked `.aicadvault/` and `.plm/` folders are the app's own, so they are not listed as changes
and Select all leaves them out.

## Reverse Engineering

- Start with Scan or Reference. Scan puts photos first and offers Mesh and Gaussian splat
  under Build 3D. The stage selector keeps scale, review and export in reach. Sessions
  and Summary move into tabs when the window cannot fit the columns side by side.
- Sessions belong to the working folder (`st.workspaceDir`): every list/create call sends
  `project_dir` (`revengProjectDir`), and a folder change drops the rail and re-lists.
- The reference lane searches CAD libraries first (`reveng_find_models`, run in the background
  on the worker; the result arrives through `session.reference`) and adopts a model with
  `reveng_use_model`, which downloads into `<project>/reference/` and opens it. Building from
  documents (`reveng_research_source`, `reveng_ingest_datasheet`) sits below as the fallback.
- **Every RE panel draws with `ui::reveng::kit`** (`reveng_widgets.h`), sizes from
  `ui::metrics::re*()`, shows Busy/Ok/Warn/Error for every async action, and shows every
  produced artifact. `HonestyTag` marks approximate, photo-derived values.
- `webcam_capture.cpp` drives the `host/src/platform/camera.h` v2 backend (V4L2 on Linux,
  Media Foundation on Windows, a synthetic fallback). `grabFrame()` returning `again` is the
  normal steady state. Synthetic frames are never persisted as captures; the refusal lives in
  the shutter path, not only in the UI.
- Gaussian reconstruction lives in the Source lane, independent of the measured-CAD stepper.
  A PLY and its `view_camera` belong to the same immutable SfM batch and are published
  together; asynchronous loads are fenced by session, path and revision. Live reconstruction
  means successive frozen batches, not video-rate SLAM; Gaussian units are reconstruction units,
  and measured CAD remains the separate scale/dimension-gated workflow.
- Backends: `services/reveng/gaussian_jobs.py` (supervisors, GPU reservation, cancellation),
  `services/vision/gaussian_pipeline.py` (COLMAP and Brush). Setup:
  `.venv-mcp/bin/python scripts/provision_reveng.py`.
- Transport: the RE worker RPC table in `services/reveng/worker_rpc.py` is a thin adapter over
  the reveng MCP tool registry, so a new reveng tool reaches both agents and the GUI. Failure
  envelopes are `{ok:false, reason, hint}`; surface both fields.
- Scenarios: `reveng`, `reveng_capture`, `reveng_reference`, `reveng_scale`, `reveng_recon`, `reveng_review`,
  `reveng_model`, `reveng_deliver`, `reveng_splat`. Demo rows are gated on `CHUDWARE_SHOT` so
  they can never reach a real session.

## Simulation

- **New Study** creates the study for the current simulation tab. Its arrow opens the type list.
- In Results, **Probe surface** samples the active scalar field on the rendered triangles.
  Coordinates refer to the undeformed mesh. Two samples of the same field produce a graph.
  Use **Copy data as CSV** for readings and curves, or **Export report** for printable HTML.
  Numeric studies expose their own quantities and histories when no surface field is present.
- **Animation.** The Results card plays the shown result (`sim/sim_animation.*`): the load coming
  on, a mode swinging, a buckling shape growing, or the solved states of a transient temperature
  run. `sim_animation_model.h` is the whole meaning of a frame and is tested against a solved
  field; the renderer only multiplies (`Renderer::setResultPhase`). The colour range never moves
  during play. A result that does not grow with the load (`proportional_to_load` in
  `core/sim/load_path.h`) and a shape without a real size say so in the viewport and in every
  exported picture, and that line cannot be turned off.
- **Export.** `sim/sim_film.*` draws the frames in a renderer of its own, a few milliseconds per UI
  frame, so the user goes on working. `sim/film_writer.*` pipes them to FFmpeg on a thread and
  renames the file only when it is complete. `render_animation(kind='fea')` is the agents' side.
- The worker formats reports with `deliverables_simulation_report`. The matching MCP tools
  are `sim_report` for export, `sim_probe` for recorded curve samples and `fea_probe` for VTU data.

- **Pane anatomy.** `kit::panelBegin`, `panelHeader`, a `stepper` (Setup, Run, Results) or
  `formTabs`, the body, then an `actionFooter` with one primary action, its blocker inline, and
  progress plus Cancel while running. The body never adds a second Run button.
- Run state comes from `SimManager::runUi()/runBlocker()/requestCancel()`; stage text from
  `simStageLabel/simStageFraction`, never raw engine stage ids.
- Content uses `kit_form` fields with explicit ids, face wells with removable chips, results as
  an outcome card followed by key metrics and collapsed details, and plots via
  `kit::linePlot/barPlot`. Labels are human-readable; raw tokens go in tooltips.
- **Setup tools.** `setupTools()` (`sim_manager_internal.h`) lists the face conditions the
  study's solver reads; add one there only when the solve uses it. The active tool is the armed
  well (`armedWell_`), so anything that disarms the well releases the tool. Ribbon commands and
  panel chips both go through `activateTool()`: faces already selected are applied at once, later
  clicks through `applyToolFace()`, and a second click on a face removes it. A load exists only
  once it has a face; until then its values live in `toolLoad_`.
- `core::AsyncRpc::interactionBusy()` excludes only global metadata/status queries; document
  reads, mutations and solves still block interaction.
- Full result overlays load with `cacheAsModel=false`, keeping the editable tessellation and
  the parked GPU model intact; geometry and pick caches are restored together.
- **Topology.** `sim_topology.*` owns the `topology{}` editor, run gating and results;
  `sim_topology_bc.*` owns boundary conditions and the run envelope; `SimManager` performs all
  RPC and file work. The study is shared with the model tools
  (`services/mcp/topology_tools.py`), so editors change only the keys they display. Offered
  methods and physics come from the native capability matrix. Results show `converged`,
  `feasible` and `termination` separately; the panel never promotes topology output to
  print-ready (only a passing `slice_part` G-code check does).
- **Piping/hydraulics.** Atomic edits and loss coefficients live in `core/piping/`
  (`contracts/piping_schema.md`); MCP tools in `services/mcp/piping_tools.py` and
  `hydraulic_tools.py`. `hydraulic_panel.cpp` owns circuit mutations and bounded undo/redo.
- **Click to apply.** A setup tool is a toggle button: `kit::primaryButton` while it is on, with
  its value editable under it. It applies to every target clicked in the list or the view until
  Esc or a second click; with a target already selected it applies there first. Dragging the
  same item onto the same target keeps working.
- **Gates.** `CHUDWARE_SHOT=simaudit` must complete every registered state with zero ID
  conflicts and zero overflows; `siminteractive` exercises real mouse/keyboard input, atomic
  Apply/Revert and stale/busy fences. `simclick` sets up piping, CFD ports, ducts, hydraulics,
  EM, a circuit and motion with real clicks. `fea` with `CHUDWARE_SHOT_ANIMATE=<folder>` plays and
  exports a cantilever, the same one yielding, a vibration mode at rest and turning, a buckling shape and a heating bar. `pipedraw`, `hydraulics3d` and `piping` are real-input or
  pixel-checking scenarios. `demoreview` with `CHUDWARE_SHOT_DOC=<file.step+>` opens a copy of a
  saved part and captures every saved study, proving the file reopens intact.

## Firmware

Firmware > Emulate uses the same native `fw_sim_run` as the agent tool
(`services/mcp/firmware_tools.py`), with the same scenario schema. Forced backends refuse
rather than silently falling back. `fw_status` capabilities are authoritative; virtual time
horizons and host timeouts are separate budgets. Results are evidence, not certification:
keep refusals, limitations and truncated evidence visible. Scenario: `firmware`.

## Auxiliary panels

`host/src/ui/doc_tabs.cpp` (document tabs), `file_explorer.cpp` (working-folder browser with
filter, recents and vault changes), `console_panel.cpp`, `status_bar.cpp` (job status and the
sticky "Engine daemon unreachable" chip), `title_bar.cpp`,
`design_table_panel.cpp`, `cutlist_panel.cpp`, `toast.cpp`, and `scenarios.cpp` (the scenario
harness).

Explorer rendering uses non-blocking `FsBackend::pollDirectory/pollStat/pollDefaultRoot`, never
blocking calls (required on the web build). A non-empty filter runs a bounded incremental
search (4000 entries, depth 12). Native `.step+` rows/tiles show previews from `file_thumbs.cpp`:
parts render their `cache.aicm`, assemblies compose component meshes by saved transform, one
background parse at a time and one GL render per frame, only for rows drawn this frame; nothing
is written to disk and there is no worker round-trip (desktop only; the web keeps icons). Recent
and Changes rows use the same cards. Folder tiles are a vector-drawn folder (not the atlas icon)
with up to three previews of the `.step+` documents inside it, searched two folder levels deep.
Scenario: `explorer` (`CHUDWARE_EXPLORER_SHOT_VIEW=tiles|tree`, `_TILEDIR`, `_STRIPS=recent`,
`_PANE=changes`, `_OPEN=<rel path>` waits for that document to open; the capture waits for
previews).

## Verification

For automated tests use the isolated suites in
[Running tests](../../.github/CONTRIBUTING.md#running-tests).

```bash
CHUDWARE_SHOT=<asm|fea|flow|drawing|cam|manufacture|topology|workspaces|motion|firmware|reveng> \
  xvfb-run -a ./host/build-linux/bin/chudware --ui-screenshot scratch/ws_smoke.png
```

Self-checking scenarios are functional evidence; a capture alone proves only that the flow
ran. CPU tests: `host/tests/test_cam_mirror.cpp`, `test_camera_backend.cpp`,
`test_sim_topology.cpp`, `test_magic_keywords.cpp`, `test_ask_answers.cpp`,
`test_usage_rings.cpp`.
