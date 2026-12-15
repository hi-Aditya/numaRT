#!/bin/sh
# Long soak: loops the concurrency suites with RANDOMISED stress seeds for a wall-clock budget and logs every
# iteration (config, seed base, result, duration). A failure stops the soak and prints how to reproduce it.
set -u
DIRS=$(echo "${1:?usage: soak.sh dir[:dir...] [minutes] [log]}" | tr ':' ' ')
MIN=${2:-30}; LOG=${3:-/dev/stdout}
END=$(( $(date +%s) + MIN * 60 )); IT=0
echo "soak start $(date -u +%FT%TZ) budget=${MIN}min dirs=[$DIRS] host=$(uname -nr)" >> "$LOG"
while [ "$(date +%s)" -lt "$END" ]; do
  for D in $DIRS; do
    [ "$(date +%s)" -lt "$END" ] || break
    IT=$((IT+1))
    BASE=$(( ( $(od -An -N4 -tu4 /dev/urandom) ) % 1000000 ))
    # TSan builds are ~10x slower: fewer seeds there, same randomisation.
    case "$D" in *tsan*) N=3; SC=1;; *asan*) N=6; SC=2;; *) N=12; SC=3;; esac
    T0=$(date +%s)
    NUMART_STRESS_SEED_BASE=$BASE NUMART_STRESS_SEEDS=$N NUMART_STRESS_SCALE=$SC NUMART_TEST_TIMEOUT=900 \
      "$D/tests/test_stress" > /tmp/soak_out.$$ 2>&1; RC=$?
    # alternate with the other concurrency suites so shutdown/steal/park paths all get exercised
    R2=0
    for T in test_stealing test_runtime; do
      NUMART_TEST_TIMEOUT=900 "$D/tests/$T" > /tmp/soak_out2.$$ 2>&1 || { R2=1; cp /tmp/soak_out2.$$ /tmp/soak_fail_$T.$$; }
    done
    T1=$(date +%s)
    echo "iter=$IT dir=$D seed_base=$BASE seeds=$N scale=$SC stress_rc=$RC other_suites_rc=$R2 secs=$((T1-T0))" >> "$LOG"
    if [ $RC -ne 0 ] || [ $R2 -ne 0 ]; then
      echo "FAILURE: reproduce with NUMART_STRESS_SEED_BASE=$BASE NUMART_STRESS_SEEDS=$N NUMART_STRESS_SCALE=$SC $D/tests/test_stress" >> "$LOG"
      tail -20 /tmp/soak_out.$$ >> "$LOG"; exit 1
    fi
  done
done
echo "soak end $(date -u +%FT%TZ) iterations=$IT result=PASS" >> "$LOG"
