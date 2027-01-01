// PLM Project Hub — Product map: how the files of a project are built from each other.
//
// Draws the model in graph_model.h as cards in columns, from finished products on the left
// to single parts and their drawings on the right. Data comes from cad_graph_get
// (contracts/cad_graph.md); the page hides itself when the service does not offer it.
#pragma once

#include <string>

struct AppState;

namespace ui {

// False once the worker answered unknown_method / not_implemented for cad_graph_*.
bool plmGraphAvailable();

// True once the map is loaded and the pictures on it are in (headless capture).
bool plmGraphLoaded();

// Drop everything cached when the active project folder changes (called by the shell).
void plmGraphOnProjectChanged();

// Load the map in the background while another page is showing, so it opens filled in.
void plmGraphPrefetch(AppState& st);

// Page body for PlmPage::Graph.
void plmDrawGraphPage(AppState& st);

// Select a file by name, path or id and bring it into view, now or once the map is loaded.
void plmGraphFocus(const std::string& query);

}  // namespace ui
