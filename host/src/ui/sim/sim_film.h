// Export of an animated result: the dialog, and the job that draws the frames at the chosen size
// and hands them to FilmWriter. The job owns all it needs, so the user can go on working, change
// the study or close the document while it runs.
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "../../renderer.h"
#include "film_labels.h"
#include "film_writer.h"
#include "sim_animation_model.h"

struct AppState;

namespace ui::simanim {

// The solved states of a transient temperature run, on the vertices of the plot.
struct States {
    std::vector<std::vector<float>> values;
    std::vector<float> solved;  // the field the plot shows when nothing plays
    float lo = 0.0f, hi = 1.0f; // over all states
};

// What is drawn, fixed when the export dialog opens.
struct Film {
    Clip clip;
    double seconds = 4.0;      // suggested length
    double stillPhase = 1.0;   // moment a single picture shows
    std::string name;          // suggested file name
    FilmCaption caption;       // title, legend, and the notes the user can leave out
    std::string always;        // said in every picture ("" = nothing to say)
    std::function<std::string(const Pose&)> live;

    std::function<std::vector<Renderer::PartMesh>(int state)> parts;  // Motion: per state; else once
    std::shared_ptr<const States> states;
    bool safetyFactor = false, colours = false, meshEdges = false, restOutline = true;
    float deformScale = 0.0f;
    float yaw = 0.0f, pitch = 0.0f, viewHalfHeight = 1.0f;
    Vec3 viewCenter;
    int cuts = 0;  // section planes of the viewport
    float cutNormals[3][3] = {}, cutOffsets[3] = {};
};

struct FilmOptions {
    FilmFormat format = FilmFormat::Mp4;
    int width = 1920, height = 1080;
    double seconds = 4.0;
    int fps = 30;
    enum Background { Light, Dark, Transparent } background = Light;
    bool legend = true, title = true, notes = true;
    bool asInViewport = false;  // false = the whole part, in every pose
};

void openFilmDialog(Film film);
// False with the reason when it cannot start. One export runs at a time.
bool startFilm(AppState& st, const Film& film, const FilmOptions& options, const std::string& path,
               std::string& why);
bool filmRunning();
void cancelFilm();
// Once per UI frame, outside any window: dialog, progress, and the next pictures.
void tickFilm(AppState& st);
// Before the GL context goes away.
void shutdownFilm();

}  // namespace ui::simanim
