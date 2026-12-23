#!/usr/bin/env bash
# Engine, tests and app for contact-real-parts: 3 jobs, nice 19, paused while under 6 GB is free.
cd ~/Repositories/worktrees/contact-real-parts || exit 1
export CMAKE_BUILD_PARALLEL_LEVEL=3
free_gb() { awk '/MemAvailable/ {print int($2/1048576)}' /proc/meminfo; }
me=$(ps -o sid= $$ | tr -d ' ')
( p=0; while kill -0 $$ 2>/dev/null; do f=$(free_gb)
    if [ $p = 0 ] && [ $f -lt 6 ]; then pkill -STOP -s $me 'cc1plus|ninja'; p=1; echo "$(date +%T) paused, $f GB free"
    elif [ $p = 1 ] && [ $f -ge 8 ]; then pkill -CONT -s $me 'cc1plus|ninja'; p=0; echo "$(date +%T) resumed, $f GB free"; fi
    sleep 4; done ) &
step() { echo "=== $(date +%T) $1"; shift; "$@" || { echo "FAILED $?"; exit 1; }; }
[ -f core/build-occt-linux/build.ninja ] || step "configure engine" cmake -S core -B core/build-occt-linux -G Ninja -DCMAKE_BUILD_TYPE=Release -DCHUDWARE_WITH_OCCT=ON -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
step "engine" ./build.sh daemon
step "tests" cmake --build core/build-occt-linux -j3 --target test_fea_contact test_joint_finder test_mechanical
[ -f host/build-linux/build.ninja ] || step "configure app" cmake -S host -B host/build-linux -G Ninja -DCMAKE_BUILD_TYPE=Release -DCHUDWARE_ENABLE_CEF=OFF
step "app" cmake --build host/build-linux -j3 --target Chudware
echo "=== $(date +%T) ALL BUILT"
