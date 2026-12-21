"""build_audit catches what defeats the compiler cache and ignores what does not."""
import importlib.util
from pathlib import Path

SPEC = importlib.util.spec_from_file_location(
    "build_audit", Path(__file__).resolve().parent / "build_audit.py")
audit_module = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(audit_module)


def run(files: dict[str, str]) -> list[str]:
    return audit_module.audit(list(files), read=files.__getitem__)


def test_date_macros_in_first_party_code_are_findings():
    found = run({
        "core/util/stamp.cpp": 'const char* built = __DATE__ " " __TIME__;\n',
        "host/src/about.h": "#define STAMP __TIMESTAMP__\n",
    })
    assert [f.split(": ")[1] for f in found] == ["date-macro", "date-macro"]


def test_date_macros_in_comments_strings_and_vendored_code_are_not():
    assert run({
        "core/util/a.cpp": '// never use __DATE__ here\nconst char* s = "__TIME__";\n'
                           "/* __TIMESTAMP__\n   spans lines */ int x;\n",
        "core/third_party/lib/b.c": "const char* d = __DATE__;\n",
        "extern/thing/c.cpp": "const char* d = __DATE__;\n",
        "scripts/d.cpp": "const char* d = __DATE__;\n",
    }) == []


def test_per_build_values_in_compile_flags_are_findings():
    found = run({"core/CMakeLists.txt": "\n".join([
        'add_compile_definitions(CW_VERSION="${CHUDWARE_VERSION}")',
        "target_compile_definitions(engine PRIVATE",
        '  CW_SHA="${CHUDWARE_GIT_SHA}")',
        'set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -DBUILT=${BUILD_TIMESTAMP}")',
        'add_compile_options(-DRUN=$ENV{GITHUB_RUN_ID})',
        'set_source_files_properties(a.cpp PROPERTIES COMPILE_DEFINITIONS D=${CHUDWARE_BUILD_DATE})',
    ])})
    assert [int(f.split(":")[1]) for f in found] == [1, 2, 5, 6, 4]


def test_per_build_values_outside_compile_flags_are_not():
    assert run({
        "core/CMakeLists.txt": "\n".join([
            "project(core VERSION ${CHUDWARE_VERSION_MAJOR}.${CHUDWARE_VERSION_MINOR})",
            "set_target_properties(engine PROPERTIES VERSION ${PROJECT_VERSION} SOVERSION 1)",
            'configure_file(version.h.in version.h @ONLY)',
            'message(STATUS "Chudware ${CHUDWARE_VERSION}")',
            '# add_compile_definitions(V="${CHUDWARE_VERSION}")',
            "add_compile_definitions(CHUDWARE_DEVELOPER_BUILD=1)",
        ]),
        "core/cmake/Version.cmake": 'string(TIMESTAMP stamp "%Y")\nset(CHUDWARE_BUILD_DATE "${stamp}")\n',
    }) == []


def test_the_repository_is_clean():
    assert audit_module.audit(audit_module.tracked()) == []


def test_the_release_build_is_optimized():
    import json
    root = Path(__file__).resolve().parents[1]
    workflow = (root / ".github/workflows/release.yml").read_text(encoding="utf-8")
    presets = json.loads((root / "CMakePresets.json").read_text(encoding="utf-8"))
    assert audit_module.release_findings(workflow, presets) == []
    slower = workflow.replace("-DCHUDWARE_LTO=ON", "-DCHUDWARE_LTO=OFF")
    assert any("Linux release" in f for f in audit_module.release_findings(slower, presets))
    debug = json.loads(json.dumps(presets))
    next(p for p in debug["configurePresets"] if p["name"] == "linux-core")["cacheVariables"]["CMAKE_BUILD_TYPE"] = "RelWithDebInfo"
    assert audit_module.release_findings(workflow, debug) == [
        "CMakePresets.json: release-flags: preset linux-core must set CMAKE_BUILD_TYPE=Release"]


def test_linux_release_and_preflight_share_persistent_compiler_cache():
    workflows = Path(__file__).resolve().parents[1] / ".github/workflows"
    for name in ("release.yml", "runner-check.yml"):
        text = (workflows / name).read_text(encoding="utf-8")
        paths = [line.split("CCACHE_DIR=", 1)[1].strip('"')
                 for line in text.splitlines() if "CCACHE_DIR=" in line and "${" in line]
        assert paths == ["${RUNNER_TOOL_CACHE}/chudware-linux-release/ccache"], name
