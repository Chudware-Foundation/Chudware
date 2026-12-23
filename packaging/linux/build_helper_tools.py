#!/usr/bin/env python3
"""Build Chudware's own copies of the Linux helper programs that have no usable official build.

    build_helper_tools.py fetch [TOOL...]        download the pinned sources and check their SHA-256
    build_helper_tools.py build TOOL [--jobs N]  compile one program and pack it
    build_helper_tools.py test TOOL              run a real job with it on each supported system

A build that was stopped continues where it was when the same command is run again.

helper_tools.json pins every source. Each program becomes <out>/<tool>-<version>-linux-x86_64.tar.xz
(program, license texts and the list of its sources), a -source.tar with the exact sources and these
build scripts, which has to be published next to it, and a .json with the size and SHA-256 of both. The programs run from any folder, and need nothing
from the system but glibc and what helper_tools.json lists under "system".

Compiling is heavy: see docs/dev/linux-helper-builds.md before starting a build.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tarfile
import urllib.request
import zipfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
PINS = json.loads((HERE / "helper_tools.json").read_text(encoding="utf-8"))
GLIBC = re.compile(r"^(ld-linux-x86-64\.so\.2|lib(c|m|dl|rt|pthread|util|resolv|mvec)\.so\.\d+)$")
STATIC_RUNTIME = ("libstdc++.a", "libgomp.a", "libgfortran.a", "libquadmath.a")
CHECK = "check_helper_tool.sh"
SCRIPTS = ("build_helper_tools.py", "helper_tools.json", CHECK)
OPENFOAM_APPS = (
    "utilities/mesh/generation/blockMesh", "utilities/mesh/generation/snappyHexMesh",
    "utilities/surface/surfaceFeatureExtract", "utilities/mesh/manipulation/splitMeshRegions",
    "utilities/mesh/manipulation/checkMesh", "utilities/mesh/manipulation/topoSet",
    "utilities/parallelProcessing/decomposePar", "utilities/parallelProcessing/reconstructPar",
    "utilities/parallelProcessing/reconstructParMesh",
    "utilities/postProcessing/dataConversion/foamToVTK",
    "solvers/basic/potentialFoam", "solvers/incompressible/simpleFoam",
    "solvers/heatTransfer/buoyantSimpleFoam", "solvers/heatTransfer/chtMultiRegionFoam",
    "solvers/heatTransfer/chtMultiRegionFoam/chtMultiRegionSimpleFoam",
)


class BuildError(RuntimeError):
    pass


def sha256(path: Path) -> str:
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def archive_name(name: str) -> str:
    source = PINS["sources"][name]
    suffix = re.search(r"\.(tar\.\w+|tgz)$", source["url"]).group(0)
    return f"{name}-{source['version']}{suffix}"


def needed_sources(tool: str) -> list[str]:
    recipe = PINS["tools"][tool]
    texts = [ref.split("/", 1)[0] for ref in recipe.get("license_text", {}).values()]
    return list(dict.fromkeys(recipe["sources"] + texts))


def fetch(name: str, folder: Path) -> Path:
    """Return the pinned archive, downloading it only if a verified copy is not there yet."""
    source, path = PINS["sources"][name], folder / archive_name(name)
    if path.is_file() and sha256(path) == source["sha256"]:
        return path
    folder.mkdir(parents=True, exist_ok=True)
    part = path.with_name(path.name + ".part")
    request = urllib.request.Request(source["url"], headers={"User-Agent": "curl/8"})
    with urllib.request.urlopen(request, timeout=60) as reply, part.open("wb") as out:
        shutil.copyfileobj(reply, out, 1 << 20)
    found = sha256(part)
    if found != source["sha256"]:
        part.unlink()
        raise BuildError(f"{name}: SHA-256 is {found}, expected {source['sha256']}")
    part.replace(path)
    return path


def unpack(archive: Path, folder: Path) -> Path:
    """Unpack once; return the archive's top folder, or `folder` if it has none."""
    def inside(info: tarfile.TarInfo, path: str) -> tarfile.TarInfo | None:
        if info.issym() and info.linkname.startswith("/"):
            return None  # QEMU carries one, for an old Mac's X11
        return tarfile.data_filter(info, path)

    if not folder.is_dir():
        part = folder.with_name(folder.name + ".part")
        shutil.rmtree(part, ignore_errors=True)
        part.mkdir(parents=True)
        with tarfile.open(archive) as tar:
            tar.extractall(part, filter=inside)
        part.rename(folder)
    entries = [path for path in folder.iterdir() if not path.is_symlink()]
    return entries[0] if len(entries) == 1 and entries[0].is_dir() else folder


def replace_text(path: Path, old: str, new: str) -> None:
    text = path.read_text(encoding="utf-8")
    if old not in text:
        if new in text:
            return  # a build that continues has already changed it
        raise BuildError(f"{path}: expected text not found: {old}")
    path.write_text(text.replace(old, new), encoding="utf-8")


