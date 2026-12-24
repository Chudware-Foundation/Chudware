// The renderer's parts of a loaded document or result plot (app_state.cpp).
#pragma once

#include <vector>

#include "../renderer.h"

struct AppState;

// Takes the arrays of the shown field out of `doc`, which must stay alive until setMeshes has
// the parts. includeFields = false leaves the result fields and lines out.
std::vector<Renderer::PartMesh> rendererPartsFromDoc(const AppState& st, render::DocMesh& doc,
                                                     bool includeFields = true);
