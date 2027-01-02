cmake_minimum_required(VERSION 3.20)

# Product version (semver from annotated git tags). host/ is its own CMake project
# (`cmake -S host -B host/build-linux`), so it includes core's version module
# directly rather than inheriting anything — one derive implementation, shared with
# the root and core builds, so all three report the same string.
include("${CMAKE_CURRENT_SOURCE_DIR}/../core/cmake/ChudwareVersion.cmake")
chudware_version_derive()

# The numeric triple, not CHUDWARE_VERSION: an overridden version may carry a
# prerelease suffix (0.1.0-beta.42), which project(VERSION) rejects outright.
project(CHUDWARE_Host
        VERSION ${CHUDWARE_VERSION_MAJOR}.${CHUDWARE_VERSION_MINOR}.${CHUDWARE_VERSION_PATCH}
        LANGUAGES C CXX)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
include("${CMAKE_CURRENT_SOURCE_DIR}/../core/cmake/Ccache.cmake")
include("${CMAKE_CURRENT_SOURCE_DIR}/../core/cmake/CompilePools.cmake")
chudware_limit_heavy_compiles(src/ui/scenarios_ux_sketch.cpp src/app.cpp src/ui/sketch_mode.cpp)

# MSVC: <windows.h> defines min()/max() macros that clobber std::min, std::max and
# std::numeric_limits<>::max. core/CMakeLists.txt already suppresses this
# project-wide, but host/ is a SEPARATE CMake project that compiles several core
# sources directly (core/util/platform_paths.cpp, core/security/integrity.cpp,
# tweetnacl.c), so it does not inherit that definition. Mirror it here.
#
# NOMINMAX only. Deliberately NOT WIN32_LEAN_AND_MEAN: core/doc/formats.cpp
# documents that it needs <windows.h> pulled in FULL and that a lean include
# would poison a later one.
if(MSVC)
  add_compile_definitions(NOMINMAX)
endif()

# <build>/generated/api/chudware_version.h — build tree, never the source tree.
# ${CMAKE_CURRENT_SOURCE_DIR}/../core is already on the include path below, so
# `#include "api/chudware_version.h"` resolves the same way "api/libchudware.h" does.
chudware_version_header("${CMAKE_BINARY_DIR}/generated")
set(CHUDWARE_GENERATED_INCLUDE_DIR "${CMAKE_BINARY_DIR}/generated")

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Developer checkouts may execute source-backed sidecars and built-in prompt files.
# Release builders set this OFF; production code has no runtime bypass.
option(CHUDWARE_DEVELOPER_BUILD "Enable source-backed developer execution paths" ON)
if(CHUDWARE_DEVELOPER_BUILD)
  add_compile_definitions(CHUDWARE_DEVELOPER_BUILD=1)
endif()

# Link-time optimization is opt-in so developer and gate builds retain their fast links.
# Release packaging enables it explicitly; unsupported toolchains degrade to a warning.
option(CHUDWARE_LTO "Enable interprocedural (link-time) optimization for release artifacts" OFF)
if(CHUDWARE_LTO)
  if(POLICY CMP0069)
    cmake_policy(SET CMP0069 NEW)
    set(CMAKE_POLICY_DEFAULT_CMP0069 NEW)
  endif()
  include(CheckIPOSupported)
  check_ipo_supported(RESULT _chudware_ipo_ok OUTPUT _chudware_ipo_msg LANGUAGES CXX)
  if(_chudware_ipo_ok)
    include("${CMAKE_CURRENT_SOURCE_DIR}/../core/cmake/MsvcLtoPool.cmake")
    message(STATUS "CHUDWARE_LTO: interprocedural optimization ENABLED")
  else()
    message(WARNING "CHUDWARE_LTO requested but IPO unsupported by this toolchain: ${_chudware_ipo_msg}")
  endif()
endif()

if(MSVC)
  add_compile_options(/utf-8 /MP)
endif()

include("${CMAKE_CURRENT_SOURCE_DIR}/../core/cmake/PinnedGitSource.cmake")

# --- Embedded browser backend selection -------------------------------------
# CEF is THE embedded-browser backend since the ScreencastWebView removal
# (2026-07-07); the screencast backend no longer exists and this option no
# longer selects between two implementations.
#
# Default ON: a normal Linux or Windows build carries the vendor sign-in
# browser, and CEF is load-bearing beyond the visible browser tab — a separate
# headless CEF daemon is the fetch primitive behind 100+ Parts Library adapters
# (services/browser/cef_client.py). Requires the CEF SDK under extern/cef/; see
# cmake/cef.cmake and docs/design/cef_webview.md.
#
# Turn OFF only for an SDK-less build. makeWebView then returns NullWebView,
# which paints an explanatory message and reports available() == false; every
# call site already branches on that.
option(CHUDWARE_ENABLE_CEF "Build the in-process CEF off-screen browser backend" ON)

# Web/WASM builds never ship CEF. Force the option off so cmake/cef.cmake is
# never included (the SDK is native-only). Native default stays ON above.
# macOS is the same story: no CEF binary distribution is vendored for Darwin, and
# the Mach-O one is a .app bundle with a helper-process layout this build does not
# produce — so the Mac desktop build gets NullWebView, matching the macos-* presets.
if(EMSCRIPTEN OR APPLE)
  set(CHUDWARE_ENABLE_CEF OFF CACHE BOOL "Build the in-process CEF off-screen browser backend" FORCE)
endif()

# The Microsoft Store build uses the system's self-updating WebView2 runtime instead of a
# bundled Chromium (docs/design/webview2.md). A build has exactly one browser backend.
option(CHUDWARE_ENABLE_WEBVIEW2 "Build the Microsoft Edge WebView2 browser backend (Windows)" OFF)
if(CHUDWARE_ENABLE_WEBVIEW2)
  if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "CHUDWARE_ENABLE_WEBVIEW2 is supported on 64-bit Windows only")
  endif()
  if(CHUDWARE_ENABLE_CEF)
    message(FATAL_ERROR "CHUDWARE_ENABLE_WEBVIEW2 needs -DCHUDWARE_ENABLE_CEF=OFF: "
                        "a build has exactly one browser backend")
  endif()
endif()


