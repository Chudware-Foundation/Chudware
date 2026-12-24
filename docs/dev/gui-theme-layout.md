# GUI theme, metrics and layout

How the desktop GUI looks and is arranged: palette, glass, elevation, DPI-aware metrics, the
shared widget (`ui::kit`) and motion (`ui::anim`) vocabularies, docking and app-level modals.
This document is canonical for colors, DPI and the `scripts/gui_lint.py` rules. What
individual panels contain is covered in [gui-architecture.md](gui-architecture.md) and
[gui-workspaces.md](gui-workspaces.md).

## File map

| File | Role |
|---|---|
| `host/src/ui_theme.cpp/.h` | Liquid Glass v2: palettes (light default, dark), glass helpers, elevation. **The only place colors are defined** |
| `host/src/ui/widgets/kit.h/.cpp` | `ui::kit`: the app-wide widget vocabulary, one implementation of every composite widget. Read its header comment before adding a painter |
| `host/src/ui/anim.h/.cpp` | `ui::anim`: duration tokens, easings, per-id tweens, frame pump |
| `host/src/ui/metrics.h` | DPI-aware fonts and spacing; every GUI dimension scales through it |
| `host/src/ui/layout.cpp/.h` | Dockspace, pinned glass columns, overlay band, `resetOverlayColumns()` |
| `host/src/render/backdrop_text.cpp/.h` | Same-frame, per-fragment contrast for Copilot and shared AI-chat text |
| `host/src/ui/settings_modal.cpp` | Settings window: a table of categories (Appearance, General, AI); AI is a tab strip over Chudware sections and OMP's own settings (see [GUI architecture](gui-architecture.md) "Settings window") |
| `host/src/ui/file_dialog.cpp`, `equations_dialog.cpp`, `profiler_window.cpp` | App-level modals |
| `host/src/ui/toast.cpp`, `cursors.cpp` | Notifications, cursor set |
| `host/src/ui/provider_usage.h/.cpp` | The single AI-provider usage poller; Settings and the composer usage rings both read it. Never add a second poller |
| `host/wasm/shell.html`, `host/src/app.cpp` | Browser build surface: safe-area/visualViewport wrapper, CSS-pixel UI scale, reserved HUD, IME bridge. GLFW owns DPR backing-store sizing; never multiply CSS metrics by DPR |
| [`docs/design/GLASS_DESIGN_SPEC.md`](../design/GLASS_DESIGN_SPEC.md) | Frozen visual-system spec; read before changing glass behavior |

## Metrics and DPI

`host/src/ui/metrics.h` is the single place GUI dimensions are defined. Accessors return
logical sizes multiplied by `ui::uiScale`:

- `px(logical)` scales a logical-pixel value; `U(n)` is the 4-px base grid unit;
  `stroke(t)` and `rounding(r)` are hairline-safe (never below 1 px).
- Fonts are pre-scaled and `ImGuiStyle` goes through `ScaleAllSizes` once, so values derived
  from `CalcTextSize`, `GetFrameHeight` or `GetStyle()` are **already scaled**: do not wrap
  them in `px()`.
- `metrics.h` is append-only. Workspace token blocks (for example the `re*()` block the
  Reverse Engineering workspace sizes itself from) are called, never bypassed with literals.
- PropertyManager rows measure the label including units from inside the card padding.
  Use `metrics::pmLabelCol()` for the preferred value column. When a control needs more
  room, put it below the label. Two-way choices share a row when both captions fit and
  stack when the panel is too narrow. Check End Cap and Rib with `CHUDWARE_SHOT=pmform`
  and `CHUDWARE_PMCMD=weld_end_cap` or `rib`.
- **Density, not metric families.** `kit::pushDensity/popDensity` with
  `Density{Compact, Cozy, Roomy}`: Compact for streaming chat, Cozy (default) for docked panes
  and menus, Roomy for wizard/workspace bodies. Push once around a pane; the kit's
  `padX/padY/rowGap/rowRound/chipRound/sectionGap/headGap/gutter` accessors resolve from it.
  Never pick a token family by hand or add fresh literals.

