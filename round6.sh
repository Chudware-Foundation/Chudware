#!/usr/bin/env bash
C=~/.cache/contact-real-parts; W=~/Repositories/worktrees/contact-real-parts; cd $W || exit 1
git checkout -q -- . && git fetch -q origin feat/contact-study-real-parts && git checkout -q --detach FETCH_HEAD && git log -1 --format='== round 6 on %h %s'
$C/build.sh > $C/build.log 2>&1; grep -q "ALL BUILT" $C/build.log || { echo "== ROUND 6 DONE, build failed"; exit 1; }
eval "$(sed -n '/^B=/p;/^export CHUDWARE_LIB/p;/^room()/p;/^clean()/p;/^click()/,/^live\|^(engine/p' $C/round5.sh | grep -v '^(engine')"
( click dark; click light ) & ( $C/ref.sh ref2 run $C/ref_new.json > $C/ref_new.txt 2>&1; echo "== figures $(date +%T)"; python3 $C/joint_ref.py diff $C/ref_51822d0eb.json $C/ref_new.json ) & wait
echo "== ROUND 6 DONE $(date +%T)"
