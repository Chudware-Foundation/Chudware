#!/usr/bin/env bash
# Give one of Chudware's own helper programs a small real job.
#
#   check_helper_tool.sh <program> <folder it is unpacked in>
#
# build_helper_tools.py runs this after a build and on every supported distribution. It needs
# only what a bare system has, and writes only to a temporary folder.
set -euo pipefail
name="$1"
tool="$(cd "$2" && pwd)"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
export HOME="$work"
cd "$work"

case "$name" in
libredwg)
    "$tool/bin/dwg2dxf" --version
    "$tool/bin/dwg2dxf" -o part.dxf "$tool/share/check/sample_2018.dwg"
    grep -q ENTITIES part.dxf
    grep -q EOF part.dxf
    ;;
calculix)
    # One 10 mm cube, fixed at the bottom and pulled at the top.
    cat > cube.inp <<'DECK'
*NODE,NSET=ALL
1,0,0,0
2,10,0,0
3,10,10,0
4,0,10,0
5,0,0,10
6,10,0,10
7,10,10,10
8,0,10,10
*ELEMENT,TYPE=C3D8,ELSET=CUBE
1,1,2,3,4,5,6,7,8
*MATERIAL,NAME=STEEL
*ELASTIC
210000,0.3
*SOLID SECTION,ELSET=CUBE,MATERIAL=STEEL
*BOUNDARY
1,1,3
2,2,3
3,3,3
4,3,3
4,1,1
*STEP
*STATIC
*CLOAD
5,3,250
6,3,250
7,3,250
8,3,250
*NODE PRINT,NSET=ALL
U
*END STEP
DECK
    OMP_NUM_THREADS=2 "$tool/bin/ccx" cube
    # 10 N/mm2 over 210000 N/mm2 stretches 10 mm by 4.76e-4 mm.
    awk '$1 == 7 && NF == 4 { found = 1; if ($4 < 4.7e-4 || $4 > 4.8e-4) exit 1 }
         END { if (!found) exit 1 }' cube.dat
    ;;
ngspice)
    # The limiter is one of the code models that the starter script has to locate.
    cat > circuit.cir <<'DECK'
divider and code model
v1 in 0 dc 10
r1 in out 1k
r2 out 0 1k
a1 out lim gain2
.model gain2 gain(gain=2)
r3 lim 0 1k
.control
op
print v(out) v(lim)
.endc
.end
DECK
    "$tool/bin/ngspice" -b circuit.cir | tee result.txt
    grep -qE 'v\(out\) = 5\.0*e\+00' result.txt
    grep -qE 'v\(lim\) = 1\.0*e\+01' result.txt
    ;;
git)
    export GIT_CONFIG_NOSYSTEM=1
    "$tool/bin/git" init -q project
    echo part > project/part
    "$tool/bin/git" -C project add part
    "$tool/bin/git" -C project -c user.name=check -c user.email=check@localhost commit -qm part
    "$tool/bin/git" clone -q "$work/project" copy
    [ "$(cat copy/part)" = part ]
    # HTTPS with the distribution's own certificates.
    "$tool/bin/git" ls-remote https://github.com/git/git.git refs/tags/v2.56.1 | grep -q v2.56.1
    ;;
openocd)
    "$tool/bin/openocd" --version
    # Finds its own scripts, without a probe.
    "$tool/bin/openocd" -c "adapter driver dummy; transport select jtag" -c "adapter speed 100" \
        -f target/stm32f4x.cfg -c shutdown
    ;;
qemu)
    # A Cortex-M3 program that asks the emulator to stop with success.
    printf '\x00\x10\x00\x20\x09\x00\x00\x00\x18\x20\x01\x49\xab\xbe\xfe\xe7\x26\x00\x02\x00' > fw.bin
    timeout 60 "$tool/bin/qemu-system-arm" -M mps2-an385 -cpu cortex-m3 -nographic -no-reboot \
        -semihosting -kernel fw.bin
    ;;
openfoam)
    foam="$(echo "$tool"/OpenFOAM-*)"
    set --  # bashrc would read our arguments as settings
    set +eu
    . "$foam/etc/bashrc"
    set -eu
    export OMPI_ALLOW_RUN_AS_ROOT=1 OMPI_ALLOW_RUN_AS_ROOT_CONFIRM=1
    for app in snappyHexMesh surfaceFeatureExtract splitMeshRegions buoyantSimpleFoam \
        chtMultiRegionFoam chtMultiRegionSimpleFoam; do
        "$app" -help > /dev/null
    done
    cp -r "$foam/tutorials/incompressible/simpleFoam/pitzDaily" case
    cd case
    sed -i 's/^endTime .*/endTime 20;/; s/^writeInterval .*/writeInterval 20;/' system/controlDict
    printf 'FoamFile { version 2.0; format ascii; class dictionary; object decomposeParDict; }\n%s\n' \
        'numberOfSubdomains 2; method scotch;' > system/decomposeParDict
    blockMesh > log
    decomposePar >> log
    mpirun --oversubscribe -np 2 simpleFoam -parallel >> log || { tail -n 40 log; exit 1; }
    reconstructPar >> log
    foamToVTK -latestTime >> log
    test -s 20/U
    ;;
prusa-slicer)
    "$tool/bin/prusa-slicer" --export-gcode --output box.gcode "$tool/resources/shapes/box.stl"
    grep -q '^G1 .*E' box.gcode
    ;;
*)
    echo "unknown program: $name" >&2
    exit 2
    ;;
esac
echo "$name: OK"