## Lint rules (`scripts/gui_lint.py`)

The linter enforces the sizing, color and widget rules above. Run one rule with `--rule`, or
all of them by default; accepted findings live in `scripts/gui_lint_baseline.json`, and a
legitimate case can be suppressed with a trailing `// gui-lint: allow <reason>` comment.

| Rule | Flags |
|---|---|
| `icons` | Any icon name used in `host/src` (including `ribbon_def.cpp` rows) that is missing from `assets/icons/atlas.json` |
| `theme` | A literal scale in `applyTheme(..., 1.0f)` (collapses HiDPI padding) and any `io.FontGlobalScale` assignment (blurs fonts) |
| `scale` | Raw pixel literals in ImGui geometry calls not multiplied by a scale token or wrapped in `px()/U()/stroke()/rounding()` |
| `color` | `IM_COL32`/`ImVec4` literals in draw calls, and `GetStyleColorVec4(<anything but ImGuiCol_Text>)`. Reading `ImGuiCol_Text` is the adaptive-ink idiom and is allowed. Image tints and brand-mark files (`ui_theme.cpp`, `icons*.cpp`, `provider_logos.cpp`, `tesseract.cpp`) are excluded |
| `glyph` | Codepoints the UI font does not carry. The allowlist is parsed from `host/src/ui/glyph_ranges.h` (`kBody` + `kCadSymbols`), the same table font loading uses; extend the font there, never in the lint. The font carries `…` `—` `·` `×` `•` `°` but no arrows, checkmarks, crosses, circles, box-drawing or dingbats; those render as `?`. Use `kit::statusGlyph` or an atlas icon |
| `dupe` | A second implementation of a `ui::kit` primitive (see below) |
| `stock` | ImGui widgets that keep ImGui's own look: `CollapsingHeader` (use `kit::disclosure`), `TableHeadersRow` (`kit::tableHeaders`), `SeparatorText` (`kit::sectionHeader`), `ProgressBar` (`kit::progressBar`), and buttons labelled with a typed arrow (`ImGui::ArrowButton`) or cross (`kit::iconButton` with `cancel_x`). Runs in `scripts/check.py` |

## Raw ImGui controls

`host/src/ui/imgui_widgets_themed.cpp` compiles ImGui's own `imgui_widgets.cpp` with the app's
shapes, and the app links it instead of the original. Raw `ImGui::` calls therefore match the kit
without any styling at the call site:

- Highlights behind menu, list and tree rows are rounded. In a menu they are inset 4 dp from its
  edge at any item spacing; never pad a popup to make a highlight reach the edge.
- `Button`/`SmallButton` in the theme's button colors get `controlFace`, the raised kit face. A
  button whose colors a caller pushed keeps them.
- `BeginCombo`/`Combo` draw one rounded field with a chevron, not a field plus an arrow block.
- `Checkbox`/`RadioButton` marks are one text line tall, filled with the accent when on.
- Arrows are `ui::chevron`, the app's only open/closed and drop-down mark.

Open a floating tool window with `kit::toolWindowBegin`, not `ImGui::Begin` with pushed colors: title
bar and body are one solid surface and the model never shows through. `CHUDWARE_SHOT=controls`
captures the File menu and a window of plain controls.

Colors come from `applyTheme`, which sets every `ImGuiCol` slot the app can show, tables included.
A slot left unset falls back to ImGui's blue; after an ImGui upgrade check for new slots.

## Shared vocabulary: `ui::kit` and `ui::anim`

- `kit.h` is the single widget vocabulary: cards and section headers, rows (`RowStyle`), chips,
  primary/secondary/danger/icon buttons, `segmented`, popovers with an `activeCount` badge,
  `Status` with `statusGlyph`, `inlineStatus`, `progressBar`, `spinner`,
  `emptyState/blockedState`, `keyValueRow`, `elide`, spacing helpers, `fmtBytes/fmtAgo/
  fmtCount/fmtDuration`, and `Tone` with `toneU32/toneVec/toneOn` (the meaning-to-color map,
  so "failed" looks identical everywhere).
