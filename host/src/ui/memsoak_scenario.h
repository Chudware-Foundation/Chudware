// CHUDWARE_SHOT=memsoak: a long scripted GUI session that samples the host process's memory.
//
// Each iteration opens a new part tab, builds a box + cylinder through the real worker, shows the
// rebuilt mesh for a few frames and closes the tab ("docs" phase), then appends a synthetic agent
// turn to the active chat through the real event fold: streamed thinking/output deltas, tool rows
// with multi-KB argument previews and image artifacts, and a user message with two pasted images
// ("chat" phase). Every CHUDWARE_MEMSOAK_CONV_EVERY iterations it starts a new conversation. After
// each iteration settles it records private bytes / working set (Windows) or anonymous, shared and
// swapped pages / RSS (Linux) plus the app's own counts, and writes report.json with the growth per
// iteration over the second half.
//
// With CHUDWARE_MEMSOAK_FILES="a.step+|b.kicad_pcb" it opens these files instead, each in its own
// tab, saves the chats, visits every tab, closes them all and trims the heap, with one sample after
// each step. "|" alone measures the app with nothing open.
//
// Env: CHUDWARE_MEMSOAK_ITERS (default 40), CHUDWARE_MEMSOAK_PHASES ("docs,chat"; add "noimg"
// for text-only turns), CHUDWARE_MEMSOAK_CONV_EVERY (default 5), CHUDWARE_MEMSOAK_OUT (report +
// images directory, default $CHUDWARE_REPO/scratch/memsoak). Use private HOME/APPDATA/XDG/
// CHUDWARE_SESSIONS_DIR and CHUDWARE_ENGINE_DAEMON=0 or a private CHUDWARE_INSTANCE_KEY: the chat
// phase persists sessions. tools/memprof/gui_soak.py runs it isolated and prints the summary.
#pragma once

struct AppState;

namespace ui {

// Advance the soak (no-op unless CHUDWARE_SHOT=memsoak). Once per frame before NewFrame().
void memSoakTick(AppState& st);
// After rendering: swap, and on completion write the report. True when the soak owns the frame;
// breakLoop is set once the report is written.
bool memSoakEndFrame(AppState& st, bool& breakLoop);

}  // namespace ui
