#!/usr/bin/env bash
# probe.sh <tag> <args...>: one probe in its own home
C=~/.cache/contact-real-parts; W=~/Repositories/worktrees/contact-real-parts; B=$W/core/build-occt-linux/bin
export CHUDWARE_LIBCHUDWARE=$B/libchudware.so CHUDWARE_ENGINE_DAEMON=0 CHUDWARE_SOURCE_DIR=$W OMP_NUM_THREADS=2 OPENBLAS_NUM_THREADS=2 OMP_WAIT_POLICY=passive
H=$C/probe_$1; shift; rm -rf $H; mkdir -p $H/{cfg,data,cache,state}; export HOME=$H XDG_CONFIG_HOME=$H/cfg XDG_DATA_HOME=$H/data XDG_CACHE_HOME=$H/cache XDG_STATE_HOME=$H/state
cd $H; nice -n 19 timeout 7000 $W/.venv-mcp/bin/python $C/loose_test.py "$@" 2>&1 | grep -v "WorkSess\|Step File\|^\s*$" | cut -c1-900
