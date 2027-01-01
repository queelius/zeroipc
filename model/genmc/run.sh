#!/bin/bash
# run.sh [SCENARIO.CAPACITY...]   check the C queue under the C11 memory model.
#
# Each scenario runs undisturbed, then with thread 1 stopped before its first
# shared step, its second, and so on for as long as there is one.
# GENMC is the command to use; by default the genmc/genmc image.
set -u
cd "$(dirname "$0")/../.."
GENMC=${GENMC:-docker run --rm --cpus 2 -v $PWD:$PWD:ro genmc/genmc:latest genmc}

genmc() { $GENMC --rc11 --unroll=8 --disable-estimation -- -I$PWD/c/src "$@" $PWD/model/genmc/queue.c 2>&1; }
status=0
check() {  # check EXPECTED NAME OPTIONS...
  local expected=$1 name=$2 out found=error
  shift 2
  out=$(genmc "$@")
  grep -q 'No errors were detected' <<<"$out" && found=ok
  # An error must be one GenMC found in the queue, not one in the harness.
  [ $found = ok ] || grep -q 'Error: \(Safety violation\|Non-atomic race\)' <<<"$out" || found=broken
  [ $found = $expected ] || { status=1; name="$name NOT AS EXPECTED"; }
  echo "$name: $found, $(sed -n 's/.*complete executions explored: //p' <<<"$out") executions, $(sed -n 's/Total wall-clock time: //p' <<<"$out")"
  [ $found = $expected ] || grep -A2 'Error\|error:' <<<"$out" | head -8
}

[ $# -gt 0 ] || set -- 1.1 2.1 3.1 4.1 5.1 6.1 7.1 1.2 2.2 3.2 4.2 5.2 7.2
for case in "$@"; do
  options="-DSCENARIO=${case%.*} -DCAPACITY=${case#*.}"
  check ok "$case undisturbed" $options -DSTOP=0
  for ((stop = 1; ; ++stop)); do
    genmc $options -DSTOP=$stop -DREACH | grep -q 'No errors were detected' && break
    check ok "$case stopped before step $stop" $options -DSTOP=$stop
  done
done
# Each memory order matters, and so does learning of a death only after what
# the dead process did.
check error "3.1 with relaxed compare-and-swap" -DSCENARIO=3 -DCAPACITY=1 -DSTOP=0 -DWEAK_CAS
check error "3.1 with relaxed loads" -DSCENARIO=3 -DCAPACITY=1 -DSTOP=0 -DWEAK_LOAD
check error "7.1 with news that comes too early" -DSCENARIO=7 -DCAPACITY=1 -DSTOP=10 -DEARLY_NEWS
exit $status