- Extended kit headers in the same namespace: `kit_form.h` (explicit-id fields, `FieldGroup`,
  pane-wide label column and unit lane, quantity formatters, tooltips), `kit_plot.h`
  (`linePlot/barPlot`, chip flows, `removableChip`, `metricTable`, tables), `kit_panel.h`
  (`panelBegin/BodyBegin/FooterBegin`, `panelHeader`, `formTabs`, `stepper`, `actionFooter`,
  `removableCard`, `canvasFrame`, `groupedPicker`). Every interactive primitive takes an
  explicit id; never rely on label text for ID uniqueness.
- **Workspace kits are thin wrappers.** Per-workspace helpers (`ui/reveng/reveng_widgets.h`,
  `ui/plm/plm_hub.h`, `ui/parts/parts_widgets.h`, `ui/copilot/ui_common.cpp`) keep their names
  and signatures, but their bodies forward to `ui::kit`. A new primitive is a `kit.h/.cpp`
  change. A definition matching a kit primitive's name whose body never mentions `ui::kit`
  fails `--rule dupe`; the one exception is `property_manager.cpp`'s `pmSectionHeader`
  (a disclosure control, marked `// gui-lint: allow`).
- **ID-conflict gate.** `IMGUI_ENABLE_TEST_ENGINE` is defined for the app's ImGui sources and
  `host/src/ui/ui_audit.cpp` implements the item hooks: `CHUDWARE_SHOT=simaudit` walks every
  simulation state and fails on duplicate IDs, clipped items, and text that is cut off without
  "..." or drawn over other text, screenful by screenful where a pane scrolls
  (`CHUDWARE_SIMAUDIT_ONLY=<names>` limits the states, `CHUDWARE_SIMAUDIT_PANE=min` narrows the
  column). `CHUDWARE_IDAUDIT=1` adds the duplicate-ID
  check to any scenario (`idaudit: done conflicts=N`, non-zero exit on conflicts).
- `anim.h` is the motion vocabulary: duration tokens (`kInstant/kFast/kBase/kSlow/kStagger/
  kBreathe/kMarch`), easings (`easeOut/easeInOut/easeOutBack/easeSpring`), stateless per-id
  `toward(ImGuiID, target, seconds)`, `peek/forget`, ambient `pulse/phase`, `stagger`, and
  `dt()` (clamped to 0.05 s so a stall cannot teleport a tween). No bare duration literals or
  hand-rolled smoothsteps.
- **Frame pump.** The frame loop idles on `glfwWaitEventsTimeout(0.05)` (20 Hz floor, 4 Hz once
  Model or Drawing has sat a second without input or work: `ui::anim::idleWaitSeconds`) unless
  something is busy; `app.cpp` folds `ui::anim::consumeFrameRequest()` into the busy term. The
  kit's tweens request frames and stop once settled. **Any hand-rolled animation must call
  `ui::anim::requestFrames()` every frame it moves**, or it stutters at 4 Hz once the mouse
  stops. The loop waits through `chrome::pumpEvents` (`host/src/win_chrome.cpp`), never GLFW
  directly: on Windows that runs the event pump on a second fiber of the GUI thread, so the
  loop keeps presenting frames while the OS is inside its modal title-bar drag or edge resize
  loop.

## Theme system

- Themes are `"light"` (default, orange accent) and `"dark"` (purple accent) (`ui::kThemes`, `ui::themeId`).
  Settings → Appearance and File → View both go through `ui::selectTheme()`, which saves at once.
- Each theme owns its accent pair. There are no user color pickers; `applyTheme()` retints the
  baked icon atlas from the new palette's accents.
- Panes, pinned columns and dialogs take their surface and ink from the theme in every theme. Only
  the HUD chips drawn on the viewport sample it.
- The 3D viewport follows the theme: light or dark. Ink over the background uses
  `viewportEdge` and the `sketch*` roles, which contrast with it; `modelEdge` draws edges on
  shaded bodies and stays dark. Drawing sheets are white paper in every theme (`sheet*` roles).
