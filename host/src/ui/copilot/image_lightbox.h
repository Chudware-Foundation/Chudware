#pragma once
#include <string>
#include "imgui.h"
struct AppState;
namespace ui {
namespace copilot {
// Call once at load time, before interactive work can exhaust the browser pthread pool.
// Image requests never create a worker lazily.
void initImageLoader();
// Background decode + bounded GL-thread LRU. Pending images return 0 and schedule another frame.
// `outLoading`, when given, tells a first decode that is still running (true) from an image
// that could not be decoded (false).
ImTextureID asyncImageTexture(const std::string& path, int maxEdge, int* outW, int* outH,
                              bool* outLoading = nullptr);
// Release textures of images not drawn for a while (at most one sweep per second). GL thread;
// drawImageLightbox runs it every frame.
void trimImageCache();
}
// Draw a square thumbnail of `path` at `sizePx`, falling back to a generic
// glyph/box when the image cannot be loaded. Returns true when CLICKED.
bool attachmentThumbnail(const std::string& path, float sizePx);
// Draw an aspect-preserving sent-message preview within the supplied bounds.
// Uses the thumbnail/viewer's texture cache; returns true when CLICKED.
bool attachmentImagePreview(const std::string& path, float maxWidth, float maxHeight);
// Request the full-size viewer for `path`. Safe to call any frame.
void openImageLightbox(const std::string& path);
// The image the viewer is showing; empty when it is closed.
std::string imageLightboxPath();
// Draw the viewer if one is open, and trim idle image textures. Call ONCE per frame, late, from
// the copilot panel. Handles Esc / click-outside / a close button internally.
void drawImageLightbox(AppState& st);
}
