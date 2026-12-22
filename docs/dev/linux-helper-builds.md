# Building the Linux helper programs

Eight helper programs have no official Linux build that Chudware's setup can install without
administrator rights: LibreDWG, CalculiX, ngspice, Git, OpenOCD, QEMU (Arm), OpenFOAM and
PrusaSlicer. Chudware compiles these itself. It does not use other people's builds of them.

[`packaging/linux/helper_tools.json`](../../packaging/linux/helper_tools.json) pins each source
version by URL and SHA-256, with its license.
[`packaging/linux/build_helper_tools.py`](../../packaging/linux/build_helper_tools.py) compiles
one program at a time. They stay separate programs: nothing here is linked into Chudware.

## Before you start

- **Agree a time with whoever runs the builds and releases.** Never compile these during a
  release or a gate run.
- Build on Linux in the same Fedora release that the Linux packages are built in. A program
  built there needs the same glibc as the app.
- Compile one program at a time. `--jobs` goes up to 3, and the script holds the whole build,
  including projects that ignore the setting, to that many processors at low priority.
- Keep the source, work and output folders outside the checkout.

Packages to install in the build container:

```bash
dnf install gcc gcc-c++ gcc-gfortran libstdc++-static libgfortran-static libquadmath-static \
  make cmake ninja-build pkgconf-pkg-config binutils bison flex flex-devel m4 perl patch diffutils \
  file which xz bzip2 unzip python3 python3-packaging dbus-devel mesa-libGL-devel mesa-libGLU-devel
```

## Steps

```bash
python3 packaging/linux/build_helper_tools.py --sources ~/helper-src fetch
python3 packaging/linux/build_helper_tools.py --sources ~/helper-src \
  build libredwg --work ~/helper-work --out ~/helper-out --jobs 2
```

The script stops if a checksum differs, if a license text is missing, or if a program needs a
library that is neither in its package nor part of glibc. It then unpacks the finished archive
into another folder and starts the program there. The result is a `.tar.xz` and a `.json` with
the size and SHA-256.

## Order

Quick ones first, so problems with the method show up early. Nothing has been compiled yet, so
the weight is a guess from the size of the source.

| Program | Weight | What could go wrong |
|---|---|---|
| LibreDWG 0.14 | small | Nothing known; `scripts/provision_libredwg.py` already builds this version |
| ngspice 47 | small | The starter script tells it where its code models are |
| OpenOCD 0.12.0 | small | Old C code with a new compiler |
| Git 2.56.1 | small | HTTPS uses mbedTLS, because OpenSSL's license rules out shipping it linked into Git |
| CalculiX 2.24 | medium | 1990s C and Fortran with a new compiler |
| QEMU 11.1.0 | medium | Arm only, no optional parts |
| PrusaSlicer 2.9.6 | large | Command line only. Its pinned libraries (Boost 1.83, OCCT 7.6.1) are older than the compiler. The least certain of the eight |
| OpenFOAM v2412 | largest | Only the programs `services/sim/foam_runner.py` needs, with its own OpenMPI. Uses the system's C++ library |

If one of them turns out not to be practical, leave it out, keep its entry in the `gaps` list of
`scripts/release_tools.json`, and say so. Do not replace it with someone else's build.

## After a build

1. Run the feature that uses the program on a clean Linux install, not only the start check: solve
   a CalculiX deck, slice a part, run an OpenFOAM case in parallel, run firmware in QEMU, clone
   over HTTPS, simulate a circuit, read a DWG.
2. The person in charge of releases publishes the archives **together with every source archive
   from `fetch`** (and `prusa-slicer-deps/`). The GPL and AGPL require the source to be offered
   wherever the program is.
3. In one pull request: add the entries to `services/installer/tools.lock.json`, remove the gaps
   from `scripts/release_tools.json` and `setUpHere()`, update `contracts/licenses.md`, and make
   `foam_runner.py` look for OpenFOAM in the tools folder.
