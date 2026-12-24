// Playback of a finished result in the viewport: the card in the results panel, the line under the
// part that says what a frame is, and the hand-over to the exporter (sim_film.h).
// One per SimManager. The numbers behind a frame are in sim_animation_model.h.
#pragma once

#include <memory>
#include <string>

#include "imgui.h"

#include "../../result_ramp.h"
#include "sim_animation_model.h"

struct AppState;

namespace ui {

struct Study;
namespace simscene { struct ViewportCtx; }

namespace simanim {

struct Film;
struct States;

class Player {
public:
    // Every frame, after the result view is in place; `shown` is the study it shows, or null.
    void sync(AppState& st, const Study* shown);
    void drawCard(AppState& st, const Study& s);
    void drawNote(const AppState& st, const simscene::ViewportCtx& vp, ImDrawList* dl) const;

    // The viewport shows a moment of the animation and not the result as solved.
    bool active() const { return active_; }
    void stop() { active_ = playing_ = false; }
    // Scripted use: pause at this phase; `film` fills what an export of the shown study needs.
    void seek(double phase);
    bool play();
    bool film(AppState& st, const Study& s, Film& out);

private:
    bool loadStates(AppState& st, const Study& s);
    result_ramp::Display range(AppState& st, const result_ramp::Display& solved) const;
    std::string moment(const Pose& pose) const;

    Clip clip_;
    std::string key_, studyId_, note_;
    std::shared_ptr<const States> states_;
    bool safetyFactor_ = false;
    double scale_ = 1.0;  // solver unit to the unit shown
    double seconds_ = 4.0;
    // What the user chose; kept from study to study.
    bool back_ = true, loop_ = true, outline_ = true;
    int speed_ = 2;

    bool active_ = false, playing_ = false, applied_ = false;
    double phase_ = 0.0;
    int shownState_ = -1;
    result_ramp::Display solved_, playing_range_;
};

// File name and title: the part and the study.
void nameFilm(const AppState& st, const std::string& study, Film& out);
// What a motion study needs for an export; the caller adds the parts and the name.
void motionFilm(AppState& st, int states, float fps, int collisions, Film& out);

}  // namespace simanim
}  // namespace ui
