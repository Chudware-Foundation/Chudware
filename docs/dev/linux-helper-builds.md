# Building the Linux helper programs

Eight helper programs have no official Linux build that Chudware's setup can install without
administrator rights: LibreDWG, CalculiX, ngspice, Git, OpenOCD, QEMU (Arm), OpenFOAM and
PrusaSlicer. Chudware compiles these itself. It does not use other people's builds of them.

[`packaging/linux/helper_tools.json`](../../packaging/linux/helper_tools.json) pins each source
version by URL and SHA-256, with its license.
[`packaging/linux/build_helper_tools.py`](../../packaging/linux/build_helper_tools.py) compiles
one program at a time. They stay separate programs: nothing here is linked into Chudware.

## Before you start

- **Agree a time with whoever runs the builds and releases**, and wait for their go-ahead. Never
  start a program while a GitHub job is running on the machine (`pgrep -x Runner.Worker` finds
  one). If a release needs the machine, stop at once: `podman stop -t 10 helper-build`. The same
  command later continues where the build stopped.
- Build in the `fedora:44` container that the Linux packages are built in, with rootless podman.
- Compile one program at a time. `--jobs` goes up to 3, and the script holds the whole build,
  including projects that ignore the setting, to that many processors at low priority. The
  container gets at most 8 GB of memory.
- On `hunter-pc` everything goes in `/home/hunter/chudware-helper-builds`, and stays under 100 GB.
  Delete a program's folder in `build/` once its output is checked. Keep `sources/` and `output/`.

## Steps

From a checkout, on the build machine:

```bash
base=/home/hunter/chudware-helper-builds
mkdir -p $base/{sources,build,output}
podman build -t helper-build - <<'EOF'
FROM fedora:44
RUN dnf -y install gcc gcc-c++ gcc-gfortran libstdc++-static libgfortran-static \
    libquadmath-static make cmake ninja-build pkgconf-pkg-config binutils autoconf automake \
    libtool bison flex flex-devel m4 perl patch diffutils file which xz bzip2 unzip python3 \
    python3-packaging python3-pip python3-setuptools python3-wheel git-core patchelf \
    dbus-devel mesa-libGL-devel mesa-libGLU-devel
EOF
pgrep -x Runner.Worker || podman run --rm --name helper-build --memory=8g --memory-swap=8g \
  --security-opt label=disable -v "$PWD/packaging/linux:/scripts:ro" -v $base:/base helper-build \
  python3 /scripts/build_helper_tools.py --sources /base/sources \
  build libredwg --work /base/build --out /base/output --jobs 3
python3 packaging/linux/build_helper_tools.py test libredwg --work $base/build --out $base/output
```

`build` stops if a checksum differs, if a license text is missing, or if a program needs a library
that is neither in its package nor part of glibc. It writes the program's `.tar.xz`, a
`-source.tar` and a `.json` with the size and SHA-256 of both.

## Running on every supported system

The Linux packages support glibc 2.43 and newer: Fedora 44, Ubuntu 26.04 and current Arch. The
programs have to run on the same systems. Four things check that:

1. **Libraries.** `build` reads every compiled file and refuses one that needs a library outside
   its package, a glibc newer than 2.43, or a fixed build folder. GCC's own libraries are linked
   in. The one exception is OpenFOAM, whose many libraries share the system's C++ library.
2. **Processors.** Everything is compiled for plain x86-64. OpenBLAS holds code for several
   processors and picks one when it starts.
3. **A real job on each system.** `test` unpacks the finished package read-only in a clean
   container of each system and runs
   [`check_helper_tool.sh`](../../packaging/linux/check_helper_tool.sh): a loaded cube in
   CalculiX, a circuit with a code model in ngspice, a DWG drawing converted in LibreDWG, a
   commit, clone and HTTPS request in Git, a board script in OpenOCD, Arm code in QEMU, a parallel
   flow case in OpenFOAM and a sliced part in PrusaSlicer. OpenFOAM also has to pass the exact
   channel flow check that the app itself uses, which is why `test` runs from a checkout. A program that fails on one system is
   not published. The systems are the ones `smoke_distros.sh` installs the packages on, and a
   test keeps the two lists the same.