def write_script(path: Path, body: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text("#!/bin/sh\n" + body, encoding="utf-8", newline="\n")
    path.chmod(0o755)


class Build:
    """One program's build: its folders, its compiler environment and its log."""

    def __init__(self, tool: str, work: Path, sources: Path, jobs: int) -> None:
        self.tool, self.jobs, self.sources = tool, jobs, sources
        self.root = work / tool
        self.deps, self.stage = self.root / "deps", self.root / "stage"
        # The package folder is always filled afresh; finished compile commands are not repeated.
        shutil.rmtree(self.stage, ignore_errors=True)
        self.stage.mkdir(parents=True)
        (self.deps / "lib").mkdir(parents=True, exist_ok=True)
        (self.deps / "include").mkdir(exist_ok=True)
        self.log, self.done_file = self.root / "build.log", self.root / "done"
        self.done = set(self.done_file.read_text().split()) if self.done_file.exists() else set()
        self.src = {name: unpack(fetch(name, sources), self.root / "src" / name)
                    for name in needed_sources(tool)}
        self.runtime = self.root / "static-runtime"
        self.runtime.mkdir(exist_ok=True)
        write_script(self.root / "bin/pkg-config",
                     'exec /usr/bin/pkg-config --static "$@"\n')
        pkg = f"{self.deps}/lib/pkgconfig"
        self.env = {
            "PATH": f"{self.root}/bin:{self.deps}/bin:/usr/bin:/bin",
            "HOME": str(self.root), "LC_ALL": "C.UTF-8", "TMPDIR": str(self.root),
            "SOURCE_DATE_EPOCH": "0",
            "CC": "gcc -static-libgcc", "CXX": "g++ -static-libgcc -static-libstdc++",
            "CFLAGS": "-O2 -fPIC -std=gnu17", "CXXFLAGS": "-O2 -fPIC",
            "CPPFLAGS": f"-I{self.deps}/include",
            "LDFLAGS": f"-L{self.runtime} -L{self.deps}/lib",
            # Only our own libraries: a system one would become a hidden requirement.
            "PKG_CONFIG_LIBDIR": pkg, "PKG_CONFIG": str(self.root / "bin/pkg-config"),
            # Older projects name a CMake version that CMake 4 no longer accepts.
            "CMAKE_POLICY_VERSION_MINIMUM": "3.5",
        }

    def link_static_runtime(self) -> None:
        """Offer GCC's libraries only as archives, so the linker cannot pick the shared ones."""
        for name in STATIC_RUNTIME:
            path = subprocess.run(["gcc", f"-print-file-name={name}"], check=True,
                                  capture_output=True, text=True).stdout.strip()
            if not os.path.isabs(path):
                raise BuildError(f"{name} is missing: install GCC's static runtime packages")
            (self.runtime / name).unlink(missing_ok=True)
            (self.runtime / name).symlink_to(path)

    def run(self, *command: str | Path, cwd: Path, env: dict[str, str] | None = None) -> None:
        """Run a command, unless an earlier, stopped run of this build already finished it."""
        words = [str(word) for word in command]
        key = hashlib.sha256(json.dumps([words, str(cwd), env]).encode()).hexdigest()
        fills_package = any(str(self.stage) in word for word in words)
        if key in self.done and not fills_package:
            return
        with self.log.open("a", encoding="utf-8") as log:
            log.write(f"\n$ {' '.join(words)}\n")
            log.flush()
            code = subprocess.run(words, cwd=cwd, env=self.env | (env or {}), stdout=log,
                                  stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL).returncode
        if code:
            tail = self.log.read_text(encoding="utf-8", errors="replace").splitlines()[-30:]
            raise BuildError(f"{words[0]} failed ({code}); log: {self.log}\n" + "\n".join(tail))
        with self.done_file.open("a") as done:
            done.write(key + "\n")

    def make(self, cwd: Path, *args: str, jobs: int | None = None) -> None:
        self.run("make", f"-j{jobs or self.jobs}", *args, cwd=cwd)

    def autotools(self, name: str, *args: str) -> None:
        """Build a library with ./configure into the private deps folder."""
        self.run("./configure", f"--prefix={self.deps}", f"--libdir={self.deps}/lib",
                 "--disable-shared", "--enable-static", *args, cwd=self.src[name])
        self.make(self.src[name])
        self.make(self.src[name], "install")

    def cmake(self, source: Path, *args: str, prefix: Path | None = None) -> None:
        out = self.root / "cmake" / source.name
        self.run("cmake", "-S", source, "-B", out, "-DCMAKE_BUILD_TYPE=Release",
                 f"-DCMAKE_INSTALL_PREFIX={prefix or self.deps}", "-DCMAKE_INSTALL_LIBDIR=lib",
                 f"-DCMAKE_PREFIX_PATH={self.deps}", "-DCMAKE_POSITION_INDEPENDENT_CODE=ON",
                 "-DBUILD_SHARED_LIBS=OFF", *args, cwd=self.root)
        self.run("cmake", "--build", out, "--parallel", str(self.jobs), cwd=self.root)
        self.run("cmake", "--install", out, cwd=self.root)

    def zlib(self) -> None:
        self.run("./configure", "--static", f"--prefix={self.deps}", cwd=self.src["zlib"])
        self.make(self.src["zlib"], "install")


def build_libredwg(b: Build) -> None:
    src = b.src["libredwg"]
    b.run("./configure", "--prefix=/", "--disable-shared", "--enable-static", "--disable-bindings",
          "--disable-docs", "--disable-werror", "--without-perl", cwd=src)
    b.make(src)
    b.make(src, "install", f"DESTDIR={b.stage}")
    for path in (b.stage / "bin").iterdir():
        if path.name != "dwg2dxf":  # the only one Chudware starts
            path.unlink()
    shutil.rmtree(b.stage / "share")
    sample = b.stage / "share/check"  # for check_helper_tool.sh
    sample.mkdir(parents=True)
    shutil.copy(src / "test/test-data/sample_2018.dwg", sample)


def build_calculix(b: Build) -> None:
    spooles = b.src["spooles"]
    replace_text(spooles / "Tree/src/makeGlobalLib", "drawTree.c", "draw.c")
    old_c = "CFLAGS=-O2 -fPIC -std=gnu89 -w"
    b.make(spooles, "global", "CC=gcc", old_c, jobs=1)  # its makefiles update one archive in turn
    b.run("make", "-f", "makeGlobalLib", "CC=gcc", old_c, cwd=spooles / "MT/src")
    for part in ("libs", "netlib"):  # both write one archive, so not in one parallel make
        b.make(b.src["openblas"], part, "NO_SHARED=1", "NO_LAPACKE=1", "NO_CBLAS=1",
               "USE_OPENMP=1", "NUM_THREADS=64", "TARGET=PRESCOTT", "DYNAMIC_ARCH=1",
               "DYNAMIC_LIST=HASWELL ZEN SKYLAKEX", f"MAKE_NB_JOBS={b.jobs}", "CC=gcc",
               "FC=gfortran")
    blas = b.deps / "lib/libopenblas.a"
    shutil.copy(next(b.src["openblas"].glob("libopenblas*.a")), blas)
    b.cmake(b.src["arpack-ng"], f"-DBLAS_LIBRARIES={blas}", f"-DLAPACK_LIBRARIES={blas}",
            "-DTESTS=OFF", "-DEXAMPLES=OFF")
    src = next(b.src["calculix"].rglob("Makefile_MT")).parent
    main = f"ccx_{PINS['sources']['calculix']['version']}"
    b.make(src, "-f", "Makefile_MT", f"{main}.o", f"{main}_MT.a", "CC=gcc", "FC=gfortran",
           f"CFLAGS=-O2 -fopenmp -std=gnu99 -fpermissive -w -I{spooles} -DARCH=\"Linux\" -DSPOOLES -DARPACK "
           "-DMATRIXSTORAGE -DNETWORKOUT -DUSE_MT=1",
           "FFLAGS=-O2 -fopenmp -cpp -std=legacy -fallow-argument-mismatch -w")
    (b.stage / "bin").mkdir()
    # Without -fopenmp here: it would ask for the shared libgomp.
    b.run("gfortran", "-static-libgfortran", "-static-libgcc", f"-L{b.runtime}", "-o",
          b.stage / "bin/ccx", f"{main}.o", f"{main}_MT.a", spooles / "spooles.a",
          b.deps / "lib/libarpack.a", blas, "-lgomp", "-lpthread", "-lm", "-ldl", cwd=src)


def build_ngspice(b: Build) -> None:
    src = b.src["ngspice"]
    # The code models are linked without the LDFLAGS given to configure.
    replace_text(src / "src/xspice/icm/makedefs.in", "LDFLAGS = -shared\nifeq",
                 f"LDFLAGS = -shared -L{b.runtime}\nifeq")
    b.run("./configure", "--prefix=/", "--with-x=no", "--with-readline=no", "--enable-xspice",
          "--enable-cider", "--enable-osdi", "--enable-openmp", "--disable-debug", cwd=src)
    b.make(src)
    b.make(src, "install", f"DESTDIR={b.stage}")
    # The start-up file names the code models by their build folder; ngspice reads $NAME from the
    # environment there, so the starter script can say where the program really is.
    spinit = b.stage / "share/ngspice/scripts/spinit"
    text, count = re.subn(r"(?m)^(\s*(?:codemodel|osdi)\s+)\S*/([^/\s]+)$",
                          r"\1$CHUDWARE_NGSPICE_MODELS/\2",
                          spinit.read_text(encoding="utf-8"))
    if not count:
        raise BuildError("ngspice's spinit loads no code models")
    spinit.write_text(text, encoding="utf-8")
    (b.stage / "libexec").mkdir()
    (b.stage / "bin/ngspice").rename(b.stage / "libexec/ngspice")
    write_script(b.stage / "bin/ngspice",
                 'root=$(dirname "$(dirname "$(readlink -f "$0")")")\n'
                 'export SPICE_LIB_DIR="$root/share/ngspice"\n'
                 'export CHUDWARE_NGSPICE_MODELS="$root/lib/ngspice"\n'
                 'exec "$root/libexec/ngspice" "$@"\n')


def build_git(b: Build) -> None:
    b.zlib()
    # Not OpenSSL: its license does not allow handing it out linked into GPL-2.0-only Git.
    b.cmake(b.src["mbedtls"], "-DENABLE_PROGRAMS=OFF", "-DENABLE_TESTING=OFF")
    b.autotools("curl", f"--with-mbedtls={b.deps}", f"--with-zlib={b.deps}", "--without-libpsl",
                "--without-brotli", "--without-zstd", "--without-nghttp2", "--without-libidn2",
                "--without-libssh2", "--disable-ldap", "--disable-docs", "--without-ca-bundle",
                "--without-ca-path")
    libs = subprocess.run([b.deps / "bin/curl-config", "--static-libs"], check=True,
                          capture_output=True, text=True).stdout.strip()
    options = ["prefix=/", "RUNTIME_PREFIX=YesPlease", "gitexecdir=libexec/git-core",
               "template_dir=share/git-core/templates", "sysconfdir=etc", "NO_OPENSSL=1",
               "NO_PERL=1", "NO_PYTHON=1", "NO_TCLTK=1", "NO_GETTEXT=1", "NO_EXPAT=1", "NO_RUST=1",
               "NO_INSTALL_HARDLINKS=1", "INSTALL_SYMLINKS=1", "SKIP_DASHED_BUILT_INS=1",
               "CC_LD_DYNPATH=-L",  # not the build folder as a place to look for libraries
               f"ZLIB_PATH={b.deps}", f"CURL_CONFIG={b.deps}/bin/curl-config",
               f"CURL_LDFLAGS={libs}", f"CC={b.env['CC']}",
               f"CFLAGS=-O2 -I{b.deps}/include", f"LDFLAGS=-L{b.deps}/lib"]
    b.make(b.src["git"], *options)
    b.make(b.src["git"], *options, "install", f"DESTDIR={b.stage}")
    # The program moves next to its helpers, and bin/git becomes a starter that finds the
    # distribution's certificates, which curl can only be told about by one fixed path.
    program, core = b.stage / "bin/git", b.stage / "libexec/git-core/git"
    links = [p for p in b.stage.rglob("*") if p.is_symlink() and p.resolve() == program]
    core.unlink(missing_ok=True)
    program.rename(core)
    for link in links:
        if link != core:
            link.unlink()
            link.symlink_to(os.path.relpath(core, link.parent))
    # Git starts these by name, and looks only in this folder and on PATH.
    for name in ("git-receive-pack", "git-upload-archive", "git-upload-pack"):
        if not (core.parent / name).is_symlink():
            (core.parent / name).symlink_to("git")
    write_script(program,
                 'root=$(dirname "$(dirname "$(readlink -f "$0")")")\n'
                 'if [ -z "$GIT_SSL_CAINFO" ]; then\n'
                 '  for file in /etc/ssl/certs/ca-certificates.crt /etc/pki/tls/certs/ca-bundle.crt '
                 '/etc/ssl/ca-bundle.pem /etc/ssl/cert.pem; do\n'
                 '    if [ -r "$file" ]; then export GIT_SSL_CAINFO="$file"; break; fi\n'
                 '  done\nfi\nexec "$root/libexec/git-core/git" "$@"\n')


def build_openocd(b: Build) -> None:
    b.autotools("libusb", "--disable-udev")
    b.cmake(b.src["hidapi"], "-DHIDAPI_WITH_HIDRAW=OFF", "-DHIDAPI_WITH_LIBUSB=ON")
    src = b.src["openocd"]
    b.run("./configure", "--prefix=/", "--disable-werror", "--enable-internal-jimtcl",
          "--enable-internal-libjaylink", "--enable-stlink", "--enable-cmsis-dap",
          "--enable-cmsis-dap-v2", "--enable-jlink", "--enable-ftdi", "--enable-dummy",
          "MAKEINFO=true", cwd=src)
    b.make(src)
    b.make(src, "install", f"DESTDIR={b.stage}", "MAKEINFO=true")


def build_qemu(b: Build) -> None:
    b.zlib()
    b.autotools("libffi", "--disable-docs")
    b.autotools("pcre2", "--enable-jit")
    glib, out = b.src["glib"], b.root / "glib-build"
    meson = b.src["meson"] / "meson.py"
    b.run("python3", meson, "setup", out, glib, f"--prefix={b.deps}", "--libdir=lib",
          "--buildtype=release", "--default-library=static", "--wrap-mode=nofallback",
          "-Dtests=false", "-Dnls=disabled", "-Dselinux=disabled", "-Dlibmount=disabled",
          "-Dintrospection=disabled", "-Dlibelf=disabled", "-Dman-pages=disabled",
          "-Ddocumentation=false", "-Dxattr=false", cwd=b.root)
    b.run("ninja", "-C", out, f"-j{b.jobs}", "install", cwd=b.root)
    dtc = b.src["dtc"]
    b.make(dtc, "libfdt/libfdt.a", "NO_PYTHON=1", "NO_YAML=1")
    shutil.copy(dtc / "libfdt/libfdt.a", b.deps / "lib")
    for header in ("fdt.h", "libfdt.h", "libfdt_env.h"):
        shutil.copy(dtc / "libfdt" / header, b.deps / "include")
    out = b.root / "qemu-build"
    out.mkdir(exist_ok=True)
    b.run(b.src["qemu"] / "configure", "--prefix=/", "--target-list=arm-softmmu",
          "--without-default-features", "--enable-system", "--enable-tcg", "--enable-fdt=system",
          "--disable-download", "--disable-docs", "--disable-install-blobs", "--disable-werror",
          "--cc=gcc -static-libgcc", "--cxx=g++ -static-libgcc -static-libstdc++",
          f"--extra-cflags=-I{b.deps}/include", f"--extra-ldflags=-L{b.deps}/lib", cwd=out)
    b.run("ninja", f"-j{b.jobs}", "qemu-system-arm", cwd=out)
    (b.stage / "bin").mkdir()
    shutil.copy(out / "qemu-system-arm", b.stage / "bin")


def build_openfoam(b: Build) -> None:
    b.zlib()
    version = PINS["sources"]["openfoam"]["version"]
    # OpenFOAM looks for the ThirdParty folder next to itself.
    foam, third = b.src["openfoam"], b.src["openfoam-thirdparty"]
    beside = foam.parent / f"ThirdParty-{version}"
    if not beside.is_symlink():
        beside.symlink_to(third)
    (foam / "etc/prefs.sh").write_text("export WM_MPLIB=OPENMPI\n", encoding="utf-8")
    # bashrc clears FOAM_EXTRA_*, so they come after it.
    setup = (f'. "{foam}/etc/bashrc" || true\nset -e\nexport WM_NCOMPPROCS={b.jobs}\n'
             f'export FOAM_EXTRA_CXXFLAGS="-I{b.deps}/include"\n'
             f'export FOAM_EXTRA_LDFLAGS="-L{b.deps}/lib"\n')
    # Scotch is C from before C23, and takes no flags from outside.
    write_script(b.root / "bin/gcc", 'exec /usr/bin/gcc -std=gnu17 "$@"\n')
    clean = {"CC": "gcc", "CXX": "g++", "CFLAGS": "-O2 -std=gnu17", "LDFLAGS": "", "CPPFLAGS": ""}

    def foam_run(script: str) -> None:
        b.run("bash", "-c", setup + script, cwd=foam, env=clean)

    foam_run('cd "$WM_THIRD_PARTY_DIR"\n./makeOPENMPI openmpi-4.1.2 -- --with-hwloc=internal '
             "--with-libevent=internal --with-pmix=internal --with-zlib=no --without-ucx "
             "--without-ofi --without-verbs --without-slurm --without-cuda --without-libnl "
             "--disable-hwloc-pci --disable-libudev "
             "--disable-mca-dso --disable-oshmem --disable-man-pages")
    foam_run('cd "$WM_THIRD_PARTY_DIR"\n./makeSCOTCH')
    foam_run("wmake/src/Allmake\nsrc/Allwmake")
    # surfaceFeatureExtract has a small library of its own.
    foam_run("wmake applications/utilities/surface/surfaceFeatureExtract/extractionMethod\n"
             + "".join(f"wmake applications/{app}\n" for app in OPENFOAM_APPS))
    out = b.stage / f"OpenFOAM-{version}"
    out.mkdir()
    for part in ("bin", "etc", "META-INFO"):
        shutil.copytree(foam / part, out / part, symlinks=True)
    case = "tutorials/incompressible/simpleFoam/pitzDaily"  # for check_helper_tool.sh
    shutil.copytree(foam / case, out / case)
    built = next(path for path in (foam / "platforms").iterdir() if (path / "bin").is_dir())
    for part in ("bin", "lib"):
        shutil.copytree(built / part, out / "platforms" / built.name / part, symlinks=True)
    shutil.copytree(third / "platforms", b.stage / beside.name / "platforms", symlinks=True,
                    ignore=shutil.ignore_patterns("*.a", "*.la", "include", "man", "doc"))
    # Only this computer: otherwise mpirun does not start without ssh.
    for conf in (b.stage / beside.name).rglob("openmpi-mca-params.conf"):
        with conf.open("a", encoding="utf-8") as stream:
            stream.write("plm = isolated\n")
    # OpenMPI and Scotch remember the build folder. OpenFOAM's bashrc says where they are.
    for path in (b.stage / beside.name).rglob("*"):
        if is_elf(path):
            b.run("patchelf", "--remove-rpath", path, cwd=b.root)


def build_prusa_slicer(b: Build) -> None:
    src, prefix = b.src["prusa-slicer"], b.root / "prusa-deps"
    replace_text(src / "deps/CMakeLists.txt", "list(APPEND SYSTEM_PROVIDED_PACKAGES ZLIB)",
                 "# ZLIB is built here too")
    replace_text(src / "deps/+PNG/PNG.cmake", "if (MSVC OR APPLE)", "if (TRUE)")  # and so is PNG
    # The project pins its libraries itself, each with a SHA-256. Without the window these
    # are not needed.
    b.run("cmake", "-S", src / "deps", "-B", b.root / "deps-build", "-DCMAKE_BUILD_TYPE=Release",
          f"-DPrusaSlicer_deps_DEP_INSTALL_PREFIX={prefix}",
          f"-DPrusaSlicer_deps_DEP_DOWNLOAD_DIR={b.sources / 'prusa-slicer-deps'}",
          "-DPrusaSlicer_deps_PACKAGE_EXCLUDES=wxWidgets|OpenCSG|Catch2", cwd=b.root)
    b.run("cmake", "--build", b.root / "deps-build", "--parallel", "1", cwd=b.root,
          # -k: one run shows every library that does not build.
          env={"CMAKE_BUILD_PARALLEL_LEVEL": str(b.jobs), "MAKEFLAGS": f"-k -j{b.jobs}",
               "MAKEINFO": "true"})  # no manuals
    out = b.root / "slicer-build"
    b.run("cmake", "-S", src, "-B", out, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
          "-DSLIC3R_GUI=OFF", "-DSLIC3R_STATIC=ON", "-DSLIC3R_PCH=OFF", "-DSLIC3R_FHS=OFF",
          "-DSLIC3R_BUILD_TESTS=OFF", f"-DCMAKE_PREFIX_PATH={prefix}", cwd=b.root,
          # DBus is asked for at configure time and only used by the window.
          env={"PKG_CONFIG_LIBDIR": f"{prefix}/lib/pkgconfig:{prefix}/lib64/pkgconfig:"
                                    "/usr/lib64/pkgconfig:/usr/share/pkgconfig"})
    b.run("cmake", "--build", out, "--parallel", str(b.jobs), "--target", "PrusaSlicer", cwd=b.root)
    (b.stage / "bin").mkdir()
    program = b.stage / "bin/prusa-slicer"
    shutil.copy(out / "src/prusa-slicer", program)
    # Only the window uses the project's old OpenSSL, whose license conflicts with the AGPL.
    if b"OpenSSL 1.1" in program.read_bytes():
        raise BuildError("prusa-slicer contains OpenSSL 1.1, so it may not be handed out")
    shutil.copytree(src / "resources", b.stage / "resources",
                    ignore=shutil.ignore_patterns("localization", "udev", "icons", "fonts"))


RECIPES = {
    "libredwg": build_libredwg, "calculix": build_calculix, "ngspice": build_ngspice,
    "git": build_git, "openocd": build_openocd, "qemu": build_qemu,
    "openfoam": build_openfoam, "prusa-slicer": build_prusa_slicer,
}


def is_elf(path: Path) -> bool:
    if path.is_symlink() or not path.is_file():
        return False
    with path.open("rb") as stream:
        return stream.read(4) == b"\x7fELF"


def elf_problems(name: str, dump: str, bundled: set[str], system: set[str]) -> list[str]:
    """What `objdump -p` shows that would stop this file running on another computer."""
    problems = [f"{name} needs {lib}, which is not in the package"
                for lib in re.findall(r"(?m)^\s*NEEDED\s+(\S+)", dump)
                if not GLIBC.match(lib) and lib not in bundled | system]
    limit = tuple(map(int, PINS["glibc"].split(".")))
    for found in sorted(set(re.findall(r"\bGLIBC_(\d+(?:\.\d+)+)", dump))):
        if tuple(map(int, found.split(".")))[:2] > limit:
            problems.append(f"{name} needs glibc {found}, newer than {PINS['glibc']}")
    for path in re.findall(r"(?m)^\s*(?:RPATH|RUNPATH)\s+(\S+)", dump):
        problems += [f"{name} looks for libraries in {part}"
                     for part in path.split(":") if not part.startswith("$ORIGIN")]
    return problems


def finish(b: Build) -> None:
    """Drop what only compiling needs, strip, and refuse a package that needs anything else."""
    for pattern in ("*.a", "*.la", "*.pc"):
        for path in b.stage.rglob(pattern):
            path.unlink()
    for name in ("include", "share/man", "share/doc", "share/info"):
        shutil.rmtree(b.stage / name, ignore_errors=True)
    files = [path for path in b.stage.rglob("*") if is_elf(path)]
    if not files:
        raise BuildError(f"{b.tool}: the build produced no program")
    bundled = {path.name for path in b.stage.rglob("*.so*")}
    system = set(PINS["tools"][b.tool].get("system", []))
    problems = []
    for path in files:
        b.run("strip", "--strip-unneeded", path, cwd=b.root)
        dump = subprocess.run(["objdump", "-p", path], check=True, capture_output=True,
                              text=True).stdout
        problems += elf_problems(str(path.relative_to(b.stage)), dump, bundled, system)
    if problems:
        raise BuildError(f"{b.tool} would not run elsewhere:\n  " + "\n  ".join(problems))


def archived_licenses(archive: Path) -> dict[str, bytes]:
    """The license files in the top folder of a source archive, else one folder deeper."""
    named = r"(COPYING|LICEN[CS]E|COPYRIGHT|OCCT_LGPL_EXCEPTION)[^/]*$"
    if zipfile.is_zipfile(archive):
        with zipfile.ZipFile(archive) as pack_file:
            files = {name: pack_file.read(name) for name in pack_file.namelist()
                     if re.search("licen|copy", name, re.I) and not name.endswith("/")}
    else:
        with tarfile.open(archive) as tar:
            files = {info.name: tar.extractfile(info).read() for info in tar
                     if info.isfile() and re.search("licen|copy", info.name, re.I)}
    for place in (f"^[^/]+/{named}", f"^[^/]+/(LICENSES/[^/]+$|[^/]+/{named})"):
        found = {Path(name).name: text for name, text in files.items()
                 if re.match(place, name, re.I)}
        if found:
            return found
    return {}


def add_licenses(tool: str, src: dict[str, Path], stage: Path, extra: list[Path]) -> None:
    """Put every shipped source's license text, and where the source is from, in the package."""
    recipe, folder = PINS["tools"][tool], stage / "licenses"
    listed = []
    for name in recipe["sources"]:
        if name in recipe.get("build_only", []):
            continue
        pin = PINS["sources"][name]
        for pattern in pin["license_files"]:
            found = sorted(src[name].glob(pattern))
            if not found:
                raise BuildError(f"{name}: license file {pattern} is not in the source")
            for path in found:
                target = folder / name / path.relative_to(src[name])
                target.parent.mkdir(parents=True, exist_ok=True)
                (shutil.copytree if path.is_dir() else shutil.copyfile)(path, target)
        listed.append({"name": name, **{key: pin[key] for key in
                                        ("version", "license", "url", "sha256")}})
    for target, ref in recipe.get("license_text", {}).items():
        name, path = ref.split("/", 1)
        folder.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(src[name] / path, folder / target)
    folder.mkdir(parents=True, exist_ok=True)
    for archive in extra:
        texts = archived_licenses(archive)
        if not texts:
            raise BuildError(f"{archive.name}: no license file found")
        (folder / archive.parent.name).mkdir(exist_ok=True)
        for name, text in texts.items():
            (folder / archive.parent.name / name).write_bytes(text)
        listed.append({"name": archive.name, "sha256": sha256(archive)})
    (folder / "SOURCES.json").write_text(json.dumps(listed, indent=2) + "\n", encoding="utf-8",
                                         newline="\n")


def pack(folder: Path, archive: Path) -> dict[str, object]:
    """Write a .tar.xz whose bytes depend only on the files, not on who built it or when."""
    def plain(info: tarfile.TarInfo) -> tarfile.TarInfo:
        info.uid = info.gid = info.mtime = 0
        info.uname = info.gname = ""
        info.mode = 0o755 if info.isdir() or info.mode & 0o100 else 0o644
        return info

    archive.parent.mkdir(parents=True, exist_ok=True)
    with tarfile.open(archive, "w:xz", format=tarfile.GNU_FORMAT) as tar:
        for path in sorted(folder.rglob("*"), key=lambda p: p.relative_to(folder).as_posix()):
            tar.add(path, path.relative_to(folder).as_posix(), recursive=False, filter=plain)
    return {"file": archive.name, "size": archive.stat().st_size, "sha256": sha256(archive)}


def pack_source(tool: str, sources: Path, extra: list[Path], archive: Path) -> dict[str, object]:
    """Everything needed to build the program again: its exact sources and these scripts."""
    with tarfile.open(archive, "w", format=tarfile.GNU_FORMAT) as tar:
        for path in sorted(HERE / name for name in SCRIPTS):
            tar.add(path, path.name)
        for name in needed_sources(tool):
            path = fetch(name, sources)
            tar.add(path, f"sources/{path.name}")
        for path in extra:
            tar.add(path, f"sources/{path.relative_to(sources).as_posix()}")
    return {"file": archive.name, "size": archive.stat().st_size, "sha256": sha256(archive)}


def package_path(tool: str, out: Path) -> Path:
    version = PINS["sources"][PINS["tools"][tool]["sources"][0]]["version"]
    return out / f"{tool}-{version}-linux-x86_64.tar.xz"


def unpack_package(archive: Path, folder: Path) -> None:
    shutil.rmtree(folder, ignore_errors=True)
    with tarfile.open(archive) as tar:
        tar.extractall(folder, filter="tar")


def test_command(engine: str, image: str, setup: str, tool: str, folder: Path) -> list[str]:
    return [engine, "run", "--rm", "--memory=8g", "--cpus=3", "--security-opt", "label=disable",
            "-v", f"{folder}:/tool:ro", "-v", f"{HERE / CHECK}:/check.sh:ro", image,
            "bash", "-c", f"({setup}) > /tmp/setup.log 2>&1 || {{ cat /tmp/setup.log; exit 1; }}; "
                          f"bash /check.sh {tool} /tool"]


def flow_error(engine: str, image: str, folder: Path) -> str:
    """What the app's own check has against this OpenFOAM: exact channel flow, all directions."""
    sys.path.insert(0, str(HERE.parents[1]))
    from services.sim.foam_check import check_build
    from services.sim.foam_runner import FoamError

    def run(case: str, app: str, _args: list[str]) -> None:
        done = subprocess.run(
            [engine, "run", "--rm", "--memory=8g", "--cpus=3", "--security-opt", "label=disable",
             "-v", f"{folder}:/tool:ro", "-v", f"{case}:/case", "-w", "/case", image, "bash", "-c",
             f". /tool/OpenFOAM-*/etc/bashrc; {app}"],
            capture_output=True, text=True, stdin=subprocess.DEVNULL)
        if done.returncode:
            raise FoamError(app, done.returncode, (done.stdout + done.stderr)[-2000:])

    try:
        check_build(run)
    except FoamError as error:
        return str(error)
    return ""


def test(tool: str, work: Path, out: Path, engine: str) -> bool:
    """Give the finished package a real job in a clean container of each supported system."""
    folder = work / f"{tool}-test"
    unpack_package(package_path(tool, out), folder)
    good = True
    for image, setup in PINS["systems"].items():
        done = subprocess.run(test_command(engine, image, setup, tool, folder),
                              capture_output=True, text=True, stdin=subprocess.DEVNULL)
        problem = (f"{done.stdout}{done.stderr}\nexit code {done.returncode}" if done.returncode
                   else "")
        if tool == "openfoam" and not problem:
            problem = flow_error(engine, image, folder)
        print(f"{image}: {'FAILED' if problem else 'OK'}", flush=True)
        if problem:
            print("\n".join(problem.splitlines()[-30:]))
            good = False
    shutil.rmtree(folder)
    return good


def build(tool: str, work: Path, sources: Path, out: Path, jobs: int) -> dict[str, object]:
    recipe = PINS["tools"][tool]
    missing = [name for name in ["gcc", "g++", "make", "objdump", "strip", "pkg-config",
                                 *recipe.get("host", [])] if not shutil.which(name)]
    if missing:
        raise BuildError(f"{tool}: install first: {', '.join(missing)}")
    # Some of these projects start one job per processor whatever they are told. Holding the
    # whole build to `jobs` processors keeps the rest of the computer free.
    os.sched_setaffinity(0, sorted(os.sched_getaffinity(0))[:jobs])
    os.nice(15)
    b = Build(tool, work, sources, jobs)
    b.link_static_runtime()
    RECIPES[tool](b)
    finish(b)
    extra = []
    if tool == "prusa-slicer":
        extra = sorted(p for p in (sources / "prusa-slicer-deps").rglob("*") if p.is_file())
    add_licenses(tool, b.src, b.stage, extra)
    archive = package_path(tool, out)
    result = pack(b.stage, archive)
    result["source"] = pack_source(tool, sources, extra, out / archive.name.replace(
        "-linux-x86_64.tar.xz", "-source.tar"))
    unpack_package(archive, b.root / "moved")
    b.run("bash", HERE / CHECK, tool, b.root / "moved", cwd=b.root,
          env={"PATH": "/usr/bin:/bin"})
    archive.with_name(archive.name + ".json").write_text(json.dumps(result, indent=2) + "\n",
                                                         encoding="utf-8")
    return result


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--sources", type=Path, default=Path("sources"), help="folder for source archives")
    commands = parser.add_subparsers(dest="command", required=True)
    get = commands.add_parser("fetch")
    get.add_argument("tools", nargs="*", metavar="TOOL")
    one = commands.add_parser("build")
    one.add_argument("tool", choices=RECIPES)
    one.add_argument("--work", type=Path, required=True, help="folder for compiling")
    one.add_argument("--out", type=Path, required=True, help="folder for the finished archive")
    one.add_argument("--jobs", type=int, choices=(1, 2, 3), default=2)
    trial = commands.add_parser("test")
    trial.add_argument("tool", choices=RECIPES)
    trial.add_argument("--work", type=Path, required=True)
    trial.add_argument("--out", type=Path, required=True)
    trial.add_argument("--engine", default="podman", choices=("podman", "docker"))
    args = parser.parse_args()
    try:
        if args.command == "fetch":
            unknown = set(args.tools) - set(RECIPES)
            if unknown:
                parser.error(f"unknown program: {', '.join(sorted(unknown))}")
            tools = args.tools or list(RECIPES)
            for name in dict.fromkeys(name for tool in tools for name in needed_sources(tool)):
                print(fetch(name, args.sources), flush=True)
        elif args.command == "test":
            return 0 if test(args.tool, args.work.resolve(), args.out.resolve(), args.engine) else 1
        else:
            print(json.dumps(build(args.tool, args.work.resolve(), args.sources.resolve(),
                                   args.out.resolve(), args.jobs)))
    except (BuildError, OSError, tarfile.TarError) as error:
        print(f"error: {error}")
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
