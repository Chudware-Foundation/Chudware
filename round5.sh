#!/usr/bin/env bash
# Newest pushed commit of the branch: build it, then every test. Usage: round3.sh
C=~/.cache/contact-real-parts; W=~/Repositories/worktrees/contact-real-parts; cd $W || exit 1
git checkout -q -- . && git fetch -q origin feat/contact-study-real-parts && git checkout -q --detach FETCH_HEAD && git log -1 --format='== round 5 on %h %s'
$C/build.sh > $C/build.log 2>&1; grep -E "^===|FAILED|error:" $C/build.log
grep -q "ALL BUILT" $C/build.log || { echo "== ROUND 5 DONE, build failed"; exit 1; }
B=$W/core/build-occt-linux/bin
export CHUDWARE_LIBCHUDWARE=$B/libchudware.so CHUDWARE_ENGINE_DAEMON=0 CHUDWARE_SOURCE_DIR=$W OMP_NUM_THREADS=2 OPENBLAS_NUM_THREADS=2 OMP_WAIT_POLICY=passive LP_NUM_THREADS=2
room() { until [ $(awk '/MemAvailable/ {print int($2/1048576)}' /proc/meminfo) -ge 6 ]; do sleep 4; done; }
clean() { H=$C/$1; rm -rf $H; mkdir -p $H/{cfg,data,cache,state,run}; export HOME=$H XDG_CONFIG_HOME=$H/cfg XDG_DATA_HOME=$H/data XDG_CACHE_HOME=$H/cache XDG_STATE_HOME=$H/state; }
engine() { for t in test_fea_contact test_joint_finder test_mechanical; do room; nice -n 19 $B/$t > $C/$t.log 2>&1; echo "== $t: $(grep 'test cases' $C/$t.log) $(date +%T)"; done; }
live() { clean home_live; room; nice -n 19 $W/.venv-mcp/bin/python -m pytest -q -rA -p no:cacheprovider services/mcp/test_fea_contact_live.py services/mcp/test_cad_sim_tools.py services/mcp/test_gsl_tools.py services/mcp/test_mcp_freshness.py services/deliverables > $C/live.log 2>&1
  echo "== live $(date +%T)"; grep -E "^(FAILED|ERROR|SKIPPED|E  )|test_fea_contact_live.*|passed|failed" $C/live.log | grep -E "^(PASSED|FAILED|ERROR|SKIPPED|E  )|passed|failed" | cut -c1-300; }
click() { clean shot_$1; room; cd $H/run
  CHUDWARE_REPO=$W CHUDWARE_THEME=$1 CHUDWARE_SHOT=contact_joints timeout 2400 nice -n 19 xvfb-run -a -s "-screen 0 1920x1200x24" $W/host/build-linux/bin/chudware --ui-screenshot $H/run/shot.png > $H/out.txt 2>&1
  echo "== click test, $1: exit $? $(date +%T)"; grep -E "\[design-calc\]" $H/out.txt
  r=$(find $H/run -name report.json -path "*contact_joints*" | head -1); [ -n "$r" ] && python3 -c "
import json,sys
for c in json.load(open(sys.argv[1]))['checks']: print(' ',c['name'],'ok' if c['ok'] else 'FAILED '+json.dumps(c.get('evidence'))[:1500])" $r; }
(engine) & (live) & (click dark; click light) & wait
echo "== ROUND 5 DONE $(date +%T)"
