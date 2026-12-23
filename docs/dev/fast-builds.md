# Keeping builds and releases fast

A warm compiler cache turns an hour-long build into minutes, and a release depends on
it. Nothing fails when the cache stops working: builds just get slow again. This page
covers what keeps it working, what breaks it, and what is checked for you.
[CI.md](../reference/CI.md) has the workflows and machines;
[RELEASING.md](../reference/RELEASING.md) has the release procedure.

## Never trade the app's speed for build speed

Every shipped Linux and Windows release builds `CMAKE_BUILD_TYPE=Release` with
`CHUDWARE_LTO=ON` and `CHUDWARE_DEVELOPER_BUILD=OFF`. Make builds faster with
parallelism, caching and skipping dead work, never by lowering optimization, turning
off LTO, or building shipped programs some other way. `build_audit` fails a change
to `release.yml` or `CMakePresets.json` that drops one of these settings.

## What breaks the cache

ccache reuses an object only when the compiler command and every input are
byte-for-byte the same as before. So:

- **No `__DATE__`, `__TIME__` or `__TIMESTAMP__`.** A file that uses them is never
  cached and its output changes on every build.
- **No per-build value in compile flags.** The version, commit, build date, dirty flag
  or a CI run number must never reach `add_compile_definitions`,
  `target_compile_definitions`, `*_compile_options`, `CMAKE_*_FLAGS` or a
  `COMPILE_*` property. One such flag changes every command line of the target, so
  every object misses. Per-build values go in the generated headers
  (`api/chudware_version.h`, `hostd_gen/version_info.h`), which only a few small
  sources include (`scripts/test_build_id_sources.py`), and are read at run time.
- **Don't include a generated, per-build header from a widely used header.** Include
  it from one `.cpp` and expose a function.
- **Keep build-tree paths stable.** Each worktree keeps the same relative Ninja tree
  (`core/build-occt-linux`, `host/build-linux`, `build/<preset>`). `CCACHE_BASEDIR`
  makes paths under the checkout relative, so worktrees share objects, but a path
  outside the checkout baked into a flag does not.
- **Different flags mean different objects.** A gate (developer build, no LTO) and a
  release (LTO) never share objects. That is expected; keep each machine's role
  stable (below) so each cache stays warm for its own build.

`build_audit` (in `scripts/check.py`, so on every push and pull request) fails on the
first two. Its message says what to change.

## Where releases build, and why

- **Releases build only on the owner's machines** (`RELEASE_RUNNERS=self-hosted`):
  Linux on hunter-pc, Windows on the ThinkPad T14 (`WINDOWS_RUNNER_LABEL`). Their
  caches live on local disk and carry over from one release to the next. Microsoft
  Store tags build on the T14 too, from the same cache. The engine's objects are
  shared; the host app has a second set, because its browser flag (WebView2 instead of
  CEF) is on every host command line. Later Store builds reuse that set.
  The Linux release and its preflight share
  `$RUNNER_TOOL_CACHE/chudware-linux-release/ccache`. The container mounts this
  directory from the runner. [GitHub Actions clears the temporary directory](https://docs.github.com/en/actions/reference/workflows-and-actions/variables)
  at both job boundaries. Keep `$RUNNER_TEMP` for disposable build outputs.
- **A GitHub-hosted release always starts cold.** GitHub only lets a tag restore
  caches saved by that tag or by `master`, so no release can reuse another release's
  cache there. A hosted Linux release compiles everything, about 95 minutes.
- **Avoid two big builds on one machine.** The Windows gate has its own runner on the
  T14 (`WINDOWS_GATE_RUNNER_LABEL`), so a gate and a release that overlap split its CPU:
  both slow down, and a timing test can miss its limit.
- **Run `runner-check` before tagging.** It runs a few-minute job on each of those
  machines and fails on a rejected job, a full disk or an offline runner, and warns
  when a cache is missing.
- **After a repository rename or move, update the runner hooks first.** Each machine's
  job-started hook only accepts the repository it names, and refuses everything else
  within seconds.

## What the Windows release builds

The Windows release builds only `chudware_release_programs`: the engine and the DLLs
beside it, the daemon and the geometry worker, then the host app. With LTO every test
program is a link-time code generation link of its own; building the roughly 200 of
them took about 45 minutes on the T14, for tests that could not block the release.
The Windows gate runs the same suites on the tagged commit, and publish waits for it.
A new program or DLL the release ships from core goes into that target's list at the
end of `core/CMakeLists.txt`.

## What the Linux release builds

The Linux release builds every target and runs the core and host tests, because its signed
evidence records their results. Only the shipped programs are linked with LTO. Objects also
carry ordinary machine code (`-ffat-lto-objects`), which the test programs link: optimizing
the engine again for each of about 180 test programs took 20 minutes. The tests therefore
check the same sources at `-O3` without cross-file optimization, as in the gates; the
packaging steps still load and check the LTO-linked programs.

## Keeping the test suites short

A parallel run lasts at least as long as its longest piece.

- pytest gives each file to one worker. `_SPLIT_TEST_FILES` in the root `conftest.py` lists
  the slow files whose tests are handed out one by one instead. Add a file there only if its
  tests do not depend on each other or on their order.
- `scripts/test_lite.py` gives each worker's solvers an equal share of the CPUs.
- The `mesher_advanced` cases run as three CTest tests: `mesher_advanced`, `mesher_contact`
  and `mesher_thin_parts`. `mesher_contact_reduced` repeats one contact case on the smaller
  model that builds without CHOLMOD run.
- When a test does not check mesh resolution, use the coarsest mesh that keeps its
  assertions meaningful. Windows builds have no CHOLMOD, so large contact solves cost far
  more there than on Linux.

## Checking that it works

Every release build prints `ccache --show-stats`. On a warm machine almost every
object should be a hit; only the sources a change touched, plus the few that include
the version headers, should miss. A release that misses most of its objects on a
warm machine means something above went wrong: look at what changed in the flags or
generated headers since the last release.