- UI scale (`Settings::uiScale`, `ui_scale` in `config.json`, 0.75 to 2) multiplies the display's
  own scale. The frame loop in `app.cpp` rebuilds fonts and metrics together, between frames.
- Glass helpers in `ui_theme.h`: `pushGlassWindowStyle/popGlassWindowStyle` around a floating
  `Begin`, `pushGlassChildStyle/popGlassChildStyle` around a `BeginChild` card, `glassPanel()`
  with a four-level `GlassLevel` (UltraThin, Thin, Regular, Thick), `glassRowBackground()`,
  `coloredRowWash()`, `adaptiveSurface()`. Do not hand-roll translucency.
- No hardcoded colors outside `ui_theme.*` (lint-enforced, above).
- `CHUDWARE_SHOT=appearance` live-previews glass knobs headlessly.

## Copilot text contrast

Panel-average blurred luminance chooses glass material tones, not the final ink of Copilot
text. `ui::adaptCopilotTextToBackdrop()` runs after `ImGui::Render()` and before the OpenGL3
backend, partitioning font-atlas glyph runs from fills, selection rectangles, lines and images.
Each glyph run samples a tight, same-frame GPU snapshot **after preceding UI fills**. The
shader therefore sees the rendered geometry and the actual composited glass/control surface,
including a dark-theme slab, rather than a delayed or blurred approximation.

The fragment shader preserves readable original colors. Where contrast is insufficient, it
chooses the higher-contrast light/dark vibrancy ink in linear-light contrast space, accounting
for glyph coverage and text alpha. A geometry boundary can split the color inside one glyph.
Clipping, font alpha, native selection/copy, images and non-text primitives remain unchanged.
The snapshot is a GPU framebuffer blit, not a CPU readback or per-character raycast. Projection
and capture bounds honor `DisplayPos` and `FramebufferScale`; shader/texture/FBO resources are
released by `shutdownBackdropText()` before the GL context is destroyed.

## Layout system (`layout.cpp`)

- One central ImGui dockspace node with no splits; panels are not conventional docked windows.
- **Pinned overlay columns:** the FeatureManager (left) and Copilot (right) draw over the
  viewport as glass columns. Collapse rolls a column up to a header row plus chevron.
  In Model, the right column leaves room for the model and both gutters down to its
  minimum width. If both panels would crowd out the model, the chat button opens the
  panel on demand. The chevron returns to the model. Resizing preserves the requested width
  and collapse preference. Zoom to Fit
  uses the exposed gap and accounts for wrapped view buttons. Check with
  `CHUDWARE_SHOT=docview` at normal and doubled scale.
- **Section View panel** (`host/src/ui/section_tool.cpp`): hangs under the view toolbar at the right
  edge of the exposed gap and moves with it, never over a column. Folded, only its title row stays
  and the cuts keep working. The canvas leaves a press on a cut's arrow to the arrow
  (`SectionTool::overArrow`), as it does for the toolbar and the result legend.
  `CHUDWARE_SHOT=section` with `CHUDWARE_SHOT_DOC` works all of it with the mouse.
- **Copilot header:** navigation and utility actions use the kit's compact density, chip
  rounding and shared `controlFace()` chrome. Selected tabs have an accent wash and rounded
  outline; hover never paints a native `Selectable` rectangle underneath. Submit hit zones
  first, then paint the resolved selection so a click updates every highlight in one frame.
  Measured text/icon widths keep Sessions and New chat on the first row when they fit,
  otherwise both move to a second row. Narrow panes drop the task count before replacing
  tab labels with named, tooltipped icons. Font-derived sizes are already DPI-scaled.
- **Copilot Sessions list:** rows are one fixed height (padding + medium-weight title + one meta
  line: age · message count [· project] and an inline document chip) with every element placed
  from the row rect, so content is centred and title/meta clip before a constant right-hand action
  zone. All actions live in one overflow menu (right-click works too); Delete asks inline before
  acting. Titles drop inline-image markers (`[Image #N]`). Sessions sort by last message time and
  group Today / Yesterday / Earlier when more than one group is present; only on-screen rows are
  submitted, and rows holding an open card, rename, delete prompt or menu are always submitted.
