#!/bin/bash
# run.sh CASE...   check the queue model with TLC. TLA2TOOLS names tla2tools.jar.
# run.sh           lists the cases.
#
# A case is run three times. As written, it must pass. With a fault put in, it
# must fail, or the setting is too small to show anything. And all its work must
# be possible to finish, or passing would mean little.
set -u
cd "$(dirname "$0")"

# case   senders receivers Cap  M Start Pushes Pops Kills Number       check fault
CASES='
one1           2         2   1 16     0      1    1     1 OwnNumber    safe  LooksAgain=NoSecondLook
living1        2         2   1 16     0      1    1     0 OwnNumber    safe  Gone=AlwaysGone
all1           2         2   1 16     0      2    2     4 OwnNumber    safe  LooksAgain=NoSecondLook
two2           2         2   2 16     0      2    2     2 OwnNumber    safe  LooksAgain=NoSecondLook
two3           2         2   3 24     0      2    2     2 OwnNumber    safe  LooksAgain=NoSecondLook
senders2       3         2   2 16     0      1    2     2 OwnNumber    safe  LooksAgain=NoSecondLook
receivers2     2         3   2 16     0      2    1     2 OwnNumber    safe  LooksAgain=NoSecondLook
wrap1          2         2   1 16    15      2    2     1 OwnNumber    safe  Ahead=PlainAhead
wrap2          2         2   2 16    15      2    2     1 OwnNumber    safe  Ahead=PlainAhead
shared1        2         2   1 16     0      1    1     2 SharedNumber safe  Gone=FirstDeathCounts
shared2        2         2   2 16     0      2    1     2 SharedNumber safe  Gone=FirstDeathCounts
progress1      2         2   1 16     0      1    1     1 OwnNumber    live  Helps=NoHelp
progress2      2         2   2 16     0      2    1     1 OwnNumber    live  Helps=NoHelp
'
[ $# -gt 0 ] || { echo "$CASES"; exit; }

names() { seq -s "$3" -f "$1%g" "$2"; }

settings() {  # settings KILLS FAULT CHECK
  echo CONSTANTS
  for p in $(names s $senders ' ') $(names r $receivers ' '); do echo "  $p = $p"; done
  cat <<END
  Senders = {$(names s $senders ', ')}
  Receivers = {$(names r $receivers ', ')}
  Cap = $cap
  M = $m
  Start = $start
  Pushes = $pushes
  Pops = $pops
  Kills = $1
  Number <- $number
  ${2/=/ <- }
SPECIFICATION SpecWithKills
CHECK_DEADLOCK FALSE
END
  case $3 in
    safe) echo INVARIANTS NothingLost OneOwner HandsOff RingIsFifo CountersClose ;;
    live) echo PROPERTY NeverBlocked ;;
    work) echo INVARIANT WorkLeft ;;
  esac
  # Symmetry is unsound for progress, and wrong when two processes differ.
  [ $3 = live ] || [ $number = SharedNumber ] || echo SYMMETRY Interchangeable
}

status=0
tlc() {  # tlc NAME EXPECTED_EXIT_CODES TLC_OPTIONS...; settings on standard input
  local name=$1 expected=$2 work code verdict="NOT AS EXPECTED"
  shift 2
  work=$(mktemp -d)
  cat > $work/case.cfg
  java -XX:+UseParallelGC -Xmx${HEAP:-4g} -cp "$TLA2TOOLS" tlc2.TLC -workers ${WORKERS:-2} \
    -metadir $work/states -noGenerateSpecTE -config $work/case.cfg "$@" MC.tla > $work/out 2>&1
  code=$?
  [[ " $expected " = *" $code "* ]] && verdict=ok || status=1
  echo "$name: $verdict. TLC exit $code, $(grep -o '[0-9,]* distinct states found' $work/out | tail -1), $(grep -o 'Finished in.*' $work/out | sed 's/ at .*//')"
  [ $code = 0 ] || grep -m1 'is violated\|were violated\|Assertion\|^Error:' $work/out | sed 's/^/    /'
  [ -z "${KEEP:-}" ] || cp $work/out "$KEEP/${name// /-}.out"
  rm -rf "$work"
}

# TLC exits with 0 when all is well, 12 for a broken assertion or invariant, 13 for a
# broken property.
for case in "$@"; do
  read -r _ senders receivers cap m start pushes pops kills number check fault < \
    <(grep "^$case " <<<"$CASES") && [ "$fault" ] || { echo "no case $case"; exit 2; }
  settings 0 '' work | tlc "$case finishes" 12 -simulate num=100000
  settings $kills $fault $check | tlc "$case with $fault" "12 13"
  settings $kills '' $check | tlc "$case" 0
done
exit $status
