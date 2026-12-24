#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iosfwd>
#include <string>
#include <string_view>
#include <vector>

#include <TopoDS_Shape.hxx>

namespace chudware::util {

enum class ShapeBuildFailure { none, construction, crash, timed_out, unavailable };

struct IsolatedShapeResult {
    bool ok = false;
    TopoDS_Shape shape;
    ShapeBuildFailure failure = ShapeBuildFailure::unavailable;
};

// Legacy blend callback isolation. Signals are crashes; null builds and caught
// exceptions are construction failures. Fork and transport failures are unavailable.
// A default-policy timeout retires this legacy mechanism and retries in process.
// Strict callback requests (retry_after_timeout=false) are unavailable while
// isolation is enabled: a callback cannot safely run after fork in a threaded host.
// With explicit opt-out, on Windows, or inside an already bounded task, the callback
// runs directly; its normal null result retains sidecar diagnostics for strict calls.
IsolatedShapeResult isolate_shape_build(const std::function<TopoDS_Shape()>& build,
                                        std::chrono::milliseconds timeout,
                                        std::string* sidecar = nullptr,
                                        bool retry_after_timeout = true);

// Configured on (CHUDWARE_BLEND_ISOLATION != "0").
bool shape_isolation_enabled();

// Configured on AND not yet retired for this process. A default-policy fork timeout
// retires isolation and falls back in-process; callers needing to know whether the
// NEXT build will be isolated must ask this, not just `shape_isolation_enabled`.
bool shape_isolation_active();

// Strict fillets use a fresh executable, never a callback in a post-fork copy
// of a multithreaded host. Edge references are 1-based TopExp::MapShapes indices
// with the selected orientation; serialization never modifies the source shape.
struct ShapeWorkerEdge {
    std::uint32_t index = 0;
    std::uint32_t orientation = 0;
};
struct FilletWorkerParameters {
    double radius = 0.0;
    double radius2 = 0.0;
    bool variable = false;
    bool unequal_requested = false;
    bool recording = false;
    bool document_validation = false;
    unsigned runoff = 0;  // 0 none, else a FilletRunoffMode
    unsigned sweep = 0;   // 0 none, else a geom::SweepBlendScope
    // No fillet: check the input body against itself (geom::check_self_intersection). The
    // answer is the sidecar of a `construction` result; every other option must be unset.
    // Any references are then 1-based face indices, the faces the check is focused on.
    bool self_check = false;
    std::chrono::steady_clock::time_point deadline;
};

// One immutable serialized input and verified worker are reused for all probes
// in one search. Linux executes the held verified inode; other POSIX platforms
// execute the verified canonical path with its descriptor held; on Windows the held
// handle keeps the verified file from being replaced.
class ShapeBuildExecSession {
public:
    ShapeBuildExecSession(const TopoDS_Shape& input, const std::vector<ShapeWorkerEdge>& edges);
    ~ShapeBuildExecSession();
    ShapeBuildExecSession(const ShapeBuildExecSession&) = delete;
    ShapeBuildExecSession& operator=(const ShapeBuildExecSession&) = delete;

    IsolatedShapeResult run(const FilletWorkerParameters& parameters, std::string& sidecar);

private:
    std::filesystem::path worker_path_;
    int worker_fd_ = -1;
    int input_fd_ = -1;
};

// Configured strict policy; unlike legacy blend isolation, a prior timeout never
// retires it. False only on explicit opt-out, within an already bounded advisory
// child, or on Windows when no worker is installed beside the engine.
bool strict_shape_isolation_enabled();

// True while a worker that was started ahead of its job waits for one (Windows only).
bool shape_worker_waiting();

// Called only by the dedicated executable after exec. The callback runs in that
// fresh process and may safely construct/validate shapes using ordinary C++. It may
// also leave threads running, so the caller must end the process without waiting.
using ShapeWorkerBuild = std::function<IsolatedShapeResult(
    const TopoDS_Shape&, const std::vector<ShapeWorkerEdge>&,
    const FilletWorkerParameters&, std::string&)>;
int shape_build_worker_main(int argc, char** argv, const ShapeWorkerBuild& build);

// ---- shapes from files this computer did not write (contracts/shape_build_worker.md v7) ----
// What a decode request holds. `iges` is the only one read by path: its reader takes no stream.
enum class ShapeDecodeFormat : unsigned {
    bodies = 1,      // a cache.brep blob
    checkpoint = 2,  // uint64 shape count, then the shape table of a cache.ckpt
    brep = 3,        // BREP text
    step = 4,
    iges = 5,
};
struct ShapeDecodeRequest {
    ShapeDecodeFormat format = ShapeDecodeFormat::brep;
    bool allow_partial = false;  // report untranslated STEP/IGES roots instead of refusing
    std::istream* input = nullptr;
    std::string path;  // UTF-8; iges only. Empty on Windows: read standard input
};
// `failure` none: `shapes` and the reader's `notes`. construction: the reader refused the data
// and `notes` says why (empty when it could not). unavailable: no helper ran; `notes` says so when
// it is missing or not the one the signed manifest lists. Otherwise the helper itself ended.
struct IsolatedShapes {
    ShapeBuildFailure failure = ShapeBuildFailure::unavailable;
    std::vector<TopoDS_Shape> shapes;
    std::string notes;
};
// Read `bytes`, or the file `path`, in a fresh worker with reduced rights and take only what
// that worker wrote back. Never reads the data in this process, whatever goes wrong.
IsolatedShapes decode_shapes_isolated(ShapeDecodeFormat format, std::string_view bytes);
IsolatedShapes decode_shape_file_isolated(ShapeDecodeFormat format, const std::string& path,
                                          bool allow_partial);
// Test hook: the time one decode may take; 0 restores the limit that follows the data's size.
void set_shape_decode_limit(std::chrono::milliseconds limit);

// The worker's side of a decode. Returns false to refuse the data.
using ShapeWorkerDecode = std::function<bool(
    const ShapeDecodeRequest&, std::vector<TopoDS_Shape>&, std::string& notes)>;
bool is_shape_decode_command(int argc, char** argv);
int shape_decode_worker_main(int argc, char** argv, const ShapeWorkerDecode& decode);

// Shapes in one BinTools set followed by one reference each, so sub-shapes and geometry stay
// shared between them. Triangulations and normals travel along. Reading throws on a table that
// ends early or holds a null shape; read only what this process or its worker wrote.
void write_shape_table(std::ostream& out, const std::vector<TopoDS_Shape>& shapes);
std::vector<TopoDS_Shape> read_shape_table(std::istream& in, std::uint64_t count);

enum class IsolatedTaskStatus { completed, timed_out, unavailable, failed };

struct IsolatedTaskResult {
    IsolatedTaskStatus status = IsolatedTaskStatus::unavailable;
    std::string payload;
};

// POSIX-only, fail-closed execution for advisory work. The absolute deadline covers
// the WHOLE callback, its serialization and pipe transfer, not each geometry probe.
// Timeout/error kills the owned process group and reaps the direct child before
// returning; there is NEVER an in-process retry. Windows returns unavailable.
// The child closes inherited IPC descriptors and runs nested shape builders directly:
// the outer process boundary already contains faults, and its one deadline still
// contains a slow build or an inherited-lock deadlock. No parent settings are changed.
// Scheduling, initial fork/OS cleanup and caller-side lock/transport waits are not
// hard real-time bounded. A completed payload is at most 16 MiB.
IsolatedTaskResult isolate_task(const std::function<std::string()>& run,
                               std::chrono::steady_clock::time_point deadline);

}  // namespace chudware::util