- **Overlay band:** a screen-space rectangle between the ribbon and the status bar, published
  every frame; floating dialogs (Mass Properties, BOM, ...) anchor inside it.
- `setNextCommandDialogPlacement(windowName, preferredSizePx, minimumSizePx)` takes
  already-scaled pixels and is called immediately before the matching `Begin`. It preserves
  user placement and size and recovers off-screen bounds after viewport or DPI changes.
  Analysis windows (Mass/Section Properties, BOM, Cut List, Design Table) are normal
  resizable windows: no `AlwaysAutoResize`, no double scaling.
- "Reset layout" calls `resetOverlayColumns()` to restore default widths.
- Frame-loop draw order lives in `run_gui()` in `host/src/app.cpp`: title bar, left pane tabs,
  viewport, console, status bar, ribbon dispatch, modals.
- The title bar reserves the native window controls first. When even the icon tabs would
  overflow, the current workspace opens a menu of all available workspaces. On smaller
  windows, More holds command search, settings, Web and the project folder. Register each
  button in the native hit layout so a click reaches it instead of dragging the window.
- The status bar keeps opening progress as a single elapsed-time message. Rebuild activity is
  shown separately only when it is not already represented by that opening message; previous
  feature statuses are not a live rebuild progress counter. Long status messages expose their
  full text on hover.
- **Reserved chrome, not overlays.** Strips that must never cover geometry (for example the
  Manufacture Offline/Live mode bar) report their height, which `app.cpp` folds into `dockTopY`
  before `setOverlayBand()`, and then paint at the reserved position.
- **Workspace crossfade.** A workspace change fades the central body in over `anim::kBase`
  with `PushStyleVar(ImGuiStyleVar_Alpha)` around the body span, popped unconditionally. Chrome
  stays fixed, and the fade snaps to 1 under `CHUDWARE_SHOT` so captures never show a
  half-faded panel.

## Shared scroll and gauge primitives

- **Pill scrollbar.** `ui::drawWindowPillScrollbarV(surf)` replaces ImGui's default bar; the
  child must carry `ImGuiWindowFlags_NoScrollbar`, and the call goes immediately before
  `EndChild()`. A default grey ImGui scrollbar anywhere is a bug.
- **Circular gauge.** `ui::drawFractionRing(dl, center, radius, thickness, frac, track, arc)` is
  the one "fraction of a budget" shape (context window, rate-limit rings, usage badges).
  Compact badges use `radius = GetFrameHeight() * 0.30-0.34f` and
  `thickness = metrics::stroke(2)`.

## Common traps

- **Logical dp vs pixels.** `glassPanel`, `glassRowBackground` and `coloredRowWash` take a
  logical dp radius and scale internally, while kit/metrics accessors already return pixels.
  Convert back (`token / uiScale`) or pass the bare dp number.
- **`ImGuiChildFlags_None` ignores WindowPadding.** Only children with
  `ImGuiChildFlags_AlwaysUseWindowPadding` or a border get `style.WindowPadding`.
- **Draw-list text is not clipped by its card.** `dl->AddText` of user strings (titles,
  snippets, artifact names) must be ellipsized against the row's real width.
- **Measure, don't eyeball.** Equal-width `segmented()` segments size from the widest label;
  `popoverBegin`'s count badge sits inside width reserved up front. Chrome that overhangs a
  frame or divides a width must be checked against rendered pixels.

## Verification

```bash
python3 scripts/gui_lint.py --rule theme     # required when touching this subsystem
python3 scripts/gui_lint.py --rule color     # any new painter
python3 scripts/gui_lint.py --rule glyph     # any new user-visible string
python3 scripts/gui_lint.py --rule dupe      # any new widget helper
CHUDWARE_SHOT=appearance xvfb-run -a ./host/build-linux/bin/chudware --ui-screenshot scratch/theme_smoke.png
```

Theme and layout changes ripple everywhere, so a manual check should cover two or three
distinct panels, for example: Settings, toggle the light theme; glass columns re-tint, icons
swap, and nothing stays dark.
