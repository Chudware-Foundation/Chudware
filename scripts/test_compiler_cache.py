"""Build small, offline CMake projects in disposable checkouts."""

import os
from pathlib import Path
import shutil
import subprocess
import sys

import pytest


MODULE = Path(__file__).resolve().parents[1] / 'core/cmake/Ccache.cmake'
pytestmark = pytest.mark.skipif(not shutil.which('cmake'), reason='CMake unavailable')


@pytest.mark.parametrize('setting', [
    'set(EMSCRIPTEN ON)',
    'set(CMAKE_CXX_COMPILER_LAUNCHER "")',
    'set(CMAKE_CXX_COMPILER_LAUNCHER custom)',
])
def test_cache_opt_out(tmp_path, setting):
    script = tmp_path / 'probe.cmake'
    script.write_text(f'''set(CMAKE_CXX_COMPILER c++)
{setting}
set(original "${{CMAKE_CXX_COMPILER_LAUNCHER}}")
include("{MODULE.as_posix()}")
if(_chudware_uses_ccache OR NOT "${{CMAKE_CXX_COMPILER_LAUNCHER}}" STREQUAL "${{original}}")
  message(FATAL_ERROR "Launcher override ignored")
endif()
''')
    subprocess.run(['cmake', '-P', str(script)], check=True)


@pytest.mark.skipif(sys.platform != 'linux' or not all(shutil.which(x) for x in ('ccache', 'ninja'))
                    or not Path('/usr/bin/gcc').exists(), reason='needs Linux GCC, Ninja and ccache')
def test_direct_and_wrapped_compilers_share_objects_and_track_headers(tmp_path):
    env = {k: v for k, v in os.environ.items() if not k.startswith(('CCACHE_', 'CMAKE_'))}
    env['CCACHE_DIR'] = str(tmp_path / 'cache')
    config = tmp_path / 'ccache.conf'
    config.touch()
    env['CCACHE_CONFIGPATH'] = str(config)
    if subprocess.run(['ccache', '--get-config', 'stats_log'], env=env).returncode:
        pytest.skip('ccache has no per-invocation stats log')
    wrapped = tmp_path / 'gcc'
    wrapped.symlink_to(shutil.which('ccache'))
    for tree, compiler in [('one', '/usr/bin/gcc'), ('two', wrapped)]:
        root = tmp_path / f'checkout {tree}' / 'core'
        (root / 'cmake').mkdir(parents=True)
        shutil.copy(MODULE, root / 'cmake')
        (root / 'CMakeLists.txt').write_text('''cmake_minimum_required(VERSION 3.20)
project(probe LANGUAGES C)
include(cmake/Ccache.cmake)
add_executable(probe probe.c)
target_include_directories(probe PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
''')
        (root / 'probe.c').write_text('#include <value.h>\nint main(void) { return VALUE; }\n')
        header = root / 'value.h'
        header.write_text('#define VALUE 0\n')
        subprocess.run(['cmake', '-S', '.', '-B', 'build', '-G', 'Ninja',
                        f'-DCMAKE_C_COMPILER={compiler}'], cwd=root, env=env, check=True)
        stats = root / 'stats'
        build = ['cmake', '--build', 'build']
        subprocess.run(build, cwd=root, env=dict(env, CCACHE_STATSLOG=str(stats)), check=True)
        assert ('cache_miss' if tree == 'one' else 'direct_cache_hit') in stats.read_text().splitlines()
        subprocess.run([root / 'build/probe'], check=True)
    header.write_text('#define VALUE 21\n')
    subprocess.run(build, cwd=root, env=env, check=True)
    assert subprocess.run([root / 'build/probe']).returncode == 21


@pytest.mark.skipif(not all(shutil.which(x) for x in ('ccache', 'ninja', 'c++')),
                    reason='needs C++, Ninja and ccache')
def test_msvc_cache_launcher_always_has_a_compiler(tmp_path):
    # Inspect generated commands without invoking clang/gcc with MSVC options.
    env = {k: v for k, v in os.environ.items() if not k.startswith(('CCACHE_', 'CMAKE_'))}
    (tmp_path / 'probe.cpp').touch()
    (tmp_path / 'CMakeLists.txt').write_text(f'''cmake_minimum_required(VERSION 3.20)
project(probe LANGUAGES CXX)
set(CMAKE_CXX_COMPILER cl.exe)
set(CMAKE_CXX_COMPILER_ID MSVC)
set(CMAKE_BUILD_TYPE Release)
include("{MODULE.as_posix()}")
foreach(name plain embedded symbols)
  add_library(${{name}} OBJECT probe.cpp)
endforeach()
target_compile_options(embedded PRIVATE /Z7)
set_property(TARGET symbols PROPERTY MSVC_DEBUG_INFORMATION_FORMAT ProgramDatabase)
''')
    subprocess.run(['cmake', '-S', '.', '-B', 'build', '-G', 'Ninja'], cwd=tmp_path, env=env, check=True)
    commands = subprocess.check_output(['ninja', '-C', 'build', '-t', 'commands'], cwd=tmp_path, text=True)
    if 'base_dir=' not in commands:
        pytest.skip('ccache before 4.8')
    version = subprocess.check_output(['cmake', '--version'], text=True).split()[2]
    if tuple(map(int, version.split('.')[:2])) < (3, 25):
        pytest.skip('generator expressions need CMake 3.25')
    for name, value in [('plain', 'false'), ('embedded', 'true'), ('symbols', 'true')]:
        line = next(line for line in commands.splitlines() if f'{name}.dir' in line)
        assert '""' not in line
        assert f'hash_dir={value}' in line


@pytest.mark.skipif(not shutil.which('ninja'), reason='Ninja unavailable')
def test_heavy_pool_preserves_ordinary_jobs_and_lto_pool(tmp_path):
    (tmp_path / 'CMakeLists.txt').write_text(f'''cmake_minimum_required(VERSION 3.20)
project(probe NONE)
set(CMAKE_JOB_POOLS custom=2)
set(MSVC TRUE)
include("{MODULE.with_name('MsvcLtoPool.cmake').as_posix()}")
include("{MODULE.with_name('CompilePools.cmake').as_posix()}")
chudware_limit_heavy_compiles(heavy.cpp)
get_source_file_property(heavy heavy.cpp JOB_POOL_COMPILE)
get_source_file_property(light light.cpp JOB_POOL_COMPILE)
get_property(pools GLOBAL PROPERTY JOB_POOLS)
if(light OR NOT "custom=2" IN_LIST pools OR NOT "chudware_msvc_lto_link=1" IN_LIST pools)
  message(FATAL_ERROR "Unexpected pools: ${{pools}}")
endif()
if(CMAKE_VERSION VERSION_GREATER_EQUAL 4.2 AND NOT APPLE)
  if(NOT heavy STREQUAL "chudware_heavy" OR NOT pools MATCHES "chudware_heavy=[1-9][0-9]*")
    message(FATAL_ERROR "Missing bounded pool")
  endif()
elseif(heavy)
  message(FATAL_ERROR "Unsupported source pool")
endif()
set(CMAKE_JOB_POOL_COMPILE custom)
chudware_limit_heavy_compiles(light.cpp)
get_source_file_property(light light.cpp JOB_POOL_COMPILE)
if(light)
  message(FATAL_ERROR "Overrode caller's compile pool")
endif()
''')
    subprocess.run(['cmake', '-S', '.', '-B', 'build', '-G', 'Ninja'], cwd=tmp_path, check=True)
