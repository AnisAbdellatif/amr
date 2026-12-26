#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Runs ami_logger.sh on a fake sysfs. Needs no card and no root.
set -eu
cd "$(dirname "$0")"
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
fail() { echo "FAIL: $*" >&2; exit 1; }

dev=$T/sys/0000:41:00.0 h=$T/sys/0000:41:00.0/hwmon/hwmon3
mkdir -p "$h" "$T/log"
echo Alveo > "$h/name"; echo abc123 > "$dev/logic_uuid"
echo "PCB temp" > "$h/temp1_label"; echo 41500 > "$h/temp1_input"
echo Total > "$h/power1_label"; echo 63250000 > "$h/power1_input"
echo 12050 > "$h/in0_input"
run() { env SYS="$T/sys" LOGDIR="$T/log" INTERVAL=0.2 MIN_FREE_MB=0 "$@" timeout 1.5 ./ami_logger.sh || [ $? = 124 ]; }

old=$T/log/0000:41:00.0_2020-01-01.csv
echo old > "$old"; echo mine > "$T/log/results.csv"
run
csv=$(echo "$T"/log/0000:41:00.0_*-??.csv)
[ "$(head -1 "$csv")" = "timestamp,bdf,logic_uuid,PCB_temp_C,Total_W,in0_V" ] || fail "header: $(head -1 "$csv")"
sed -n 2p "$csv" | grep -q ',0000:41:00.0,abc123,41.500,63.250,12.050$' || fail "row: $(sed -n 2p "$csv")"
[ "$(wc -l < "$csv")" -ge 3 ] || fail "less than two samples"
[ -e "$old.gz" ] && [ ! -e "$old" ] || fail "old log not compressed"
grep -q "logger stopped" "$T/log/events.log" || fail "no stop event"

! grep -q "sensor" "$T/log/events.log" || fail "alarm without an alarm file"

# alarm levels: none at the start, warning, then fatal while warning stays, then clear
for k in max lcrit crit; do echo 0 > "$h/temp1_${k}_alarm"; done
( sleep 0.8; echo 1 > "$h/temp1_max_alarm"; sleep 0.8; echo 1 > "$h/temp1_crit_alarm"
  sleep 0.8; echo 0 > "$h/temp1_max_alarm"; echo 0 > "$h/temp1_crit_alarm" ) &
SYS=$T/sys LOGDIR=$T/log INTERVAL=0.2 MIN_FREE_MB=0 timeout 4 ./ami_logger.sh || [ $? = 124 ]
got=$(grep -o "sensor .*" "$T/log/events.log" | grep -v "FATAL), reads\|WARNING (was FATAL)" | head -2)
[ "$got" = "sensor PCB_temp WARNING (was ok), reads 41.5 C
sensor PCB_temp FATAL (was WARNING), reads 41.5 C" ] || fail "alarm events: $got"
grep "sensor " "$T/log/events.log" | tail -1 | grep -q "PCB_temp ok (was" || fail "no event for the end of the alarm"
[ "$(grep -c "sensor " "$T/log/events.log")" -le 4 ] || fail "alarm repeated on every sample"

run MAX_MB=0
[ ! -e "$old.gz" ] || fail "old log not deleted at the size limit"
[ -e "$csv" ] || fail "log of today deleted"
[ "$(cat "$T/log/results.csv")" = mine ] || fail "file of someone else touched"

for bad in INTERVAL=0 INTERVAL=0.0 INTERVAL=abc INTERVAL= INTERVAL=-1 MAX_MB=08 MIN_FREE_MB=1G PRUNE_EVERY=0; do
    rc=0; env SYS="$T/sys" LOGDIR="$T/log" "$bad" timeout 3 ./ami_logger.sh 2>/dev/null || rc=$?
    case $bad in
        INTERVAL=) [ $rc = 124 ] || fail "empty setting is not the default" ;;
        *) [ $rc = 78 ] || fail "$bad: exit $rc, not 78" ;;
    esac
done
echo PASS