4. **Inside the app.** Before the pull request that adds them to setup, setup installs them in
   the packaged app on each of the three systems, and one feature per program is used from there.
   The app starts programs with its own library folder first, which the containers do not cover.

Containers share the host's kernel and processor, so they cannot show a problem with an older
processor. OpenOCD with a real probe also needs a check by hand.

## Order

Quick ones first, so problems with the method show up early. The times are from `hunter-pc` with
three processors, while other work was running there.

| Program | Build time | Worth knowing |
|---|---|---|
| LibreDWG 0.15 | 4 min (0.14) | Only `dwg2dxf` is packed, the one program Chudware starts |
| ngspice 47 | 4 min | The starter script tells it where its code models are |
| OpenOCD 0.12.0 | 1.5 min | Not tried with a real probe |
| Git 2.56.1 | 2.5 min | HTTPS uses mbedTLS, because OpenSSL's license rules out shipping it linked into Git |
| CalculiX 2.24 | 10 min | Most of that is OpenBLAS. Its bending, vibration, buckling and heat results match the formulas |
| QEMU 11.1.0 | 5 min | Arm only, no optional parts |
| PrusaSlicer 2.9.6 | 1 h 20 min | Command line only. Most of that is its own pinned libraries, OCCT and Z3 above all |
| OpenFOAM v2412 | 2 h 20 min | Only the programs `services/sim/foam_runner.py` needs, with its own OpenMPI, which is set to run on one computer so that it does not ask for ssh. Uses the system's C++ library |

To add one program to OpenFOAM, compile only that one against the libraries of the published
package. In the same build folder (`/base/build/openfoam/src/openfoam`) with the same compiler the
result is byte for byte that of a full build; recompile a program the package already has to prove it.

If one of them turns out not to be practical, leave it out, keep its entry in the `gaps` list of
`scripts/release_tools.json`, and say so. Do not replace it with someone else's build.

## Publishing

Most of these programs are under the GPL, and PrusaSlicer is under the AGPL. Whoever hands out a
program built by us also has to hand out its exact source and the scripts that built it.

- They get GitHub releases of their own, marked as **pre-releases**: `linux-tools-1` has the first
  six, `linux-tools-2` has OpenFOAM and PrusaSlicer, `linux-tools-3` has LibreDWG 0.15, and
  `linux-tools-4` has OpenFOAM with one more solver.
  The updater, `install.sh` and the website read the latest full release, and `release.yml` the
  newest one that is not a pre-release, so none of them can pick it up. A tag without `v` in front
  starts no release build.
- Put the tag on a commit of its own that holds the build scripts and is **not in `master`'s
  history**. The build takes Chudware's version from `git describe --tags`, which uses the nearest
  tag in the history whatever its name is.
- Never replace a published file: the app pins its SHA-256. New versions go to a new `linux-tools-<n>` release.
  Never delete one of these releases while a version of the app still downloads from it.
- The release text says that these are unofficial builds made for Chudware, and links each
  original project.
- Publish the `.tar.xz` and its `-source.tar` **on the same release page, always together**. The
  `-source.tar` holds every source archive that went into the program, unchanged, and the pins and
  scripts from `packaging/linux/`. The recipes make their small source changes themselves, so the
  scripts are the whole record of them.
- Keep the source up for as long as the program can be downloaded, including for older versions of
  the app.
- The program's `licenses/` folder holds every license text and `SOURCES.json`, which names each
  source, its version, its address and its SHA-256.
- They stay separate programs that Chudware starts. Nothing in Chudware links to them, imports
  them or puts them inside its own packages; setup downloads them.

Only the person in charge of releases publishes them. After that, one pull request adds the entries
to `services/installer/tools.lock.json`, removes the gaps from `scripts/release_tools.json` and
`setUpHere()`, changes the rows in `contracts/licenses.md` from planned to installed by setup, adds
the programs to `THIRD_PARTY_NOTICES.md` as handed out by Chudware with their source address, and
makes `foam_runner.py` look for OpenFOAM in the tools folder.
