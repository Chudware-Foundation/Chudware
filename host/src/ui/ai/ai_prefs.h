// AI workspace UI preferences — config.json-backed knobs for the AI page and the chat transcript.
// Persisted under agent.ui_* (same load-modify-write pattern as agent.max_subagent_depth).
// Every accessor is cached (one config.json read per process, invalidated by its setter), so
// per-frame reads are cheap.
#pragma once

namespace ui {

// The session overview shows a live preview of the open document. Default true; when false it
// names the document only.
bool aiDocPreviews();
void setAiDocPreviews(bool on);

// ---- chat transcript display (Settings -> AI -> Behavior "Chat display") -------------------
// Read from per-frame draw code for EVERY activity row — the cached accessors make that cheap.

// How much of a tool call the transcript shows.
//   0 = simplified  — human sentence only; no raw JSON, no engine ids, no latency
//   1 = normal      — human sentence + expandable raw drawer (default)
//   2 = diagnostic  — everything expanded-capable: raw args, engine doc ids, latency, digests
// Default 1.
int  chatToolDetail();
void setChatToolDetail(int v);

// Animate thinking/tool boxes closing when the next step starts (vs. snapping shut). Default true.
bool chatCollapseAnim();
void setChatCollapseAnim(bool on);

// Fold consecutive calls of the SAME tool into one grouped card. Default true.
bool chatGroupToolCalls();
void setChatGroupToolCalls(bool on);

// Show the agent's own render images inline in the transcript and the Artifacts panel.
// Default true.
bool chatShowRenders();
void setChatShowRenders(bool on);

// Substitute engine doc ids ("doc-camera-eye") with the document's human name in agent text.
// Off => raw ids are left verbatim (diagnostic). Default true.
bool chatHumanizeDocIds();
void setChatHumanizeDocIds(bool on);

}  // namespace ui
