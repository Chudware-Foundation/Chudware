#pragma once
// Pipe network tessellation: runs, bends and fittings, and how their ends meet. No ImGui and no
// panel state, so tests/test_pipe_geom.cpp can check the joints directly.
#include <cmath>
#include <cstddef>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace ui::pipescene {
struct Point {
    float x = 0, y = 0, z = 0;
    Point operator+(Point b) const { return {x+b.x,y+b.y,z+b.z}; }
    Point operator-(Point b) const { return {x-b.x,y-b.y,z-b.z}; }
    Point operator*(float s) const { return {x*s,y*s,z*s}; }
};
inline float dot(Point a, Point b) { return a.x*b.x+a.y*b.y+a.z*b.z; }
inline Point cross(Point a, Point b) { return {a.y*b.z-a.z*b.y,a.z*b.x-a.x*b.z,a.x*b.y-a.y*b.x}; }
inline float length(Point a) { return std::sqrt(dot(a,a)); }
inline Point unit(Point a) { const float l=length(a); return l>1e-7f ? a*(1/l) : Point{1,0,0}; }
struct Soup {
    std::vector<float> xyz, nrm;
    void clear() { xyz.clear(); nrm.clear(); }
};
struct RunGeometry {
    std::string id;
    std::vector<Point> path, rounded;
    float od=60.3f, bendRadius=90.45f;
    float trim[2]{};   // cut back from path.front() / path.back() to where the joint there begins
    std::size_t first=0, end=0;
    bool solved=false, gas=false;
    float velocity=0;      // m/s, without its direction
    float pressure[2]{};   // in the pipe at its two ends, kPa gauge
    float column=0;        // weight of 1 mm of standing liquid, kPa
};
struct FittingGeometry {
    std::string id, type, runId;
    Point origin, axis{1,0,0}, branch{0,1,0};
    Point through{};   // tee: towards the second through pipe; zero = opposite `axis`
    float od=60.3f, od2=60.3f;
    nlohmann::json params;
    std::size_t first=0, end=0;
    bool bendCovered=false;
};
// Two run ends meeting at an angle: the bend between them, tangent to both cut-back pipes.
struct Bend {
    int run[2]{-1,-1}, end[2]{};     // run index and which end (0 start, 1 end)
    Point at;                        // the sharp corner
    std::vector<Point> arc;          // centreline, from run[0]'s cut end to run[1]'s
};
float outerDiameter(double nps);
float segmentDistance(Point p, Point a, Point b, Point& nearest);
// Cut every run back to its joints and return the bends. Call before appendRun(run).
std::vector<Bend> joinRuns(std::vector<RunGeometry>& runs, const std::vector<FittingGeometry>& fittings);
// Aim a tee's three arms along the pipes that meet at it. False when three pipes do not.
bool seatTee(FittingGeometry& tee, const std::vector<RunGeometry>& runs);
// Length an interior corner takes from each of its two legs.
float cornerTrim(const RunGeometry& run, std::size_t vertex);
// Middle of the arc that rounds the corner `at` between travel directions `in` and `out`.
Point bendMiddle(Point at, Point in, Point out, float trim);
// Move a point on the run's path clear of its bends and joints, `margin` from each.
Point clearOfBends(const RunGeometry& run, Point p, float margin);
// `pieces`: how finely the straight legs are divided, for a value that is not linear along them.
void appendRun(Soup& mesh, RunGeometry& run, float diameter, int sides=24, int pieces=1);
void appendRun(Soup& mesh, const std::vector<Point>& path, float od, float bendRadius,
               std::vector<Point>* rounded=nullptr);
void appendBend(Soup& mesh, const Bend& bend, const std::vector<RunGeometry>& runs);
// Take this run's part of a sim_piping_solve answer.
void readSolution(RunGeometry& run, const nlohmann::json& solve);
// A place on the centreline: the share of the run behind it and its height.
struct Station { float travel = 0, z = 0; };
// The place nearest to `p` on runs[run] and on the bends to its neighbours. Call after appendRun(run).
Station stationAt(const std::vector<RunGeometry>& runs, int run, const std::vector<Bend>& bends, Point p);
// The solved pressure there. The solver spreads the losses evenly over a run, so a liquid loses head
// evenly and carries the weight of what stands above it; a gas loses the square of its absolute
// pressure evenly.
float pressureAt(const RunGeometry& run, Station at);
void appendFitting(Soup& mesh, const FittingGeometry& fitting);
} // namespace ui::pipescene
