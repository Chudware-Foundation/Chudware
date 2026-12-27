#include "sim_animation.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <sstream>

#include "../../core/doc_parts.h"
#include "../../renderer.h"
#include "../anim.h"
#include "../legend.h"
#include "../viewport_panel.h"
#include "sim_film.h"
#include "sim_manager_internal.h"
#include "sim_scene.h"
#include "vibration_limits.h"

namespace ui::simanim {
namespace {

constexpr double kTwoPi = 6.283185307179586;
constexpr const char* kSpeedNames[] = {"1/4\xc3\x97", "1/2\xc3\x97", "1\xc3\x97", "2\xc3\x97", "4\xc3\x97"};
constexpr double kSpeeds[] = {0.25, 0.5, 1.0, 2.0, 4.0};
constexpr const char* kIllustration =
    "Illustration: only the full-load result was solved. The states in between are not.";

// What of the shown result can be played.
Clip clipOf(const AppState& st, const Study& s) {
    Clip clip;
    if (s.type == StudyType::ThermalFea) {
#ifndef __EMSCRIPTEN__  // the browser build cannot read the plot again on its drawing thread
        if (st.activeScalarField != "temperature") return clip;
        for (const auto& field : st.docMeshStates) clip.times.push_back(stateTime(field));
        clip.states = (int)clip.times.size();
        if (clip.states > 1) clip.kind = Kind::Time;
#endif
    } else if (st.docMeshHasDisp) {
        clip.sized = s.type == StudyType::FreqResponse;
        clip.circles = st.docMeshCircles;
        clip.kind = s.type == StudyType::Modal || clip.sized ? Kind::Swing
                    : s.type == StudyType::Buckling ? Kind::Shape
                    : isStaticFamily(s.type)        ? Kind::Load
                                                    : Kind::None;
    }
    return clip;
}

// Contact, bolts and yielding: the run says whether its result grows with the load.
bool illustration(const Study& s) {
    if (!isStaticFamily(s.type)) return false;
    const auto linear = s.advResult.find("proportional_to_load");
    return linear == s.advResult.end() || !linear->is_boolean() || !linear->get<bool>();
}

double usualSeconds(Kind kind) { return kind == Kind::Swing ? 2.0 : kind == Kind::Time ? 8.0 : 4.0; }

// Film time against real time, said in words.
std::string pace(double real, double shown) {
    const double faster = real / shown;
    if (faster > 1.05) return "Shown " + kit::fmtValue(faster, 2) + " times faster than it happens.";
    if (faster < 0.95) return "Shown " + kit::fmtValue(1.0 / faster, 2) + " times slower than it happens.";
    return "Shown as fast as it happens.";
}

std::string explain(const Study& s, const Clip& clip, const std::string& field) {
    switch (clip.kind) {
    case Kind::Load:
        return illustration(s) ? std::string(kIllustration)
                               : "Displacement and stress grow in step with the load.";
    case Kind::Shape:
        return "The shape the part starts to buckle into. A buckling shape has no real size.";
    case Kind::Swing: {
        if (clip.sized) {
            double hz = 0.0;
            const bool sine = field == "shaking_sine" && s.advResult.contains("shaking") &&
                              finiteNumber(s.advResult["shaking"].value("sine", nlohmann::json::object()),
                                           "peak_stress_hz", hz);
            const std::string load = vibration::loaded(s.advResult.value("shaking", nlohmann::json()))
                                         ? " The colors count the stress at rest too. The movement is that of the shaking alone." : "";
            return (sine ? "One full swing at " + kit::fmtQuantity(hz, "Hz", 4) +
                              ", where the stress is highest, slowed down. The movement is relative to the supports."
                    : field == "shaking_shock"
                        ? std::string("How far the shock bends the part at most, if every mode reaches its peak at the same moment. "
                                      "The movement is relative to the supports.")
                        : "The movement that adds most to the stress, at three times its root mean square. Random "
                          "shaking mixes it with others.") + load;
        }
        const int mode = shapeModeOf(field);
        if (mode > 0 && mode <= wholeMotions(s))
            return "Mode " + std::to_string(mode) + " moves the part as a whole, without bending it. Nothing brings it back, so it does "
                   "not vibrate.";
        std::string text = "One full swing";
        if (mode > 0 && mode <= (int)s.freqs.size())
            text += " of mode " + std::to_string(mode) + ", slowed down. The part does it " +
                    kit::fmtValue(s.freqs[mode - 1], 4) + " times a second";
        if (double rpm = 0.0; clip.circles && finiteNumber(s.advResult.value("steady_load", nlohmann::json::object()), "rpm", rpm))
            text += " while it turns at " + kit::fmtQuantity(rpm, "rpm") +
                    ", seen from the turning part. Its points run round in ellipses, and the colors show how far each one gets";
        return text + ". A mode shape has no real size.";
    }
    case Kind::Time:
        return std::to_string(clip.states) + " solved moments, each held until the next one.";
    default:
        return {};
    }
}

// A mode or buckling shape, which has no size of its own.
bool shapeOnly(const Clip& clip) { return clip.kind == Kind::Shape || (clip.kind == Kind::Swing && !clip.sized); }

std::string scaleNote(const Clip& clip, float scale) {
    if (shapeOnly(clip)) return "The movement is drawn at a size chosen for this picture.";
    if (clip.kind != Kind::Load && !clip.sized) return {};
    if (scale == 0.0f) return "The deformation is not drawn.";
    if (scale == 1.0f) return "The deformation is drawn at its real size.";
    return "The deformation is drawn " + kit::fmtValue(scale, 3) +
           (scale > 1.0f ? " times larger than it is." : " times its real size.");
}

}  // namespace

std::string Player::moment(const Pose& pose) const {
    char text[64] = "";
    if (clip_.kind == Kind::Load) {
        std::snprintf(text, sizeof text, "%.0f %% of the load", pose.load * 100.0);
    } else if (clip_.kind == Kind::Time && pose.state >= 0) {
        const double end = clip_.times.back();
        const int digits = std::clamp(2 - (int)std::floor(std::log10(std::max(end, 1e-6))), 0, 6);
        std::snprintf(text, sizeof text, "Time %.*f s of %.*f s", digits, clip_.times[pose.state], digits, end);
    }
    return text;
}

result_ramp::Display Player::range(AppState& st, const result_ramp::Display& solved) const {
    result_ramp::Display d = solved;
    if (clip_.kind == Kind::Time && states_) {
        d.fixedRange = true;
        d.min = states_->lo;
        d.max = states_->hi;
    } else if (!d.fixedRange) {
        // The part starts at zero, so zero must be on the scale.
        float lo = 0.0f, hi = 1.0f;
        st.renderer->scalarRange(lo, hi);
        d.fixedRange = true;
        d.min = std::min(lo, 0.0f);
        d.max = std::max(hi, 0.0f);
    }
    return d;
}

bool Player::loadStates(AppState& st, const Study& s) {
    if (states_) return true;
    render::DocMesh doc;
    std::string err;
    auto states = std::make_shared<States>();
    if (render::loadAicmFile(s.overlayPath, doc, err)) {
        states->lo = std::numeric_limits<float>::infinity();
        states->hi = -states->lo;
        for (auto& field : doc.scalars) {
            if (field.name == st.activeScalarField) states->solved = field.values;
            if (stateTime(field.name) < 0.0) continue;
            states->lo = std::min(states->lo, field.vmin);
            states->hi = std::max(states->hi, field.vmax);
            states->values.push_back(std::move(field.values));
        }
    }
    if (states->values.size() != clip_.times.size()) {
        st.toast(ToastLevel::Warn, "The saved states could not be read. Run the study again.");
        return false;
    }
    states_ = std::move(states);
    return true;
}

void Player::sync(AppState& st, const Study* shown) {
    if (!st.renderer) return;
    Renderer& r = *st.renderer;
    Clip clip;
    std::string key;
    if (shown && !shown->overlayPath.empty() && (st.docMeshHasScalar || st.docMeshHasDisp)) {
        clip = clipOf(st, *shown);
        if (clip.kind != Kind::None)
            key = shown->id + '\n' + shown->overlayPath + '\n' + st.activeScalarField + '\n' +
                  std::to_string(r.meshGeneration());
    }
    if (key != key_) {
        // Another mode or field of the same study keeps playing.
        if (!shown || shown->id != studyId_ || clip.kind != clip_.kind) {
            stop();
            phase_ = 0.0;
            seconds_ = usualSeconds(clip.kind);
        }
        studyId_ = shown ? shown->id : "";
        key_ = std::move(key);
        clip_ = std::move(clip);
        states_.reset();
        shownState_ = -1;
        applied_ = false;
        if (!key_.empty()) {
            std::string label, unit;
            fieldMeta(st, st.activeScalarField, label, unit, scale_);
            safetyFactor_ = lowIsBad(st.activeScalarField);
            note_ = explain(*shown, clip_, st.activeScalarField);
        }
    }
    clip_.back = back_;
    r.setRestOutline(outline_);
    if (active_ && (key_.empty() || (clip_.kind == Kind::Time && !loadStates(st, *shown)))) stop();
    if (!active_) {
        r.setResultPhase(1.0f, 1.0f);
        if (applied_) {
            if (r.scalarDisplay() == playing_range_) r.setColormapMode(st.colormapOn, solved_);
            if (states_ && shownState_ >= 0) r.setScalarValues(states_->solved);
        }
        shownState_ = -1;
        applied_ = false;
        return;
    }

    if (playing_) {
        phase_ += std::min(ImGui::GetIO().DeltaTime, 0.1f) * kSpeeds[speed_] / seconds_;
        if (phase_ >= 1.0) {
            phase_ = loop_ ? std::fmod(phase_, 1.0) : 1.0;
            playing_ = loop_;
        }
        anim::requestFrames();
    }
    // One colour scale for the whole animation; a color toggle in between sets the solved one again.
    if (st.colormapOn && (!applied_ || !(r.scalarDisplay() == playing_range_))) {
        solved_ = r.scalarDisplay();
        playing_range_ = range(st, solved_);
        st.legendValueScale = (float)scale_;
        r.setColormapMode(true, playing_range_);
    }
    applied_ = true;
    const Pose pose = poseAt(clip_, phase_);
    if (clip_.kind == Kind::Time && pose.state != shownState_) {
        r.setScalarValues(states_->values[pose.state]);
        shownState_ = pose.state;
    }
    r.setResultPhase(pose.shape, valueGain(safetyFactor_, pose.load), pose.late);
}

void Player::seek(double phase) {
    phase_ = std::clamp(phase, 0.0, 1.0);
    active_ = clip_.kind != Kind::None;
    playing_ = false;
}

bool Player::play() {
    if (clip_.kind == Kind::None) return false;
    if (!active_ || phase_ >= 1.0) phase_ = 0.0;
    active_ = playing_ = true;
    return true;
}

void Player::drawCard(AppState& st, const Study& s) {
    if (s.id != studyId_) return;
    if (clip_.kind == Kind::None) {
        if (s.type == StudyType::ThermalFea && s.advResult.is_object() &&
            s.advResult.value("transient", false)) {
#ifdef __EMSCRIPTEN__
            kit::dimText("Playing a temperature run over time needs the desktop app.");
#else
            kit::dimText(st.docMeshStates.size() > 1
                             ? "Set Viewport field to Temperature to play it over time."
                             : "Run the study again to save its states and play it over time.");
#endif
        }
        return;
    }
    static bool open = true;
    if (kit::cardBegin("animation", "Animation", "media_play", &open)) {
        const float gap = ImGui::GetStyle().ItemInnerSpacing.x;
        if (kit::iconButton("play", playing_ ? "media_pause" : "media_play", playing_ ? "Pause" : "Play",
                            true, kit::Tone::Accent)) {
            if (playing_) playing_ = false;
            else play();
        }
        ImGui::SameLine(0, gap);
        if (kit::secondaryButton("Show result###anim_stop", active_, "The viewport shows the solved result."))
            stop();
        kit::itemTooltip("End the animation and show the result as solved.");
        ImGui::SameLine(0, gap);
        if (kit::secondaryButton("Export...###anim_export")) {
            Film out;
            if (film(st, s, out)) openFilmDialog(std::move(out));
        }
        kit::itemTooltip("Save the animation as a video, GIF or pictures.");

        kit::FieldGroup group("animation_fields", "Part of the load");
        const Pose pose = poseAt(clip_, active_ ? phase_ : solvedPhase(clip_));
        if (clip_.kind == Kind::Load || clip_.kind == Kind::Shape) {
            const double before = pose.load * 100.0;
            double percent = before;
            kit::fieldSlider("moment", clip_.kind == Kind::Load ? "Part of the load" : "Part of the shape",
                             &percent, 0.0, 100.0, kit::FieldOpts().withUnit("%").withSigFigs(3));
            if (percent != before)
                seek(std::acos(1.0 - percent / 50.0) / (clip_.back ? kTwoPi : kTwoPi / 2.0));
        } else if (clip_.kind == Kind::Swing) {
            const double before = (active_ ? phase_ : 0.25) * 360.0;
            double angle = before;
            kit::fieldSlider("moment", "Point in the swing", &angle, 0.0, 360.0,
                             kit::FieldOpts().withUnit("\xc2\xb0").withSigFigs(3));
            if (angle != before) seek(angle / 360.0);
        } else {
            const double begin = clip_.times.front(), end = clip_.times.back();
            const double before = active_ ? pose.time : end;
            double time = before;
            kit::fieldSlider("moment", "Time", &time, begin, end,
                             kit::FieldOpts().withUnit(kit::Unit::s).withSigFigs(4));
            if (time != before && end > begin) seek((time - begin) / (end - begin));
        }
        kit::fieldEnum("speed", "Speed", &speed_, kSpeedNames, 5,
                       kit::FieldOpts().withEnumStyle(kit::EnumStyle::Combo));
        kit::fieldCheckbox("loop", "Repeat", &loop_);
        if (clip_.kind == Kind::Load || clip_.kind == Kind::Shape)
            kit::fieldCheckbox("back", "Return to the start", &back_,
                               kit::FieldOpts().withTip("Go back to the undeformed part, so a repeated "
                                                        "animation does not jump."));
        if (st.docMeshHasDisp)
            kit::fieldCheckbox("outline", "Show the undeformed outline", &outline_);
        kit::dimText(note_.c_str());
        if (clip_.kind == Kind::Time)
            kit::dimText(pace(clip_.times.back() - clip_.times.front(), seconds_ / kSpeeds[speed_]).c_str());
    }
    kit::cardEnd();
}

void Player::drawNote(const AppState& st, const simscene::ViewportCtx& vp, ImDrawList* dl) const {
    if (!active_) return;
    std::vector<std::string> lines;
    if (std::string now = moment(poseAt(clip_, phase_)); !now.empty()) lines.push_back(std::move(now));
    if ((clip_.kind == Kind::Load || clip_.sized) && st.renderer)
        lines.push_back(scaleNote(clip_, st.renderer->deformScale()));
    if (note_ == kIllustration) lines.push_back("Illustration between 0 % and 100 %, not solved states");
    if (shapeOnly(clip_)) lines.push_back("Shape only, no real size");
    if (lines.empty()) return;
    ImVec2 lo = vp.imgMin, hi = vp.imgMax;
    ui::viewportClearRect(lo, hi);
    lo.x += metrics::px(96);
    hi.x -= ui::legendReserveWidth();
    // Between the axis triad and the legend, on more lines when that is narrow.
    const float pad = metrics::px(8), gap = ImGui::GetTextLineHeight() * 0.2f;
    const float room = std::max(hi.x - lo.x - 4.0f * pad, metrics::px(120));
    float width = 0.0f, height = -gap;
    std::vector<ImVec2> sizes;
    for (const auto& text : lines) {
        sizes.push_back(ImGui::CalcTextSize(text.c_str(), nullptr, false, room));
        width = std::max(width, sizes.back().x);
        height += sizes.back().y + gap;
    }
    ImVec2 at((lo.x + hi.x - width) * 0.5f, hi.y - metrics::px(16) - pad - height);
    dl->AddRectFilled(ImVec2(at.x - pad, at.y - pad), ImVec2(at.x + width + pad, at.y + height + pad),
                      Palette::toU32(palette.panelBg), metrics::px(6));
    for (size_t i = 0; i < lines.size(); ++i) {
        dl->AddText(nullptr, 0.0f, ImVec2(at.x + (width - sizes[i].x) * 0.5f, at.y),
                    Palette::toU32(palette.text), lines[i].c_str(), nullptr, room);
        at.y += sizes[i].y + gap;
    }
}

bool Player::film(AppState& st, const Study& s, Film& out) {
    if (!st.renderer || s.id != studyId_ || clip_.kind == Kind::None) return false;
    if (clip_.kind == Kind::Time && !loadStates(st, s)) return false;
    out.clip = clip_;
    out.seconds = seconds_ / kSpeeds[speed_];
    out.stillPhase = active_ ? phase_ : solvedPhase(clip_);
    nameFilm(st, s.name, out);
    const bool must = note_ == kIllustration || shapeOnly(clip_);
    if (must) out.always = note_;
    if (std::string scale = scaleNote(clip_, st.renderer->deformScale()); !scale.empty())
        out.caption.notes.push_back(std::move(scale));
    if (!must) out.caption.notes.push_back(note_);
    if (clip_.kind == Kind::Load || clip_.kind == Kind::Time)
        out.live = [copy = *this](const Pose& pose) { return copy.moment(pose); };

    out.colours = st.colormapOn && st.docMeshHasScalar;
    out.safetyFactor = safetyFactor_;
    out.states = states_;
    FilmLegend& legend = out.caption.legend;
    legend.title = st.legendTitle;
    legend.unit = kit::unitText(st.legendUnits.c_str());
    legend.display = applied_ && st.colormapOn ? playing_range_ : range(st, st.renderer->scalarDisplay());
    legend.lo = legend.display.min;
    legend.hi = legend.display.max;
    legend.scale = scale_;
    legend.open = st.legendMaxOpen;
    std::istringstream notes(st.legendNote);
    for (std::string line; std::getline(notes, line);)
        if (!line.empty()) legend.notes.push_back(line);

    const auto doc = std::make_shared<render::DocMesh>();  // the arrays the parts point into
    out.parts = [&st, doc, path = s.overlayPath](int) {
        std::string err;
        *doc = {};
        if (!render::loadAicmFile(path, *doc, err)) return std::vector<Renderer::PartMesh>{};
        return rendererPartsFromDoc(st, *doc);
    };
    out.meshEdges = st.renderer->meshEdges();
    out.restOutline = outline_;
    out.deformScale = st.docMeshHasDisp ? st.renderer->deformScale() : 0.0f;
    out.yaw = st.yaw;
    out.pitch = st.pitch;
    out.viewHalfHeight = st.renderer->camera().halfHeight;
    out.viewCenter = st.renderer->camera().center;
    out.cuts = st.renderer->sectionClip(out.cutNormals, out.cutOffsets);
    return true;
}

void nameFilm(const AppState& st, const std::string& study, Film& out) {
    const std::string part = st.activeTab >= 0 && st.activeTab < (int)st.docTabs.size()
                                 ? st.docTabs[st.activeTab].displayTitle() : std::string();
    out.name = part.empty() ? study : part + " " + study;
    out.caption.title = part.empty() ? study : part + ": " + study;
}

void motionFilm(AppState& st, int states, float fps, int collisions, Film& out) {
    out.clip.kind = Kind::Motion;
    out.clip.states = states;
    out.seconds = states / std::max(1.0f, fps);
    out.caption.notes.push_back(std::to_string(states) + " solved positions, each held until the next one.");
    if (collisions > 0)
        out.always = "Parts run into each other in " + std::to_string(collisions) + " of " +
                     std::to_string(states) + " positions.";
    out.yaw = st.yaw;
    out.pitch = st.pitch;
    out.viewHalfHeight = st.renderer->camera().halfHeight;
    out.viewCenter = st.renderer->camera().center;
    out.cuts = st.renderer->sectionClip(out.cutNormals, out.cutOffsets);
}

}  // namespace ui::simanim