# --- GLFW (window + GL context) ---------------------------------------------
# Native: FetchContent glfw 3.4. EMSCRIPTEN: contrib.glfw3 port (link flags below).
if(NOT EMSCRIPTEN)
  set(GLFW_BUILD_DOCS OFF CACHE BOOL "" FORCE)
  set(GLFW_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(GLFW_INSTALL OFF CACHE BOOL "" FORCE)
  # Primary commit: https://api.github.com/repos/glfw/glfw/commits/3.4
  chudware_populate_pinned_git(glfw https://github.com/glfw/glfw.git
    7b6aead9fb88b3623e3b3725ebb42670cbe4c579)
  add_subdirectory("${glfw_SOURCE_DIR}" "${glfw_BINARY_DIR}" EXCLUDE_FROM_ALL)
endif()

# --- glad (GL 3.3 core loader) — vendored, pre-generated into extern/glad ----
# Compiled directly into the target; no configure-time fetch/generation.

# --- stb (single-header PNG writer) -----------------------------------------
# Primary master identity: https://api.github.com/repos/nothings/stb/commits/2c980bb59875b0d32144a71867fbdebb2f77cd20
chudware_populate_pinned_git(stb https://github.com/nothings/stb.git
  2c980bb59875b0d32144a71867fbdebb2f77cd20)

# --- nlohmann/json (worker IPC) ---------------------------------------------
set(JSON_BuildTests OFF CACHE INTERNAL "")
# Same authenticated source identity as the core.
chudware_populate_pinned_git(json https://github.com/nlohmann/json.git
  9cca280a4d0ccf0c08f47a99aa71d1b0e52f8d03)
add_subdirectory("${json_SOURCE_DIR}" "${json_BINARY_DIR}" EXCLUDE_FROM_ALL)

# --- Dear ImGui (docking branch) — GUI --------------------------------------
# Primary commit: https://api.github.com/repos/ocornut/imgui/commits/v1.91.6-docking
chudware_populate_pinned_git(imgui https://github.com/ocornut/imgui.git
  947aa9c9722bd6ff740dd757da609ff41f4d3ba3)
# ImGui may end a line after any '.' or ',', so "311.5 MPa" became "311." and "5 MPa". The build
# compiles a copy that keeps a number on one line.
file(READ "${imgui_SOURCE_DIR}/imgui_draw.cpp" _imgui_draw)
set(_imgui_wrap "inside_word = (c != '.' && c != ',' &&")
string(FIND "${_imgui_draw}" "${_imgui_wrap}" _imgui_wrap_at)
if(_imgui_wrap_at EQUAL -1)
  message(FATAL_ERROR "The line-breaking rule in imgui_draw.cpp changed: update this edit")
endif()
string(REPLACE "${_imgui_wrap}"
  "inside_word = ((c == '.' || c == ',') && next_s < text_end && *next_s >= '0' && *next_s <= '9') || (c != '.' && c != ',' &&"
  _imgui_draw "${_imgui_draw}")
set(CHUDWARE_IMGUI_DRAW "${CMAKE_CURRENT_BINARY_DIR}/imgui_draw.cpp")
file(CONFIGURE OUTPUT "${CHUDWARE_IMGUI_DRAW}" CONTENT "${_imgui_draw}" @ONLY NEWLINE_STYLE LF)

# --- miniz (ZIP read for `.step+` component feature lists) ------------------
# The host talks to the worker over IPC, so build its own copy from the same
# pinned 3.0.2 split sources as core (no unauthenticated release amalgamation).
chudware_populate_pinned_git(miniz https://github.com/richgel999/miniz.git
  293d4db1b7d0ffee9756d035b9ac6f7431ef8492)
add_library(chudware_host_miniz STATIC
  ${miniz_SOURCE_DIR}/miniz.c ${miniz_SOURCE_DIR}/miniz_zip.c
  ${miniz_SOURCE_DIR}/miniz_tinfl.c ${miniz_SOURCE_DIR}/miniz_tdef.c)
file(MAKE_DIRECTORY "${miniz_BINARY_DIR}")
file(CONFIGURE OUTPUT "${miniz_BINARY_DIR}/miniz_export.h"
  CONTENT "#pragma once\n#define MINIZ_EXPORT\n" NEWLINE_STYLE LF)
target_include_directories(chudware_host_miniz PUBLIC "${miniz_SOURCE_DIR}" "${miniz_BINARY_DIR}")

# Shared host sources (native + EMSCRIPTEN). Desktop-only / platform TUs are
# stripped or swapped below for the web target.
set(CHUDWARE_CORE_SOURCES
  src/main.cpp
  src/core/product_version.cpp
  src/app.cpp
  src/app_commands.cpp   # ribbon command router + family handlers (extracted from app.cpp)
  src/platform/kicad_launch.cpp
  src/core/app_state.cpp
  src/core/frame_stats.cpp  # GUI frame wall/work/wait/swap timing + phase reports
  src/core/jobs.cpp
  src/core/context_ref.cpp  # context-picker chip record + wire/prompt forms (GL-free; unit-tested)
  src/core/mcp_clients.cpp  # Settings -> AI -> Connect: MCP registration with external clients
  # --- AI Copilot (one chat impl, two hosts) ---
  src/ui/copilot/message_clipboard.cpp  # a message and its pictures on the system clipboard
  src/ui/copilot/ui_common.cpp          # glass/bubble toolkit + shared small-UI helpers
  src/ui/copilot/chat_log.cpp           # message list rendering + stick-to-bottom
  src/ui/copilot/activity_timeline.cpp  # per-turn typed-block activity timeline
  src/ui/copilot/cards.cpp              # plan/swarm cards + AI-VC
  src/ui/copilot/feed.cpp               # feedTurnActivity stream-event folding
  src/ui/copilot/agent_overview.cpp     # live sub-agent roster + todo checklist above the composer
  src/ui/copilot/conversations.cpp      # conversation tabs + chat-history persistence
  src/ui/copilot/conv_ids.cpp           # session-id allocation (GL-free; unit-tested)
  src/ui/copilot/agent_text.cpp         # doc-id + atlas-glyph text sanitizers (GL-free; unit-tested)
  src/ui/copilot/provider_stop.cpp      # provider refusal (quota/rate/auth) recogniser (GL-free; unit-tested)
  src/ui/copilot/text_wrap.cpp          # composer hard-break tracking (GL-free; unit-tested)
  src/ui/copilot/tool_phrase.cpp        # tool-call human phrasing + grouping keys (GL-free; unit-tested)
  src/ui/copilot/stream_rows.cpp        # streamed-delta row routing/order (GL-free; unit-tested)
  src/ui/copilot/ask_answers.cpp        # ask_user question batches: prefill/answers/persist (GL-free; unit-tested)
  src/ui/copilot/magic_keywords.cpp     # magic-keyword matcher (standalone prose words; GL-free; unit-tested)
  src/ui/copilot/spell_check.cpp        # composer spell check + completion word logic (GL-free; unit-tested)
  src/ui/clipboard_image.cpp            # system clipboard -> PNG on disk (paste-an-image)
  src/ui/copilot/image_lightbox.cpp     # attachment thumbnails + full-size image viewer
  src/ui/copilot/context_estimate.cpp   # transcript token/cost estimate (GL-free; unit-tested)
  src/ui/copilot/settings.cpp           # AI settings sections + model dropdown
  src/ui/copilot/composer.cpp           # chat input + send path + composer chrome
  src/ui/copilot/composer_spell.cpp     # composer squiggles, ghost completion, correction menu
  src/ui/copilot/context_chips.cpp      # context-picker chips: add/resolve, draw, focus in viewport
  src/ui/copilot/pending_stack.cpp      # pinned stack under the live turn: pending steers + queued messages
  src/ui/copilot/panel.cpp              # drawAIPanel host + ai_workspace reuse hooks
  src/ui/settings_modal.cpp
  src/ui/tool_panel_catalog.cpp
  src/ui/onboarding.cpp       # first-run provider/test/workspace wizard
  src/ui/tour.cpp             # first-run guided spotlight tour
  src/ui/provider_logos.cpp             # provider brand color + badge (Settings -> Providers)
  src/ui/provider_usage.cpp             # shared subscription usage poll (Settings + composer rings)
  src/ui/omp_descriptors.cpp           # OMP worker payload parsing (GL-free; unit-tested)
  src/ui/omp_session_actions.cpp       # OMP session recovery actions + link (GL-free; unit-tested)
  src/ui/web_capabilities.cpp  # WASM-build gap table (ui::webBuild / ui::webGapReason)
  src/ui/console_panel.cpp
  # --- W1-B: core infrastructure (toast / cursor manager / shared appearance picker) ---
  src/ui/toast.cpp
  src/ui/cursors.cpp
  src/ui/appearance_common.cpp
  # --- end W1-B ---
  src/ui/title_bar.cpp
  src/ui/layout.cpp   # Wave 1C/1D: dock layout (buildDefaultLayout) + tabbed left pane
  src/ui/status_bar.cpp
  src/ui/viewport_panel.cpp
  src/mesh.cpp
  src/renderer.cpp
  # --- C15: AICM loader + ID-buffer picking + overlays + selection ---
  src/render/backdrop_text.cpp
  src/render/aicm_loader.cpp
  ../core/util/aicm_handoff.cpp   # aicm-shm:// map for loadAicmFile
  src/render/buffer_batch.cpp
  src/render/id_pass.cpp
  src/render/overlays.cpp
  src/render/doc_thumbnail.cpp      # offscreen shaded DocMesh previews (AI Active Work cards)
  src/render/splat_renderer.cpp     # RE-28: 3DGS splat renderer
  src/render/re_points.cpp          # RE-21: sparse point-cloud + camera-frusta overlay (GL)
  src/render/re_points_fixture.cpp  # RE-21: GL-free fixture builder (also linked by ctest)
  src/render/ref_datum_geom.cpp     # GL-free batched datum overlay geometry (also linked by ctest)
  src/render/face_samples.cpp       # GL-free points and normals on a face (also linked by ctest)
  src/render/bc_glyphs.cpp          # GL-free signs of boundary conditions (also linked by ctest)
  src/core/selection.cpp
  # --- end C15 ---
  # --- C16: feature tree + doc mirror ---
  src/core/doc_mirror.cpp
  ../services/worker/cpp_core.cpp
  ../core/util/config_secrets.cpp # credentials in config.json
  ../core/util/managed_tools.cpp  # the helper programs setup installs, on PATH
  ../core/util/platform_paths.cpp # executablePath(): one readlink/_NSGetExecutablePath/GetModuleFileNameW
  src/ui/feature_tree.cpp
  src/ui/feature_tree_nested.cpp # recursive cached referenced-part/assembly document tree
  src/ui/file_dialog.cpp   # C41: native Win32 Save/Open dialogs
  src/ui/file_explorer.cpp # Wave 3: File Explorer panel (workspace browser + recent)
  src/ui/file_thumbs.cpp   # Explorer previews of native .step+ documents (saved tessellation)
  src/ui/workspace_home.cpp # empty-workspace home: wider columns, Explorer tiles, viewport card
  # --- end C16 ---
  # --- document tabs (multi-document strip + per-tab switching) ---
  src/core/doc_tabs.cpp
  src/ui/doc_tabs.cpp
  # --- end document tabs ---
  # --- DRAWINGS module: 2D sheet renderer for Drawing tabs ---
  src/ui/drawing_panel.cpp
  # --- end DRAWINGS ---
  # --- C39: async worker dispatch (per-frame drained callbacks on the GL thread) ---
  src/core/async_rpc.cpp
  # --- end C39 ---
  # --- C17: PropertyManager + data-driven feature forms ---
  src/ui/property_manager.cpp
  src/ui/pm_forms.cpp
  # --- end C17 ---
  # --- C18: sketch mode UI ---
  src/ui/sketch_mode.cpp
  src/ui/sketch_model_snap.cpp   # model-geometry inference (vertex / midpoint / center / on-edge) + external-ref binding
  src/ui/sketch_badge_layout.cpp   # relation badge placement clear of the geometry
  src/ui/sketch_relations_panel.cpp   # Display/Delete Relations panel (sketch_relations_panel.h)
  src/ui/airfoil.cpp   # NACA 4-/5-digit + .dat airfoil profile generator (SketchTool::Airfoil)
  src/ui/sketch3d_mode.cpp   # 3D free-space sketcher (sketch3d features)
  # --- end C18 ---
  # (the tabbed left-pane shell lives in src/ui/layout.cpp — see Wave 1C/1D above)
  # --- Design Table panel (SolidWorks editable config grid) ---
  src/ui/design_table_panel.cpp
  # --- end Design Table ---
  # --- Weldment Cut List panel (SolidWorks Weldment Cut List) ---
  src/ui/cutlist_panel.cpp
  # --- end Cut List ---
  # --- C19: simulation + flow + evaluate UI ---
  src/core/sim_client.cpp
  src/ui/sim_manager.cpp           # core: state/JSON, refresh/persist, CRUD, command routing
  src/ui/sim/sim_manager_tree.cpp
  src/ui/sim/sim_manager_forms.cpp
  src/ui/sim/sim_manager_run.cpp
  src/ui/sim/sim_manager_results.cpp
  src/ui/sim/sim_manager_joints.cpp
  src/ui/sim/sim_manager_viewport.cpp
  src/ui/sim/sim_manager_conditions.cpp
  src/ui/sim/sim_manager_flow.cpp
  src/ui/sim/sim_manager_motion.cpp
  src/ui/sim/sim_animation.cpp     # playing a result in the viewport
  src/ui/sim/sim_film.cpp          # exporting it: dialog and drawing the frames
  src/ui/sim/film_labels.cpp
  src/ui/sim/film_writer.cpp       # MP4, GIF and PNG on a thread of its own
  src/platform/pipe_process.cpp
  src/ui/sim/sim_manager_em.cpp
  src/ui/sim/sim_manager_topology.cpp
  src/ui/sim/sim_manager_settings.cpp
  src/ui/settings_model.cpp        # stored record -> labelled fields, one-value edits (no ImGui)
  src/ui/settings_form.cpp         # draws settings_model fields with the kit
  src/ui/sim/sim_manager_electronics.cpp
  src/ui/piping_panel.cpp
  src/ui/hydraulic_panel.cpp
  src/ui/sim/hydraulic_canvas.cpp
  src/ui/sim/hydraulic_forms.cpp
  src/ui/sim/sim_scene.cpp         # viewport <-> sim-panel 3D scene seam (dispatcher)
  src/ui/sim/pipe_scene.cpp        # Piping producer: shaded network, picking, draw/insert tools
  src/ui/sim/pipe_sketch.cpp       # 3D pipe line tool: working plane, snapping, rubber band
  src/ui/sim/pipe_mesh.cpp         # pipe/fitting tube tessellation (cached per network revision)
  src/ui/sim/pipe_geom.cpp         # pipe, bend and fitting geometry and how run ends join
  src/ui/sim/hydraulic_scene.cpp   # Hydraulics producer: 3D components + hoses, placement tool
  src/ui/sim_topology.cpp
  src/ui/sim_topology_bc.cpp
  src/ui/legend.cpp
  src/ui/ui_audit.cpp
  src/ui/evaluate_dialogs.cpp
  # --- end C19 ---
  # --- C20b: assembly UI panels ---
  src/ui/asm_panels.cpp
  # --- end C20b ---
  # --- Equations / Global Variables editor ---
  src/ui/equations_dialog.cpp
  src/ui/design_calc_panel.cpp   # bolts, welds, shafts, gears and other machine elements
  src/ui/scad_editor.cpp
  src/ui/profiler_window.cpp   # in-app sampling-profiler window (text report + flamegraph)
  src/ui/command_search.cpp    # unified settings + modeling-tools search popup
  src/ui/command_match.cpp     # its name matching and ranking
  # --- ECAD 2D GUI (schematic / PCB editor) ---
  src/ui/ecad/ecad_mirror.cpp
  src/ui/ecad/ecad_canvas.cpp
  src/ui/ecad/ecad_panel.cpp
  # --- end ECAD ---
  # --- CAM (computer-aided machining) workspace: toolpaths / post / sim ---
  src/ui/cam/cam_mirror.cpp
  src/ui/cam/cam_panel.cpp
  src/ui/cam/cam_inspector.cpp
  src/ui/cam/cam_dialogs.cpp
  # --- end CAM ---
  # --- Manufacture: device / run / approval operator surfaces (mfg_* lane mirror) ---
  src/ui/manufacture/mfg_mirror.cpp
  src/ui/manufacture/manufacture_panel.cpp
  src/ui/manufacture/device_panel.cpp
  src/ui/manufacture/run_panel.cpp
  src/ui/manufacture/approval_dialog.cpp
  src/ui/manufacture/attention_panel.cpp
  # --- end Manufacture ---
  # --- C25: S shortcut bar and camera presets ---
  src/ui/camera_anim.cpp   # C25 W2-D: eased camera tween (presets / Normal-To / zoom-to-fit)
  src/ui/shortcut_bar.cpp
  src/ui/view_selector.cpp
  src/ui/section_tool.cpp   # C25 W3-I: SolidWorks-style Section View (clip plane + cap)
  # --- end C25 ---
  ../services/worker/worker_client.cpp
  # --- Phase 4 (shared engine daemon): backend seam + IPC client + event drain ---
  ../services/worker/engine_backend.cpp
  ../services/ipc/ipc_client.cpp
  src/core/engine_events.cpp
  # --- end Phase 4 ---
  src/ui_theme.cpp
  # --- app-wide visual vocabulary + motion language ---
  # kit.cpp is the ONE implementation of card / section header / row / chip / button / progress /
  # status glyph / empty state; the per-workspace helpers forward here. anim.cpp owns the shared
  # easing curves and the continuous-redraw frame request the idle throttle in app.cpp consumes.
  src/ui/anim.cpp
  src/ui/widgets/kit.cpp
  src/ui/widgets/kit_form.cpp
  src/ui/widgets/kit_plot.cpp
  src/ui/widgets/kit_panel.cpp
  src/ui/sim/sim_common.cpp
  src/ui/sim/sim_pump_drive.cpp
  src/ui/tesseract.cpp  # brand mark: live 4D tesseract projection (copilot logo + Appearance preview)
  src/win_chrome.cpp
  src/stb_impl.cpp
  # --- C14: ribbon widgets + command table + icon loader ---
  src/ui/icons.cpp
  src/ui/icons_sdf.cpp  # liquid-glass v2: runtime SDF glyphs + halo (drawIconGlass)
  src/ui/widgets/ribbon.cpp
  src/ui/widgets/sketch_relations_strip.cpp  # Sketch-ribbon existing/add relations strip
  src/ui/widgets/web_view_backend.cpp  # IWebViewBackend factory → CEF, WebView2 or NullWebView
  src/ui/widgets/interwebz.cpp
  src/ui/markdown_doc.cpp            # Markdown files read into blocks (headless)
  src/ui/widgets/markdown_view.cpp   # draws them: the PLM Source control page
  src/ui/ribbon_def.cpp
  # --- end C14 ---
  # --- [parts-plm sources] workspace bodies (parts-port agent appends here) ---
  src/ui/parts/parts_workspace.cpp
  src/ui/parts/parts_widgets.cpp
  src/ui/parts/parts_taxonomy_pane.cpp
  src/ui/parts/parts_filters.cpp
  src/ui/parts/parts_results.cpp
  src/ui/parts/source_problems.cpp
  src/ui/parts/parts_vendors.cpp
  src/ui/parts/parts_saved.cpp
  src/ui/parts/parts_browser_panel.cpp
  src/ui/web_panel.cpp   # "Web" title-bar chip: full-window in-app browser overlay
  src/ui/plm/plm_workspace.cpp
  src/ui/plm/plm_ui.cpp      # names, pictures, people and dates shared by the hub pages
  src/ui/plm/home_page.cpp   # PLM Home page: project state, designs, activity
  src/ui/plm/plm_pages.cpp   # plmDraw*Page implementations (split out of plm_workspace)
  src/ui/plm/plm_state.cpp   # plmInvalidate/plmEnsureOverview/plmProjectName
  src/ui/plm/history_graph.cpp # PLM History page, Graph view: versions, branches, merging
  src/ui/plm/version_lanes.cpp # which lane each version of that graph sits in (headless)
  src/ui/plm/plm_compare.cpp # PLM Compare page: rendered geometry diff of two revisions
  src/ui/plm/plm_quickbar.cpp # per-doc PLM controls (feature-tree badge popover, status-bar presence)
  src/ui/plm/graph_tab.cpp     # PLM Product map page
  src/ui/plm/graph_model.cpp   # PLM Product map model and layout (headless)
  src/ui/plm/graph_changes.cpp  # PLM Product map "what changed since I last looked" (cad_graph_changes + watch overlay)
  src/ui/plm/graph_thumbs.cpp   # PLM pictures of designs (.plm/thumbs cache)
  src/ui/ai/ai_workspace.cpp
  src/ui/ai/agent_dag.cpp        # per-conversation execution trace + canvas
  src/ui/ai/subagents.cpp        # the session's sub-agents + the chat of the one being read
  src/ui/ai/session_overview.cpp # right column: live document, plan, sub-agents, files, usage
  src/ui/ai/doc_preview.cpp     # live picture of an open document (model / drawing / board)
  src/ui/ai/ai_prefs.cpp        # AI workspace UI prefs (document previews)
  src/ui/ai/plan_board.cpp      # editable session plan + ai_vc checkpoints/rollback
  src/ui/ai/rules_authoring.cpp  # Settings->AI->Rules authoring popup (skill/context pack/rule)
  src/ui/reveng/reveng_workspace.cpp  # RE-03 Reverse Engineering workspace shell
  src/ui/firmware/fw_workspace.cpp    # Firmware workspace (projects/build/emulation/trace)
  src/ui/reveng/dim_review.cpp        # RE-22 dim-confirm review + deviation panels
  src/ui/reveng/img_tex.cpp          # RE-08 JPEG/PNG->GL texture (shared by RE-19 gallery)
  src/ui/reveng/image_gallery.cpp    # RE-19 thumbnail grid + drag-drop gallery
  src/ui/reveng/sources_panel.cpp    # RE-30 source-mode entry panel (Scan/Datasheet/Web/Library)
  src/ui/reveng/stage_panels.cpp     # Scale / Model / Deliver stage panels
  src/ui/reveng/reveng_widgets.cpp   # RE-40 shared visual kit (cards/chips/previews/steps)
  # --- end [parts-plm sources] ---
  # --- FsBackend + browser fetch/pick (native + web) ---
  src/core/fs_backend.cpp
  src/core/web_fetch.cpp
  src/core/web_file_pick.cpp
  # --- end FsBackend ---
  ${imgui_SOURCE_DIR}/imgui.cpp
  ${CHUDWARE_IMGUI_DRAW}
  ${imgui_SOURCE_DIR}/imgui_tables.cpp
  src/ui/imgui_widgets_themed.cpp   # imgui_widgets.cpp itself, with the app's highlight, button and arrow shapes
  ${imgui_SOURCE_DIR}/backends/imgui_impl_glfw.cpp
  ${imgui_SOURCE_DIR}/backends/imgui_impl_opengl3.cpp
)
# Dear ImGui test-engine item hooks for the UI audit (CHUDWARE_SHOT=simaudit, CHUDWARE_IDAUDIT=1):
# with IMGUI_ENABLE_TEST_ENGINE ImGui reports every submitted item to the hooks src/ui/ui_audit.cpp
# defines. ImGui and the custom item annotation sites get the define (enum values and hook call
# sites, no struct fields). They belong to Chudware, which also compiles ui_audit.cpp.
# Each hook site is one branch on ImGuiContext::TestEngineHookItems, false outside an active audit.
set_property(SOURCE
  ${imgui_SOURCE_DIR}/imgui.cpp
  ${CHUDWARE_IMGUI_DRAW}
  ${imgui_SOURCE_DIR}/imgui_tables.cpp
  src/ui/imgui_widgets_themed.cpp
  src/ui/widgets/kit.cpp
  src/ui/widgets/kit_panel.cpp
  src/ui/widgets/kit_form.cpp
  src/ui/copilot/cards.cpp
  src/ui/copilot/chat_log.cpp
  src/ui/copilot/settings.cpp
  src/ui/settings_modal.cpp
  src/ui/appearance_common.cpp
  src/ui/property_manager.cpp
  src/ui/command_search.cpp
  src/ui/sim/sim_manager_forms.cpp
  src/ui/sim/sim_manager_flow.cpp
  src/ui/sim/sim_manager_motion.cpp
  src/ui/sim/sim_manager_electronics.cpp
  src/ui/ui_audit.cpp
  APPEND PROPERTY COMPILE_DEFINITIONS IMGUI_ENABLE_TEST_ENGINE)

if(EMSCRIPTEN)
  # Full app under EMSCRIPTEN: same core list, swap IPC transport, stub bootstrap/
  # discovery/spawn, drop glad + camera (browser has no V4L2/MF).
  set(CHUDWARE_WASM_SOURCES ${CHUDWARE_CORE_SOURCES})
  list(APPEND CHUDWARE_WASM_SOURCES
    src/wasm_stubs.cpp
    ../core/util/tweetnacl.c
    ../core/util/randombytes.cpp
    ../services/ipc/ipc_transport_wasm.cpp
    src/ui/reveng/webcam_capture.cpp   # RE-19 widget (uses camera_stub under web)
    src/platform/camera_stub.cpp)
  # Desktop-only TUs that must not enter the wasm link (if present in core list).
  # camera / glad / native IPC / bootstrap are added only on the native branch.
  add_executable(Chudware ${CHUDWARE_WASM_SOURCES})
else()
  # Schedule the long screenshot scenarios early on a fresh Ninja build.
  set(CHUDWARE_SCENARIO_SOURCES
    src/ui/scenarios.cpp
    src/ui/scenarios_ux.cpp
    src/ui/scenarios_ux_cam.cpp
    src/ui/scenarios_ux_commands.cpp
    src/ui/scenarios_ux_properties.cpp
    src/ui/scenarios_ux_recovery.cpp
    src/ui/scenarios_ux_sketch.cpp
    src/ui/scenarios_piping.cpp
    src/ui/scenarios_simclick.cpp
    src/ui/scenarios_simulation.cpp
    src/ui/scenarios_sim_animation.cpp
    src/ui/scenarios_modeling.cpp
    src/ui/scenarios_copilot.cpp
    src/ui/scenarios_agent.cpp
    src/ui/scenarios_settings.cpp
    src/ui/scenarios_selection.cpp
    src/ui/scenarios_ribbon.cpp
    src/ui/scenarios_controls.cpp
    src/ui/scenarios_left_column.cpp
    src/ui/scenarios_nothing_open.cpp
    src/ui/scenarios_ai_page.cpp
    src/ui/scenarios_design_calc.cpp
    src/ui/scenarios_workspace.cpp)
  set(CHUDWARE_NATIVE_SOURCES
    ${CHUDWARE_SCENARIO_SOURCES}
    ${CHUDWARE_CORE_SOURCES}
    src/ui/memsoak_scenario.cpp   # CHUDWARE_SHOT=memsoak GUI memory soak
    src/ui/simvisual_scenario.cpp  # CHUDWARE_SHOT=simvisual study setups and results against the data
    src/ui/docstall_scenario.cpp  # CHUDWARE_SHOT=docstall open + undo/redo frame stalls
    src/ui/sketchstall_scenario.cpp  # CHUDWARE_SHOT=sketchstall sketch + form-pick frame stalls
    src/ui/featuredrag_scenario.cpp  # CHUDWARE_SHOT=featuredrag extrude-arrow drag smoothness
    ../core/util/randombytes.cpp
    ../core/util/tweetnacl.c
    ../core/security/integrity.cpp
    src/core/payload_gate.cpp   # startup payload verification off the first-frame path
    ../core/security/mldsa65.cpp
    ../core/agent/http.cpp
    src/ui/update_prompt.cpp
    src/update/updater.cpp
    src/update/windows_update_helper.cpp
    src/update/windows_update_window.cpp
    src/update/store_update_windows.cpp
    src/update/apply_linux.cpp
    src/update/apply_windows.cpp
    src/update/apply_macos.cpp
    src/bootstrap.cpp
    ../services/ipc/ipc_transport.cpp
    ../services/ipc/ipc_transport_win.cpp
    ../services/ipc/ipc_discovery.cpp
    ../services/ipc/ipc_discovery_win.cpp
    src/ui/reveng/webcam_capture.cpp   # RE-19 webcam widget + coverage overlay
    src/platform/camera_stub.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../extern/glad/src/gl.c)
  if(WIN32 AND CHUDWARE_ENABLE_CEF)
    # The browser's sandbox needs CEF's own small program in front: chudware.exe is that
    # program and loads this as chudware.dll (cmake/cef.cmake).
    add_library(Chudware SHARED ${CHUDWARE_NATIVE_SOURCES})
    # No Chudware_EXPORTS define: the objects stay the same as the executable's.
    set_target_properties(Chudware PROPERTIES DEFINE_SYMBOL "" OUTPUT_NAME chudware)
  else()
    add_executable(Chudware ${CHUDWARE_NATIVE_SOURCES})
  endif()
  if(MSVC)
    # The Windows SDK's C++/WinRT headers use coroutines, which MSVC has only in C++20.
    set_source_files_properties(src/update/store_update_windows.cpp PROPERTIES
      COMPILE_OPTIONS "/std:c++20")
  endif()
endif()

if(CHUDWARE_LTO AND _chudware_ipo_ok)
  set_property(TARGET Chudware PROPERTY INTERPROCEDURAL_OPTIMIZATION ON)
  if(COMMAND chudware_msvc_lto_large_link)
    chudware_msvc_lto_large_link(Chudware)
  endif()
endif()


# Embed the Windows application icon + version info into chudware.exe so File
# Explorer and the taskbar show the brand icon instead of the default. The .rc
# references assets/app.ico (generated by assets/make_logo.py).
if(NOT EMSCRIPTEN)
  if(WIN32)
    if(CHUDWARE_ENABLE_CEF)
      chudware_version_resource(Chudware chudware.dll "Chudware")
    else()
      target_sources(Chudware PRIVATE app.rc)
      chudware_version_resource(Chudware chudware.exe "Chudware")
      # GUI subsystem: Explorer/taskbar/Start launches open no console window. main()
      # stays the entry point, and main.cpp re-attaches the launching shell's console for
      # CLI output when stdio is not already redirected.
      set_target_properties(Chudware PROPERTIES WIN32_EXECUTABLE TRUE)
      if(MSVC)
        target_link_options(Chudware PRIVATE /ENTRY:mainCRTStartup)
      endif()
    endif()
  endif()
  if(WIN32)
    add_executable(chudware-update-helper WIN32
      src/update/windows_update_helper_main.cpp
      src/update/windows_update_helper.cpp
      src/update/windows_update_window.cpp
      ../core/security/integrity.cpp
      ../core/util/randombytes.cpp
      ../core/util/tweetnacl.c)
    target_include_directories(chudware-update-helper PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${CMAKE_CURRENT_SOURCE_DIR}/../core)
    target_compile_definitions(chudware-update-helper PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(chudware-update-helper PRIVATE
      nlohmann_json::nlohmann_json shell32 ole32 bcrypt crypt32 gdi32 user32)
    # Runs from a copy in a temporary directory, away from the installed C++ runtime.
    set_target_properties(chudware-update-helper PROPERTIES
      MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    target_sources(chudware-update-helper PRIVATE ../core/hostd/hostd.rc)  # icon only
    chudware_version_resource(chudware-update-helper chudware-update-helper.exe "Chudware update helper")
    add_dependencies(Chudware chudware-update-helper)
  endif()

  # Native camera backend — one per OS. camera_stub.cpp is always compiled in (it
  # carries CameraBackend::create() and the synthetic fallback), so macOS, which
  # has no AVFoundation backend, needs no extra TU: create() falls through to the
  # stub there. camera_v4l2.cpp is Linux-only and camera_mf.cpp Windows-only.
  if(WIN32)
    target_sources(Chudware PRIVATE src/platform/camera_mf.cpp src/platform/software_gl_windows.cpp)
  elseif(NOT APPLE)
    target_sources(Chudware PRIVATE src/platform/camera_v4l2.cpp)
  endif()
endif()


if(EMSCRIPTEN)
  target_include_directories(Chudware PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/../core
    ${CHUDWARE_GENERATED_INCLUDE_DIR}   # api/chudware_version.h (product semver)
    ${CMAKE_CURRENT_SOURCE_DIR}/../services/worker
    ${CMAKE_CURRENT_SOURCE_DIR}/../services/ipc
    ${stb_SOURCE_DIR}
    ${imgui_SOURCE_DIR}
    ${imgui_SOURCE_DIR}/backends)
  target_compile_definitions(Chudware PRIVATE CHUDWARE_GLES3=1)
  target_link_libraries(Chudware PRIVATE nlohmann_json::nlohmann_json chudware_host_miniz)
  # Assets preloaded at /assets (fonts + icon atlases the full app loads at boot).
  set(_WASM_ASSETS "${CMAKE_CURRENT_SOURCE_DIR}/../assets")
  # Main-thread ImGui with ASYNCIFY frame waits (wasmFrameWait in app.cpp) +
  # pthread pool for engine/WS workers. No PROXY_TO_PTHREAD / OffscreenCanvas.
  target_link_options(Chudware PRIVATE
    "SHELL:--use-port=contrib.glfw3"
    "SHELL:-lwebsocket.js"
    "SHELL:-lidbfs.js"
    "SHELL:-sWASM=1"
    "SHELL:-pthread"
    "SHELL:-sPTHREAD_POOL_SIZE=8"
    "SHELL:-sASYNCIFY"
    "SHELL:-sASYNCIFY_STACK_SIZE=67108864"
    "SHELL:-sSTACK_SIZE=64MB"
    "SHELL:-sTOTAL_STACK=64MB"
    "SHELL:-sDEFAULT_PTHREAD_STACK_SIZE=2097152"
    "SHELL:-sINITIAL_MEMORY=128MB"
    "SHELL:-sALLOW_MEMORY_GROWTH=1"
    "SHELL:-sMAXIMUM_MEMORY=4GB"
    "SHELL:-sMAX_WEBGL_VERSION=2"
    "SHELL:-sMIN_WEBGL_VERSION=2"
    "SHELL:-sFETCH=1"
    "SHELL:-sFULL_ES3=1"
    "SHELL:-sUSE_WEBGL2=1"
    "SHELL:-sEXIT_RUNTIME=0"
    "SHELL:-sEXPORTED_RUNTIME_METHODS=['ccall','cwrap']"
    "SHELL:-sEXPORTED_FUNCTIONS=['_main','_malloc','_free']"
    "SHELL:--shell-file=${CMAKE_CURRENT_SOURCE_DIR}/wasm/shell.html"
    "SHELL:--js-library=${CMAKE_CURRENT_SOURCE_DIR}/wasm/chudware_web_dialogs.js"
    "SHELL:--preload-file=${_WASM_ASSETS}/fonts@/assets/fonts"
    "SHELL:--preload-file=${_WASM_ASSETS}/icons/atlas.json@/assets/icons/atlas.json"
    "SHELL:--preload-file=${_WASM_ASSETS}/icons/atlas_dark.png@/assets/icons/atlas_dark.png"
    "SHELL:--preload-file=${_WASM_ASSETS}/icons/atlas_light.png@/assets/icons/atlas_light.png"
    "SHELL:--preload-file=${_WASM_ASSETS}/logo_icon.png@/assets/logo_icon.png"
    "SHELL:--preload-file=${_WASM_ASSETS}/logo_wordmark.png@/assets/logo_wordmark.png"
    "SHELL:--preload-file=${_WASM_ASSETS}/logo_wordmark_dark.png@/assets/logo_wordmark_dark.png"
    "SHELL:--preload-file=${_WASM_ASSETS}/dict@/assets/dict"
  )
  # Keep expensive runtime diagnostics for debug builds, not the MinSizeRel
  # bundle staged by ./build.sh wasm. Emscripten defaults vary by build type;
  # explicitly turn them off on production links so this never regresses.
  if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    target_link_options(Chudware PRIVATE
      "SHELL:-sASSERTIONS=1"
      "SHELL:-sSTACK_OVERFLOW_CHECK=1")
  else()
    target_link_options(Chudware PRIVATE
      "SHELL:-sASSERTIONS=0"
      "SHELL:-sSTACK_OVERFLOW_CHECK=0")
  endif()
  target_compile_options(Chudware PRIVATE
    "SHELL:--use-port=contrib.glfw3"
    "SHELL:-pthread")
  set_target_properties(Chudware PROPERTIES
    SUFFIX ".html"
    OUTPUT_NAME "Chudware")
  # The Emscripten shell is embedded at LINK time via --shell-file, but that flag is
  # NOT a tracked input — without this, editing shell.html silently fails to relink
  # (stale <title>/boot text ship). Declare it so ninja relinks on shell changes.
  set_property(TARGET Chudware APPEND PROPERTY LINK_DEPENDS
    ${CMAKE_CURRENT_SOURCE_DIR}/wasm/shell.html)
  set_property(TARGET Chudware APPEND PROPERTY LINK_DEPENDS
    ${CMAKE_CURRENT_SOURCE_DIR}/wasm/chudware_web_dialogs.js)
else()
  target_include_directories(Chudware PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/../core
    ${CHUDWARE_GENERATED_INCLUDE_DIR}   # api/chudware_version.h (product semver)
    ${CMAKE_CURRENT_SOURCE_DIR}/../services/worker
    ${CMAKE_CURRENT_SOURCE_DIR}/../services/ipc
    ${stb_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/../extern/glad/include
    ${imgui_SOURCE_DIR}
    ${imgui_SOURCE_DIR}/backends)
  target_link_libraries(Chudware PRIVATE glfw nlohmann_json::nlohmann_json chudware_host_miniz)
  # Output name: the produced binary is "chudware" (lowercase). The cmake/ninja
  # target name stays "Chudware" — build.sh and scripts/gate.sh invoke it by that
  # target name (`ninja ... Chudware`), so only the on-disk filename changes here.
  set_target_properties(Chudware PROPERTIES OUTPUT_NAME "chudware")
  if(WIN32)
    target_link_libraries(Chudware PRIVATE winhttp bcrypt crypt32 ws2_32 windowsapp)  # windowsapp: Store updates
  else()
    find_package(CURL REQUIRED)
    target_link_libraries(Chudware PRIVATE CURL::libcurl)
    if(APPLE)
      target_link_libraries(Chudware PRIVATE "-framework CoreFoundation" "-framework Security")
    else()
      find_package(X11 REQUIRED)
      target_link_libraries(Chudware PRIVATE rt X11::X11)  # shm_open + native EWMH window move/resize
      target_sources(Chudware PRIVATE src/platform/message_window.cpp)  # why a damaged install closes
    endif()
  endif()
endif()

# CEF off-screen browser backend (opt-in). cmake/cef.cmake finds the CEF binary
# distribution, adds the cef_web_view sources + libcef_dll_wrapper, defines
# CHUDWARE_ENABLE_CEF, and registers the mandatory subprocess-helper target. Kept
# out of the default build entirely (no-op when the option is OFF).
if(CHUDWARE_ENABLE_CEF AND NOT EMSCRIPTEN)
  include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/cef.cmake)
elseif(CHUDWARE_ENABLE_WEBVIEW2)
  include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/webview2.cmake)
endif()
if(MSVC)
  target_link_options(Chudware PRIVATE $<$<CONFIG:Release>:/DEBUG:NONE>)
elseif(APPLE)
  target_link_options(Chudware PRIVATE $<$<CONFIG:Release>:-Wl,-x>)
else()
  target_link_options(Chudware PRIVATE $<$<CONFIG:Release>:-Wl,--strip-all>)
endif()

if(APPLE AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(Chudware PRIVATE
    $<$<CONFIG:Release>:-ffunction-sections>
    $<$<CONFIG:Release>:-fdata-sections>)
  target_link_options(Chudware PRIVATE $<$<CONFIG:Release>:-Wl,-dead_strip>)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(Chudware PRIVATE
    $<$<CONFIG:Release>:-ffunction-sections>
    $<$<CONFIG:Release>:-fdata-sections>)
  target_link_options(Chudware PRIVATE $<$<CONFIG:Release>:-Wl,--gc-sections>)
endif()
if(WIN32)
  target_link_libraries(Chudware PRIVATE dwmapi comdlg32 dbghelp shell32 ole32)  # comdlg32: C41 file dialogs; dbghelp: crash stack/minidump; shell32/ole32: reveal-in-Explorer
  # windows.h min/max macros break CEF headers (std::numeric_limits<>::max()) and
  # any other code that uses std::min/std::max — always define NOMINMAX on the host.
  target_compile_definitions(Chudware PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  # Commercial release binaries carry no PDB/debug directory. This is only a
  # speed bump against casual patching, not an anti-tamper claim.
  if(MSVC)
    target_link_options(Chudware PRIVATE $<$<CONFIG:Release>:/OPT:REF /OPT:ICF>)
    # In-process engine calls (CHUDWARE_ENGINE_DAEMON=0) run compile_document on the main thread,
    # past Windows' 1 MB default. 8 MB matches Linux.
    # (chudware.exe of a CEF build gets the same from tools/cef_program.cpp.)
    if(NOT CHUDWARE_ENABLE_CEF)
      target_link_options(Chudware PRIVATE /STACK:8388608)
    endif()
    # The real-UI scenarios instantiate enough JSON code to exceed COFF's section limit.
    set_source_files_properties(${CHUDWARE_SCENARIO_SOURCES} PROPERTIES COMPILE_OPTIONS /bigobj)
    # MSVC 14.51 (VS 2026): UCRT <cmath> is missing C99 float math declarations in the
    # global namespace; force-include the shim on C++ TUs only (see extern/fix_math.h).
    # Do NOT quote the path inside /FI — under Ninja+MSVC the quotes become part of the
    # filename (C1083). Ninja quotes the whole /FI<path> token correctly without them.
    target_compile_options(Chudware PRIVATE
      $<$<COMPILE_LANGUAGE:CXX>:/FI${CMAKE_CURRENT_SOURCE_DIR}/extern/fix_math.h>)
  endif()
endif()

if(WIN32)
  add_executable(chudware-uninstall-helper
    src/update/windows_uninstall_helper.cpp
    ../core/security/integrity.cpp
    ../core/util/randombytes.cpp
    ../core/util/tweetnacl.c)
  target_include_directories(chudware-uninstall-helper PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../core)
  target_compile_definitions(chudware-uninstall-helper PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_link_libraries(chudware-uninstall-helper PRIVATE
    nlohmann_json::nlohmann_json bcrypt crypt32)
  # Runs from a copy in a temporary directory, away from the installed C++ runtime.
  set_target_properties(chudware-uninstall-helper PROPERTIES
    MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  target_sources(chudware-uninstall-helper PRIVATE ../core/hostd/hostd.rc)  # icon only
  chudware_version_resource(chudware-uninstall-helper chudware-uninstall-helper.exe "Chudware uninstall helper")
endif()

set_target_properties(Chudware PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

if(NOT EMSCRIPTEN)
enable_testing()

# Authenticated private worker-control framing/endpoint codec (GL-free).
add_executable(test_worker_control tests/test_worker_control.cpp)
target_include_directories(test_worker_control PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/../services/worker)
target_link_libraries(test_worker_control PRIVATE nlohmann_json::nlohmann_json)
set_target_properties(test_worker_control PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_worker_control COMMAND test_worker_control)

# Online agent_admin_turn routing/result/event contract. jobs.cpp also owns the
# detached launchers; function sections let this GL-free target retain only the
# pure routing helpers under test without linking the desktop/worker runtime.
add_executable(test_agent_job_routing
  tests/test_agent_job_routing.cpp
  src/core/jobs.cpp
  src/core/context_ref.cpp)
target_include_directories(test_agent_job_routing PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${CMAKE_CURRENT_SOURCE_DIR}/../core
  ${CMAKE_CURRENT_SOURCE_DIR}/../services/worker
  ${CMAKE_CURRENT_SOURCE_DIR}/../extern/glad/include
  ${imgui_SOURCE_DIR})
target_link_libraries(test_agent_job_routing PRIVATE nlohmann_json::nlohmann_json)
if(MSVC)
  target_compile_options(test_agent_job_routing PRIVATE /Gy)
  target_link_options(test_agent_job_routing PRIVATE /OPT:REF)
elseif(APPLE)
  target_compile_options(test_agent_job_routing PRIVATE -ffunction-sections -fdata-sections)
  target_link_options(test_agent_job_routing PRIVATE -Wl,-dead_strip)
else()
  target_compile_options(test_agent_job_routing PRIVATE -ffunction-sections -fdata-sections)
  target_link_options(test_agent_job_routing PRIVATE -Wl,--gc-sections)
endif()
set_target_properties(test_agent_job_routing PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_agent_job_routing COMMAND test_agent_job_routing)

# Reading a sub-agent's own chat from its session journal.
add_executable(test_omp_transcript tests/test_omp_transcript.cpp)
target_include_directories(test_omp_transcript PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_omp_transcript PRIVATE nlohmann_json::nlohmann_json)
set_target_properties(test_omp_transcript PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_omp_transcript COMMAND test_omp_transcript)

# The cheap changed-conversation test that decides which transcripts a save compares in full.
add_executable(test_chat_message_snapshot tests/test_chat_message_snapshot.cpp)
target_include_directories(test_chat_message_snapshot PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${CMAKE_CURRENT_SOURCE_DIR}/../core
  ${CMAKE_CURRENT_SOURCE_DIR}/../services/worker
  ${CMAKE_CURRENT_SOURCE_DIR}/../extern/glad/include
  ${imgui_SOURCE_DIR})
target_link_libraries(test_chat_message_snapshot PRIVATE nlohmann_json::nlohmann_json)
set_target_properties(test_chat_message_snapshot PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_chat_message_snapshot COMMAND test_chat_message_snapshot)

# The average output speed beside the composer's context ring, and how it is saved.
add_executable(test_output_speed tests/test_output_speed.cpp)
target_include_directories(test_output_speed PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${CMAKE_CURRENT_SOURCE_DIR}/../core
  ${CMAKE_CURRENT_SOURCE_DIR}/../services/worker
  ${CMAKE_CURRENT_SOURCE_DIR}/../extern/glad/include
  ${imgui_SOURCE_DIR})
target_link_libraries(test_output_speed PRIVATE nlohmann_json::nlohmann_json)
set_target_properties(test_output_speed PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_output_speed COMMAND test_output_speed)

# A deleted chat must be gone from disk, or it comes back at the next start.
add_executable(test_chat_deletion tests/test_chat_deletion.cpp)
target_include_directories(test_chat_deletion PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
find_package(Threads REQUIRED)
target_link_libraries(test_chat_deletion PRIVATE Threads::Threads)
set_target_properties(test_chat_deletion PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_chat_deletion COMMAND test_chat_deletion)

# Which chats may stay in their session files, and that a save leaves those files alone.
add_executable(test_saved_sessions tests/test_saved_sessions.cpp)
target_include_directories(test_saved_sessions PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_saved_sessions PRIVATE nlohmann_json::nlohmann_json Threads::Threads)
set_target_properties(test_saved_sessions PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_saved_sessions COMMAND test_saved_sessions)

# PM field validation, readiness, serialization and unit transitions use the shared
# field implementation without desktop lifecycle/rendering dependencies.
add_executable(test_property_manager
  tests/test_property_manager.cpp
  src/ui/pm_forms.cpp)
target_include_directories(test_property_manager PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${imgui_SOURCE_DIR})
target_link_libraries(test_property_manager PRIVATE nlohmann_json::nlohmann_json)
set_target_properties(test_property_manager PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_property_manager COMMAND test_property_manager)

# The idle frame loop's sleep is a pure rule in anim.h.
add_executable(test_idle_wait tests/test_idle_wait.cpp)
target_include_directories(test_idle_wait PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${imgui_SOURCE_DIR})
set_target_properties(test_idle_wait PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_idle_wait COMMAND test_idle_wait)

add_executable(test_command_capability
  tests/test_command_capability.cpp
  src/ui/ribbon_def.cpp)
target_include_directories(test_command_capability PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${CMAKE_CURRENT_SOURCE_DIR}/../core)
set_target_properties(test_command_capability PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_command_capability COMMAND test_command_capability)

add_executable(test_command_match
  tests/test_command_match.cpp
  src/ui/command_match.cpp
  src/ui/ribbon_def.cpp)
target_include_directories(test_command_match PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${CMAKE_CURRENT_SOURCE_DIR}/../core)
set_target_properties(test_command_match PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_command_match COMMAND test_command_match)

# --- Signed desktop auto-update (GL-free security + semver contract) ---
add_executable(test_updater
  tests/test_updater.cpp
  src/update/updater.cpp
  ../core/security/integrity.cpp
  ../core/security/mldsa65.cpp
  src/update/apply_linux.cpp
  src/update/apply_windows.cpp
  src/update/windows_update_helper.cpp
  src/update/windows_update_window.cpp
  src/update/apply_macos.cpp
  ../core/util/randombytes.cpp
  ../core/util/tweetnacl.c
  ../core/agent/http.cpp)
target_include_directories(test_updater PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${CMAKE_CURRENT_SOURCE_DIR}/../core)
target_link_libraries(test_updater PRIVATE nlohmann_json::nlohmann_json)
if(WIN32)
  target_link_libraries(test_updater PRIVATE winhttp bcrypt crypt32 ws2_32 shell32 ole32 gdi32)
else()
  target_link_libraries(test_updater PRIVATE CURL::libcurl)
  if(APPLE)
    target_link_libraries(test_updater PRIVATE "-framework CoreFoundation" "-framework Security")
  endif()
endif()
set_target_properties(test_updater PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

add_executable(test_security
  tests/test_security.cpp
  ../core/security/integrity.cpp
  ../core/util/randombytes.cpp
  ../core/util/tweetnacl.c)
target_include_directories(test_security PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../core)
target_link_libraries(test_security PRIVATE nlohmann_json::nlohmann_json)
if(WIN32)
  target_link_libraries(test_security PRIVATE bcrypt crypt32)
elseif(APPLE)
  target_link_libraries(test_security PRIVATE "-framework CoreFoundation" "-framework Security")
endif()
set_target_properties(test_security PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_security COMMAND test_security)
add_test(NAME test_updater COMMAND test_updater)
if(CHUDWARE_DEVELOPER_BUILD AND NOT WIN32)
  find_package(Python3 COMPONENTS Interpreter REQUIRED)
  add_test(NAME test_updater_https
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_updater_https.py
            $<TARGET_FILE:test_updater>)
endif()
# --- end signed desktop auto-update ---

# --- RE-07: CameraBackend platform abstraction (V4L2 / MF / stub) ---
add_executable(test_camera_backend
  src/platform/camera_stub.cpp
  src/stb_impl.cpp          # RE-40: V4L2 MJPEG frames decode via stb_image
  tests/test_camera_backend.cpp)
if(WIN32)
  target_sources(test_camera_backend PRIVATE src/platform/camera_mf.cpp)
elseif(NOT APPLE)
  target_sources(test_camera_backend PRIVATE src/platform/camera_v4l2.cpp)
endif()   # macOS: camera_stub.cpp above is the whole backend set
target_include_directories(test_camera_backend PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${CMAKE_CURRENT_SOURCE_DIR}/../core
  ${stb_SOURCE_DIR})
set_target_properties(test_camera_backend PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_camera_backend
  COMMAND test_camera_backend
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")
# Real V4L2 smoke: ctest -R test_camera_backend with CHUDWARE_TEST_CAMERA=1 env set externally
# --- end RE-07 ---

# --- RE-28: 3DGS splat loader + depth-sort test (pure-CPU, no GL context) ---
add_executable(test_splat_renderer
  tests/test_splat_renderer.cpp
  src/render/splat_renderer.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/../extern/glad/src/gl.c)  # glad fn-ptr globals (GL never invoked here)
target_include_directories(test_splat_renderer PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${CMAKE_CURRENT_SOURCE_DIR}/../core
  ${CMAKE_CURRENT_SOURCE_DIR}/../extern/glad/include)
set_target_properties(test_splat_renderer PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_splat_renderer
  COMMAND test_splat_renderer
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/splat_tiny.ply"
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")
# --- end RE-28 ---

# --- RE-21: sparse point-cloud + frusta fixture geometry test (no GL context) ---
# Links only re_points_fixture.cpp (GL-free) + the test driver — no glad/GLFW needed.
add_executable(test_re_points
  src/render/re_points_fixture.cpp
  tests/test_re_points.cpp)
target_include_directories(test_re_points PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${CMAKE_CURRENT_SOURCE_DIR}/../extern/glad/include)
set_target_properties(test_re_points PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_re_points
  COMMAND test_re_points
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")
# --- end RE-21 ---

# --- batched reference-datum overlay geometry: links the REAL ref_datum_geom.cpp (GL-free).
# Guards the batching rewrite: the test replays the OLD per-primitive upload+draw sequence and
# asserts the batch expands to a byte-identical (mode, color, width, vertex) stream, so a future
# edit to the builder cannot silently move a dash, cone or plane border on screen.
add_executable(test_ref_datum_geom
  src/render/ref_datum_geom.cpp
  tests/test_ref_datum_geom.cpp)
target_include_directories(test_ref_datum_geom PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(test_ref_datum_geom PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_ref_datum_geom
  COMMAND test_ref_datum_geom
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")
# --- end datum batch ---

# Where boundary-condition glyphs stand on a face, and which way each one points.
add_executable(test_face_samples
  src/render/face_samples.cpp
  tests/test_face_samples.cpp)
target_include_directories(test_face_samples PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(test_face_samples PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_face_samples COMMAND test_face_samples
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")

# The signs of boundary conditions, and where their callouts go.
add_executable(test_bc_glyphs
  src/render/bc_glyphs.cpp
  src/render/face_samples.cpp
  tests/test_bc_glyphs.cpp)
target_include_directories(test_bc_glyphs PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(test_bc_glyphs PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_bc_glyphs COMMAND test_bc_glyphs
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")

# The viewport's bounded reference-page assembly is GL-free and shared with this test.
add_executable(test_mesh_reference_data tests/test_mesh_reference_data.cpp)
target_include_directories(test_mesh_reference_data PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_mesh_reference_data PRIVATE nlohmann_json::nlohmann_json)
set_target_properties(test_mesh_reference_data PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_mesh_reference_data COMMAND test_mesh_reference_data
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")

# --- copilot session-id allocation: links the REAL conv_ids.cpp (no GL / imgui / AppState).
# Guards the restart-collision data loss: convCounter restarted at 0 every launch and
# re-issued c1, c2, c3… over the transcripts already on disk.
add_executable(test_conv_ids
  src/ui/copilot/conv_ids.cpp
  tests/test_conv_ids.cpp)
target_include_directories(test_conv_ids PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(test_conv_ids PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_conv_ids
  COMMAND test_conv_ids
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")
# --- end session-id allocation ---

# --- composer context-picker chips: links the REAL context_ref.cpp (GL-free). The chip record
# is the turn payload's context_refs element and is persisted with drafts and transcripts.
add_executable(test_context_ref
  src/core/context_ref.cpp
  tests/test_context_ref.cpp)
target_include_directories(test_context_ref PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_context_ref PRIVATE nlohmann_json::nlohmann_json)
set_target_properties(test_context_ref PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_context_ref
  COMMAND test_context_ref
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")

# --- Settings -> AI -> Connect: links the REAL mcp_clients.cpp against a temporary home.
add_executable(test_mcp_clients
  src/core/mcp_clients.cpp
  ../core/util/platform_paths.cpp
  tests/test_mcp_clients.cpp)
target_include_directories(test_mcp_clients PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${CMAKE_CURRENT_SOURCE_DIR}/../core)
target_link_libraries(test_mcp_clients PRIVATE nlohmann_json::nlohmann_json)
set_target_properties(test_mcp_clients PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_mcp_clients
  COMMAND test_mcp_clients
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")

# --- Where the GUI finds the data files a package ships (src/core/runtime_data.h).
add_executable(test_runtime_data tests/test_runtime_data.cpp)
target_include_directories(test_runtime_data PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(test_runtime_data PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_runtime_data
  COMMAND test_runtime_data
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")

# --- ask_user question card: links the REAL ask_answers.cpp (GL-free). Covers suggested-default
# prefill, the RAW answer JSON per kind sent with the `answer` control action, required gating,
# agent.answer folding and the session-file round trip.
add_executable(test_ask_answers
  src/ui/copilot/ask_answers.cpp
  src/ui/settings_model.cpp
  tests/test_ask_answers.cpp)
target_include_directories(test_ask_answers PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_ask_answers PRIVATE nlohmann_json::nlohmann_json)
set_target_properties(test_ask_answers PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_ask_answers
  COMMAND test_ask_answers
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")

# --- Parts Library "could not search" wording: links the REAL source_problems.cpp (GL-free).
add_executable(test_source_problems
  src/ui/parts/source_problems.cpp
  tests/test_source_problems.cpp)
target_include_directories(test_source_problems PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(test_source_problems PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_source_problems
  COMMAND test_source_problems
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")

# --- magic keywords: links the REAL magic_keywords.cpp (GL-free). Covers standalone/punctuation
# hits, embedded-word misses, code-span/fence/markup masking, case sensitivity and the hue sweep.
add_executable(test_magic_keywords
  src/ui/copilot/magic_keywords.cpp
  tests/test_magic_keywords.cpp)
target_include_directories(test_magic_keywords PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(test_magic_keywords PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_magic_keywords
  COMMAND test_magic_keywords
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")

# --- composer spell check: links the REAL spell_check.cpp (+ magic_keywords.cpp for the code
# masking). Covers which words get checked, dictionary lookups, correction ranking, completion
# picks and the shipped en_US/engineering word lists (passed the assets dir).
add_executable(test_spell_check
  src/ui/copilot/spell_check.cpp
  src/ui/copilot/magic_keywords.cpp
  tests/test_spell_check.cpp)
target_include_directories(test_spell_check PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(test_spell_check PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_spell_check
  COMMAND test_spell_check "${CMAKE_CURRENT_SOURCE_DIR}/../assets"
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")

# --- viewport catch-up after tess-less revisions: header-only core/tess_catchup.h (no GL /
# imgui / AppState). Guards the frozen-assembly bug: asm_mate / asm_add_component / pose
# sweeps publish without a mesh and the active viewport never redrew until the turn ended.
add_executable(test_tess_catchup tests/test_tess_catchup.cpp)
target_include_directories(test_tess_catchup PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(test_tess_catchup PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_tess_catchup
  COMMAND test_tess_catchup
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")
# --- end viewport catch-up ---

# The offline catalog is independent of ImGui and the running worker.
add_executable(test_tool_panel_catalog
  src/ui/tool_panel_catalog.cpp
  tests/test_tool_panel_catalog.cpp)
target_include_directories(test_tool_panel_catalog PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(test_tool_panel_catalog PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_tool_panel_catalog COMMAND test_tool_panel_catalog)

# --- OMP worker payload parsing: links the REAL omp_descriptors.cpp (no GL /
# imgui / AppState). Guards sanitized provider descriptors, streamed login URLs,
# session-stats provenance, tool-state rows, and the /compact chat-replacement guard
# (online compaction omits messages — the visible chat must never be wiped).
add_executable(test_omp_descriptors
  src/ui/omp_descriptors.cpp
  tests/test_omp_descriptors.cpp)
target_include_directories(test_omp_descriptors PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_omp_descriptors PRIVATE nlohmann_json::nlohmann_json)
set_target_properties(test_omp_descriptors PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_omp_descriptors
  COMMAND test_omp_descriptors
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")
# --- end OMP payload parsing ---

# --- model registry policy: header-only ui::isLegacyGenerationModel (Claude < 5.1 / GPT < 6
# never offered in a picker). No GL / imgui / AppState.
add_executable(test_model_registry tests/test_model_registry.cpp)
target_include_directories(test_model_registry PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(test_model_registry PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_model_registry
  COMMAND test_model_registry
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")
# --- end model registry policy ---

# --- OMP session recovery: links the REAL omp_session_actions.cpp (no GL /
# imgui / AppState). Guards export / branch / close request params, tolerant
# response parsers, refusal + session_not_live
# triage, and the per-conversation link's JSON round-trip (id/file/health only — the link
# must never duplicate a transcript).
add_executable(test_omp_session_actions
  src/ui/omp_session_actions.cpp
  tests/test_omp_session_actions.cpp)
target_include_directories(test_omp_session_actions PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_omp_session_actions PRIVATE nlohmann_json::nlohmann_json)
set_target_properties(test_omp_session_actions PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_omp_session_actions
  COMMAND test_omp_session_actions
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")
# --- end OMP session recovery ---

# --- AsyncRpc streamed-event channel: links the REAL async_rpc.cpp against a stub
# WorkerClient defined inside the test TU (call/abortPending/dtor only), so the queueing
# rules are the shipped ones. Guards: the 4-arg call() stays event-free, streamed events
# deliver ONLY inside drain() on the calling thread (in order, before their Done), and
# shutdown() drops undelivered callbacks.
add_executable(test_async_rpc
  src/core/async_rpc.cpp
  src/core/doc_mirror.cpp
  tests/test_async_rpc.cpp)
target_include_directories(test_async_rpc PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${CMAKE_CURRENT_SOURCE_DIR}/../services/worker
  ${CMAKE_CURRENT_SOURCE_DIR}/../core)
target_link_libraries(test_async_rpc PRIVATE nlohmann_json::nlohmann_json)
find_package(Threads REQUIRED)
target_link_libraries(test_async_rpc PRIVATE Threads::Threads)
set_target_properties(test_async_rpc PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_async_rpc
  COMMAND test_async_rpc
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")
# --- end AsyncRpc streamed events ---

# Values the frame loop needs from the disk are read on another thread (core/background_read.h).
add_executable(test_background_read tests/test_background_read.cpp)
target_include_directories(test_background_read PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_background_read PRIVATE Threads::Threads)
set_target_properties(test_background_read PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_background_read COMMAND test_background_read)

# How often a provider's model list is asked for again (ui/copilot/model_probe_schedule.h).
add_executable(test_model_probe_schedule tests/test_model_probe_schedule.cpp)
target_include_directories(test_model_probe_schedule PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(test_model_probe_schedule PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_model_probe_schedule COMMAND test_model_probe_schedule)

# The window layout file is written on another thread (core/latest_file_write.h).
add_executable(test_latest_file_write tests/test_latest_file_write.cpp)
target_include_directories(test_latest_file_write PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_latest_file_write PRIVATE Threads::Threads)
set_target_properties(test_latest_file_write PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_latest_file_write COMMAND test_latest_file_write)

# --- WorkerClient daemon-mode long runs: links the REAL worker_client.cpp + engine_backend.cpp
# + IPC client/transport + async_rpc.cpp against an in-process fake hostd on a private socket.
# Guards the 2026-09-27 starvation: an hours-long agent_admin_turn held callMtx_, so a
# worker-routed call on the GUI's single-FIFO st.rpc lane — and every tab-switch doc_activate
# queued behind it — waited out the whole turn. Also: two long runs still never overlap.
# Developer builds only: the fake hostd is reached through CHUDWARE_HOSTD_SOCKET/_BIN, which a
# production client (CHUDWARE_DEVELOPER_BUILD=OFF, the release legs) deliberately ignores in
# favour of the manifest-owned hostd — there it fails "canonical manifest-owned hostd binary
# unavailable" by design. The strict linux-gate (developer build) keeps running it.
if(UNIX AND CHUDWARE_DEVELOPER_BUILD)
  add_executable(test_worker_long_run
    tests/test_worker_long_run.cpp
    src/core/async_rpc.cpp
    src/bootstrap.cpp
    ../services/worker/worker_client.cpp
    ../services/worker/engine_backend.cpp
    ../services/worker/cpp_core.cpp
    ../services/ipc/ipc_client.cpp
    ../services/ipc/ipc_transport.cpp
    ../services/ipc/ipc_discovery.cpp
    ../core/util/platform_paths.cpp
    ../core/security/integrity.cpp
    ../core/util/randombytes.cpp
    ../core/util/tweetnacl.c)
  target_include_directories(test_worker_long_run PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/../services/worker
    ${CMAKE_CURRENT_SOURCE_DIR}/../core
    ${miniz_SOURCE_DIR})
  target_link_libraries(test_worker_long_run PRIVATE
    nlohmann_json::nlohmann_json chudware_host_miniz Threads::Threads ${CMAKE_DL_LIBS})
  if(APPLE)
    target_link_libraries(test_worker_long_run PRIVATE
      "-framework CoreFoundation" "-framework Security")
  endif()
  set_target_properties(test_worker_long_run PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  add_test(NAME test_worker_long_run
    COMMAND test_worker_long_run
    WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")
endif()
# --- end WorkerClient daemon-mode long runs ---

# --- Async tab switch vs the per-frame mirror reconcile: header-only core/switch_hold.h (no
# GL / imgui / AppState). Guards the 2026-09-27 "click a tab, it flashes Loading for a frame,
# then kicks me back to the last part and deselects the tab".
add_executable(test_switch_hold tests/test_switch_hold.cpp)
target_include_directories(test_switch_hold PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(test_switch_hold PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_switch_hold
  COMMAND test_switch_hold
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")
# --- end async tab switch hold ---

# --- Sketch consumption: header-only core/sketch_consumers.h (no GL / imgui / AppState).
# One rule for the FeatureManager (nest a consumed sketch) and the viewport ghosts (don't draw
# it). Guards the 2026-09-29 "extruded part still shows its sketch / looks unmerged".
add_executable(test_sketch_consumers tests/test_sketch_consumers.cpp)
target_include_directories(test_sketch_consumers PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_sketch_consumers PRIVATE nlohmann_json::nlohmann_json)
set_target_properties(test_sketch_consumers PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_sketch_consumers
  COMMAND test_sketch_consumers
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")
# --- end sketch consumption ---

# --- Sketch model-geometry inference: ui/sketch_model_snap.{h,cpp} (no GL / imgui / AppState).
# Guards the 2026-11-07 "the cursor never snaps to the model's vertices / edges / hole centers
# while sketching": candidate table, priority, occlusion probe, and the associative external-ref
# binding of a snap into one ops batch.
add_executable(test_sketch_model_snap
  tests/test_sketch_model_snap.cpp
  src/ui/sketch_model_snap.cpp)
target_include_directories(test_sketch_model_snap PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_sketch_model_snap PRIVATE nlohmann_json::nlohmann_json)
set_target_properties(test_sketch_model_snap PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_sketch_model_snap
  COMMAND test_sketch_model_snap
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")
# --- end sketch model-geometry inference ---

# --- Sketch relation badge placement: ui/sketch_badge_layout.{h,cpp} (ImVec2 only, no context).
add_executable(test_sketch_badge_layout
  tests/test_sketch_badge_layout.cpp
  src/ui/sketch_badge_layout.cpp)
target_include_directories(test_sketch_badge_layout PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${imgui_SOURCE_DIR})
set_target_properties(test_sketch_badge_layout PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_sketch_badge_layout
  COMMAND test_sketch_badge_layout
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")
# --- end sketch relation badge placement ---

# --- CEF metrics spool bound: links the REAL GL/CEF-free filesystem cleanup.
# Exercises both exact Chromium spool directories without loading libcef or a GL context.
add_executable(test_cef_spool_reaper
  src/ui/widgets/cef/cef_spool_reaper.cpp
  tests/test_cef_spool_reaper.cpp)
target_include_directories(test_cef_spool_reaper PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(test_cef_spool_reaper PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_cef_spool_reaper
  COMMAND test_cef_spool_reaper
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")
# --- end CEF metrics spool bound ---

# --- the browser's child processes are really sandboxed (starts the real browser) ---
if(CHUDWARE_ENABLE_CEF)
  chudware_cef_target(test_cef_sandbox
    tests/test_cef_sandbox.cpp src/ui/widgets/cef/cef_headless.cpp)
  set_target_properties(test_cef_sandbox PROPERTIES OUTPUT_NAME cef_sandbox_test)
  chudware_cef_program(test_cef_sandbox cef_sandbox_test "Chudware browser sandbox test")
  add_dependencies(test_cef_sandbox chudware_cef_helper)
  add_test(NAME test_cef_sandbox COMMAND "${CMAKE_BINARY_DIR}/bin/cef_sandbox_test${CMAKE_EXECUTABLE_SUFFIX}"
    WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")
  add_test(NAME test_cef_blocked COMMAND "${CMAKE_BINARY_DIR}/bin/cef_sandbox_test${CMAKE_EXECUTABLE_SUFFIX}" --blocked
    WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")
  set_tests_properties(test_cef_sandbox test_cef_blocked PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77)
endif()
# --- end browser sandbox ---

# --- WebView2 backend against real pages on 127.0.0.1 (skips without the runtime) ---
if(CHUDWARE_ENABLE_WEBVIEW2)
  add_executable(test_webview2_browser tests/test_webview2_browser.cpp)
  target_include_directories(test_webview2_browser PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(test_webview2_browser PRIVATE chudware_webview2 ws2_32)
  set_target_properties(test_webview2_browser PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  add_test(NAME test_webview2_browser COMMAND test_webview2_browser)
  set_tests_properties(test_webview2_browser PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)
endif()
# --- end WebView2 backend ---

# --- Windows title-bar hit-testing: the real WndProc on a window that is never shown ---
if(WIN32)
  add_executable(test_win_chrome src/win_chrome.cpp tests/test_win_chrome.cpp)
  target_include_directories(test_win_chrome PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(test_win_chrome PRIVATE glfw dwmapi)
  set_target_properties(test_win_chrome PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  add_test(NAME test_win_chrome COMMAND test_win_chrome)
  set_tests_properties(test_win_chrome PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
endif()
# --- end title-bar hit-testing ---

add_executable(test_external_open
  tests/test_external_open.cpp
  src/ui/file_dialog.cpp
  src/ui/web_capabilities.cpp)
target_include_directories(test_external_open PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${CMAKE_CURRENT_SOURCE_DIR}/../core)
target_link_libraries(test_external_open PRIVATE Threads::Threads)
if(WIN32)
  target_link_libraries(test_external_open PRIVATE shell32 ole32 comdlg32)
endif()
set_target_properties(test_external_open PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_external_open COMMAND test_external_open)
set_tests_properties(test_external_open PROPERTIES SKIP_RETURN_CODE 77)

# Why a damaged install closes, in a window that needs no installed file and no dialog program.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(test_payload_refusal
    tests/test_payload_refusal.cpp
    src/core/payload_gate.cpp
    src/platform/message_window.cpp
    ../core/security/integrity.cpp
    ../core/util/randombytes.cpp
    ../core/util/tweetnacl.c
    ../extern/glad/src/gl.c
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_glfw.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_opengl3.cpp)
  target_include_directories(test_payload_refusal PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/../core
    ${CMAKE_CURRENT_SOURCE_DIR}/../extern/glad/include
    ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends)
  # A developer build passes the check without looking.
  target_compile_options(test_payload_refusal PRIVATE -UCHUDWARE_DEVELOPER_BUILD)
  target_link_libraries(test_payload_refusal PRIVATE
    glfw X11::X11 nlohmann_json::nlohmann_json Threads::Threads ${CMAKE_DL_LIBS})
  set_target_properties(test_payload_refusal PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  find_program(CHUDWARE_XVFB_RUN xvfb-run)
  if(CHUDWARE_XVFB_RUN)
    add_test(NAME test_payload_refusal COMMAND "${CHUDWARE_XVFB_RUN}" -a $<TARGET_FILE:test_payload_refusal>)
  else()
    add_test(NAME test_payload_refusal COMMAND test_payload_refusal)
  endif()
  set_tests_properties(test_payload_refusal PROPERTIES TIMEOUT 120)
endif()

# Dialog helpers are optional on portal-based Linux desktops. Use the system
# GIO library for the session bus without pulling GTK into the renderer.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  find_package(PkgConfig QUIET)
  if(PkgConfig_FOUND)
    pkg_check_modules(CHUDWARE_GIO QUIET IMPORTED_TARGET gio-2.0>=2.64)
  endif()
  if(TARGET PkgConfig::CHUDWARE_GIO)
    find_program(CHUDWARE_DBUS_DAEMON dbus-daemon)
    if(CHUDWARE_DBUS_DAEMON)
      add_executable(test_file_portal tests/test_file_portal.cpp src/ui/file_dialog.cpp)
      target_include_directories(test_file_portal PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/../core)
      target_compile_definitions(test_file_portal PRIVATE CHUDWARE_WITH_FILE_PORTAL)
      target_link_libraries(test_file_portal PRIVATE PkgConfig::CHUDWARE_GIO Threads::Threads)
      set_target_properties(test_file_portal PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
      add_test(NAME test_file_portal COMMAND test_file_portal)
      set_tests_properties(test_file_portal PROPERTIES TIMEOUT 30)
    endif()
    foreach(_target Chudware test_external_open)
      target_link_libraries(${_target} PRIVATE PkgConfig::CHUDWARE_GIO)
      target_compile_definitions(${_target} PRIVATE CHUDWARE_WITH_FILE_PORTAL)
    endforeach()
  endif()
endif()

add_executable(test_graph_thumbnail
  tests/test_graph_thumbnail.cpp
  src/stb_impl.cpp)
target_include_directories(test_graph_thumbnail PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${miniz_SOURCE_DIR}
  ${stb_SOURCE_DIR})
target_link_libraries(test_graph_thumbnail PRIVATE chudware_host_miniz)
set_target_properties(test_graph_thumbnail PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_graph_thumbnail COMMAND test_graph_thumbnail)

add_executable(test_graph_model
  tests/test_graph_model.cpp
  src/ui/plm/graph_model.cpp)
target_include_directories(test_graph_model PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(test_graph_model PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_graph_model COMMAND test_graph_model)

add_executable(test_markdown_doc
  tests/test_markdown_doc.cpp
  src/ui/markdown_doc.cpp)
target_include_directories(test_markdown_doc PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(test_markdown_doc PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_markdown_doc COMMAND test_markdown_doc)

add_executable(test_aicm_bounds
  tests/test_aicm_bounds.cpp
  src/render/aicm_loader.cpp
  ../core/util/aicm_handoff.cpp)
target_include_directories(test_aicm_bounds PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${CMAKE_CURRENT_SOURCE_DIR}/../core)
target_link_libraries(test_aicm_bounds PRIVATE Threads::Threads)
if(UNIX AND NOT APPLE)
  target_link_libraries(test_aicm_bounds PRIVATE rt)
endif()
set_target_properties(test_aicm_bounds PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_aicm_bounds COMMAND test_aicm_bounds
  "${CMAKE_CURRENT_SOURCE_DIR}/../contracts/fixtures/box.aicm")

add_executable(test_buffer_batch tests/test_buffer_batch.cpp)
target_include_directories(test_buffer_batch PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(test_buffer_batch PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_buffer_batch COMMAND test_buffer_batch)

add_executable(test_cef_trace_bounds tests/test_cef_trace_bounds.cpp)
target_include_directories(test_cef_trace_bounds PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${CMAKE_CURRENT_SOURCE_DIR}/../services/ipc)
target_link_libraries(test_cef_trace_bounds PRIVATE Threads::Threads)
if(WIN32)
  target_link_libraries(test_cef_trace_bounds PRIVATE advapi32)
endif()
set_target_properties(test_cef_trace_bounds PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_cef_trace_disabled COMMAND test_cef_trace_bounds --disabled)
add_test(NAME test_cef_trace_explicit_opt_in COMMAND test_cef_trace_bounds --not-opted-in)
add_test(NAME test_cef_trace_bounds COMMAND test_cef_trace_bounds --enabled)

# --- copilot agent-authored text sanitizers: links the REAL agent_text.cpp (no GL / imgui /
# AppState). Guards two live chat defects: tool-call cards printing the opaque engine doc id
# ("doc-cpp00000039") where the part's name belongs, and U+2192 arrows from the Python harness
# rendering as notdef '?' because the atlas table (src/ui/glyph_ranges.h) never requests the
# arrows block. Both sides read that one header-only table (no source edits needed).
add_executable(test_agent_text
  src/ui/copilot/agent_text.cpp
  tests/test_agent_text.cpp)
target_include_directories(test_agent_text PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(test_agent_text PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_agent_text
  COMMAND test_agent_text
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")
# --- end agent-authored text sanitizers ---

# --- layout survives minimizing on Windows (real ImGui context, no window, no GL) ---
add_executable(test_restored_layout
  ${imgui_SOURCE_DIR}/imgui.cpp
  ${imgui_SOURCE_DIR}/imgui_draw.cpp
  ${imgui_SOURCE_DIR}/imgui_tables.cpp
  ${imgui_SOURCE_DIR}/imgui_widgets.cpp
  tests/test_restored_layout.cpp)
target_include_directories(test_restored_layout PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${imgui_SOURCE_DIR})
set_target_properties(test_restored_layout PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_restored_layout COMMAND test_restored_layout)
# --- end minimize layout ---
# --- a wrapped line never splits a number (real ImGui font, no window, no GL) ---
add_executable(test_number_wrap
  ${imgui_SOURCE_DIR}/imgui.cpp
  ${CHUDWARE_IMGUI_DRAW}
  ${imgui_SOURCE_DIR}/imgui_tables.cpp
  ${imgui_SOURCE_DIR}/imgui_widgets.cpp
  tests/test_number_wrap.cpp)
target_include_directories(test_number_wrap PRIVATE ${imgui_SOURCE_DIR})
set_target_properties(test_number_wrap PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_number_wrap COMMAND test_number_wrap)
# --- end number wrap ---
# --- provider refusal recogniser: links the REAL provider_stop.cpp (no GL / imgui / AppState).
# Guards the demo's spent Claude allowance reaching the chat as "stopped: unknown / 429 {...}".
add_executable(test_provider_stop
  src/ui/copilot/provider_stop.cpp
  tests/test_provider_stop.cpp)
target_include_directories(test_provider_stop PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_provider_stop PRIVATE nlohmann_json::nlohmann_json)
set_target_properties(test_provider_stop PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_provider_stop
  COMMAND test_provider_stop
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")
# --- end provider refusal recogniser ---

# --- composer prelude usage-ring selection (GL-free, header-only rule) ---
# Guards the reported "cluttered" prelude row: a windowless lifetime "Total quota" ring used to
# ride between the rolling window ring and the context gauge purely because it came first in
# catalog order. Rolling windows are actionable and win; a total only shows when alone.
add_executable(test_usage_rings
  tests/test_usage_rings.cpp)
target_include_directories(test_usage_rings PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${imgui_SOURCE_DIR})
set_target_properties(test_usage_rings PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_usage_rings
  COMMAND test_usage_rings
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")
# --- end composer prelude usage-ring selection ---

# --- composer hard-break tracking (GL-free) ---
# Guards the bug where Alt/Shift+Enter appeared to do nothing: the composer's hand-rolled word
# wrapper flattens every '\n' to reflow from an idempotent source, so a break the user typed
# was erased on their next keystroke. The offsets live out-of-band and must survive inserts,
# deletes and pastes elsewhere in the buffer — that shifting is what this test pins down.
add_executable(test_text_wrap
  src/ui/copilot/text_wrap.cpp
  tests/test_text_wrap.cpp)
target_include_directories(test_text_wrap PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(test_text_wrap PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_text_wrap
  COMMAND test_text_wrap
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")
# --- end composer hard-break tracking ---

# --- inline-image marker helpers (GL-free, header-only) ---
# The Sessions list and the session-title derivation share stripInlineImageMarkers(): a raw
# "[Image #1]" in a title is a placeholder, not words. Pure string logic, pinned here.
add_executable(test_inline_image_refs
  tests/test_inline_image_refs.cpp)
target_include_directories(test_inline_image_refs PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(test_inline_image_refs PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_inline_image_refs
  COMMAND test_inline_image_refs
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")
# --- end inline-image marker helpers ---

# --- tool-call human phrasing + grouping (GL-free) ---
# The chat transcript used to print the raw MCP symbol ("Doing . add_features") and stack one
# card per call, so a repair loop read as a wall of identical rows. tool_phrase.cpp turns a
# (tool, target, ok) triple into the sentence the card shows and the key consecutive calls are
# grouped by; both are pure string logic, so they are pinned here rather than eyeballed in the
# running GUI.
add_executable(test_tool_phrase
  src/ui/copilot/tool_phrase.cpp
  tests/test_tool_phrase.cpp)
target_include_directories(test_tool_phrase PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(test_tool_phrase PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_tool_phrase
  COMMAND test_tool_phrase
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")
# --- end tool-call human phrasing ---

# --- pasted-image attachment naming (GL-free) ---
# Ctrl+V in the composer writes the clipboard bitmap to a file whose name and location the
# rest of the app then trusts. The platform clipboard read cannot be unit-tested here, but the
# naming, the image-extension predicate and the cache-directory layout can — and a bad name is
# exactly what silently strands an attachment or lets it escape the cache dir.
add_executable(test_clipboard_image
  src/ui/clipboard_image.cpp
  tests/test_clipboard_image.cpp)
target_compile_definitions(test_clipboard_image PRIVATE CHUDWARE_CLIPBOARD_IMAGE_TEST=1)
target_include_directories(test_clipboard_image PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${CMAKE_CURRENT_SOURCE_DIR}/../core)
set_target_properties(test_clipboard_image PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_clipboard_image
  COMMAND test_clipboard_image
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")
# --- end pasted-image attachment naming ---

# --- copying a chat message with its pictures ---
add_executable(test_message_clipboard
  src/ui/copilot/message_clipboard.cpp
  src/stb_impl.cpp
  tests/test_message_clipboard.cpp)
target_include_directories(test_message_clipboard PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${stb_SOURCE_DIR})
if(WIN32)
  target_link_libraries(test_message_clipboard PRIVATE user32 shell32)
endif()
set_target_properties(test_message_clipboard PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_message_clipboard
  COMMAND test_message_clipboard
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")
# --- end copying a chat message with its pictures ---

# --- transcript context estimate (GL-free) ---
# The context meter has to answer "what will continuing this session cost me?" for a transcript
# that has not been sent yet (a restored session, or a fresh app start), where no provider has
# reported a token count. That is an ESTIMATE, and an estimate that silently drifts from reality
# is worse than none — so the counting rules are pinned here rather than eyeballed in the GUI.
add_executable(test_context_estimate
  src/ui/copilot/context_estimate.cpp
  tests/test_context_estimate.cpp)
target_include_directories(test_context_estimate PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(test_context_estimate PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_context_estimate
  COMMAND test_context_estimate
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")
# --- end transcript context estimate ---

# --- streamed-delta row routing (GL-free) ---
# A turn is ONE ordered column, so which box a streamed delta joins decides where its text
# lands on screen. Two earlier attempts at "the second thinking block renders above the
# sentence before it" failed because the rules were eyeballed in the running GUI; they are
# pinned here instead, including the counter-pressure (an empty channel flush must NOT split
# one reasoning stream into several boxes).
add_executable(test_stream_rows
  src/ui/copilot/stream_rows.cpp
  tests/test_stream_rows.cpp)
target_include_directories(test_stream_rows PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(test_stream_rows PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_stream_rows
  COMMAND test_stream_rows
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")
# --- end streamed-delta row routing ---

# --- CAM mirror parsing/timing + simulation-field mesh conversion (GL-free) ---
# Links the real mirror implementation only. These contracts drive viewport overlays and the
# integrated operation editor but require neither a renderer nor a running engine daemon.
add_executable(test_cam_mirror
  src/ui/cam/cam_mirror.cpp
  tests/test_cam_mirror.cpp)
target_include_directories(test_cam_mirror PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_cam_mirror PRIVATE
  nlohmann_json::nlohmann_json)
set_target_properties(test_cam_mirror PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_cam_mirror
  COMMAND test_cam_mirror
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")
# --- end CAM mirror parsing/timing + simulation-field mesh conversion ---

add_executable(test_label_layout tests/test_label_layout.cpp)
target_include_directories(test_label_layout PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${imgui_SOURCE_DIR})
add_test(NAME test_label_layout COMMAND test_label_layout)

add_executable(test_pipe_geom src/ui/sim/pipe_geom.cpp tests/test_pipe_geom.cpp)
target_include_directories(test_pipe_geom PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_pipe_geom PRIVATE nlohmann_json::nlohmann_json)
add_test(NAME test_pipe_geom COMMAND test_pipe_geom)

add_executable(test_scalar_probe tests/test_scalar_probe.cpp)
target_include_directories(test_scalar_probe PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME test_scalar_probe COMMAND test_scalar_probe)

# Animated results: what a frame shows against the solved field, and the files an export writes.
add_executable(test_sim_animation
  src/platform/pipe_process.cpp
  src/stb_impl.cpp
  src/ui/sim/film_writer.cpp
  tests/test_sim_animation.cpp)
target_include_directories(test_sim_animation PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${CMAKE_CURRENT_SOURCE_DIR}/../core ${stb_SOURCE_DIR})
set_target_properties(test_sim_animation PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_sim_animation COMMAND test_sim_animation
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")

# Every settings form: no stored value may be lost or hidden, and an edit changes one value.
add_executable(test_settings_model
  src/ui/settings_model.cpp
  tests/test_settings_model.cpp)
target_include_directories(test_settings_model PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_settings_model PRIVATE nlohmann_json::nlohmann_json)
set_target_properties(test_settings_model PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_settings_model COMMAND test_settings_model
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")

add_executable(test_sim_topology
  src/ui/sim_topology.cpp
  src/ui/sim_topology_bc.cpp
  tests/test_sim_topology.cpp)
target_compile_definitions(test_sim_topology PRIVATE CHUDWARE_SIM_TOPOLOGY_MODEL_ONLY=1)
target_include_directories(test_sim_topology PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${CMAKE_CURRENT_SOURCE_DIR}/../core)
target_link_libraries(test_sim_topology PRIVATE nlohmann_json::nlohmann_json)
set_target_properties(test_sim_topology PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_sim_topology COMMAND test_sim_topology
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")

# Feature history of an assembly's parts, read from their files. The test stands in for anim.cpp.
add_executable(test_feature_tree_nested
  src/ui/feature_tree_nested.cpp
  tests/test_feature_tree_nested.cpp)
target_include_directories(test_feature_tree_nested PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${CMAKE_CURRENT_SOURCE_DIR}/../core ${imgui_SOURCE_DIR})
target_link_libraries(test_feature_tree_nested PRIVATE nlohmann_json::nlohmann_json chudware_host_miniz)
set_target_properties(test_feature_tree_nested PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_feature_tree_nested COMMAND test_feature_tree_nested
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")

add_executable(test_loose_note tests/test_loose_note.cpp)
target_include_directories(test_loose_note PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_loose_note PRIVATE nlohmann_json::nlohmann_json)
set_target_properties(test_loose_note PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_loose_note COMMAND test_loose_note
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")

add_executable(test_vibration_limits tests/test_vibration_limits.cpp)
target_include_directories(test_vibration_limits PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_vibration_limits PRIVATE nlohmann_json::nlohmann_json)
set_target_properties(test_vibration_limits PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_vibration_limits COMMAND test_vibration_limits
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")

add_executable(test_saved_result tests/test_saved_result.cpp)
target_include_directories(test_saved_result PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_saved_result PRIVATE nlohmann_json::nlohmann_json)
target_compile_definitions(test_saved_result PRIVATE
  CHUDWARE_OLD_STUDIES="${CMAKE_CURRENT_SOURCE_DIR}/../testdata/fixtures/sim/studies_0_3_11.json")
set_target_properties(test_saved_result PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_saved_result COMMAND test_saved_result
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")

add_executable(test_version_lanes tests/test_version_lanes.cpp src/ui/plm/version_lanes.cpp)
target_include_directories(test_version_lanes PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(test_version_lanes PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_version_lanes COMMAND test_version_lanes
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")

add_executable(test_legend_layout tests/test_legend_layout.cpp)
target_include_directories(test_legend_layout PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(test_legend_layout PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME test_legend_layout COMMAND test_legend_layout
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")

# Windows: the shipped programs use UTF-8 as their code page (applied at the end of this file).
include(${CMAKE_CURRENT_SOURCE_DIR}/../cmake/ChudwareUtf8Manifest.cmake)
chudware_add_utf8_manifest_test(test_utf8_manifest
  Chudware chudware-update-helper chudware-uninstall-helper)

# Label native tests and create suite-specific build targets.
include(${CMAKE_CURRENT_SOURCE_DIR}/../cmake/ChudwareTestSuites.cmake)
chudware_apply_test_suites(host)

# Real-GL picking and mesh-cache checks, with no engine session.
add_executable(profile_viewport
  ../tools/profile_viewport.cpp
  src/renderer.cpp
  src/core/frame_stats.cpp
  src/render/ref_datum_geom.cpp
  src/render/buffer_batch.cpp
  src/render/id_pass.cpp
  ../extern/glad/src/gl.c)
target_include_directories(profile_viewport PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${CMAKE_CURRENT_SOURCE_DIR}/src/render
  ${CMAKE_CURRENT_SOURCE_DIR}/../extern/glad/include
  ${imgui_SOURCE_DIR}
  ${stb_SOURCE_DIR})
target_link_libraries(profile_viewport PRIVATE glfw nlohmann_json::nlohmann_json)
set_target_properties(profile_viewport PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

# Copy brand/font assets next to the exe so the GUI can load them at runtime.
add_custom_command(TARGET Chudware POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_directory
          "${CMAKE_CURRENT_SOURCE_DIR}/../assets"
          "$<TARGET_FILE_DIR:Chudware>/assets"
  COMMENT "Copying assets next to chudware.exe")
# The engine's materials registry; chudware-hostd points the engine at this copy.
add_custom_command(TARGET Chudware POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          "${CMAKE_CURRENT_SOURCE_DIR}/../core/data/materials/registry.json"
          "$<TARGET_FILE_DIR:Chudware>/assets/materials/registry.json"
  COMMENT "Copying the materials registry next to chudware.exe")
# The CAM starter machining library; chudware-hostd points the engine at this copy.
add_custom_command(TARGET Chudware POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          "${CMAKE_CURRENT_SOURCE_DIR}/../core/data/cam/library.json"
          "$<TARGET_FILE_DIR:Chudware>/assets/cam/library.json"
  COMMENT "Copying the CAM starter library next to chudware.exe")
# The pinned helper programs (core/util/managed_tools.cpp puts their folders on PATH).
add_custom_command(TARGET Chudware POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          "${CMAKE_CURRENT_SOURCE_DIR}/../services/installer/tools.lock.json"
          "$<TARGET_FILE_DIR:Chudware>/assets/tools.lock.json"
  COMMENT "Copying the helper program list next to chudware.exe")
# The native SolidWorks/Parasolid reader (core/doc/sldprt_native.cpp looks for <exe dir>/sldprt).
add_custom_command(TARGET Chudware POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_directory
          "${CMAKE_CURRENT_SOURCE_DIR}/../extern/sldprt"
          "$<TARGET_FILE_DIR:Chudware>/sldprt"
  COMMENT "Copying the native SolidWorks reader next to chudware.exe")

chudware_apply_utf8_manifest()

endif()  # NOT EMSCRIPTEN (native tests + asset copy)
