#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
#
# ami_logger.sh - log the sensors of every card of the AMI driver (hwmon) to CSV.
# Installed as a service by install.sh, configured in /etc/default/ami-logger.
#
# Files in $LOGDIR:
#   <bdf>_<YYYY-MM-DD>.csv[.gz]  one row per sample, one file per card per day;
#                                files from previous days are gzipped
#   events.log[.1]               logger start/stop, card present/gone, image
#                                (logic_uuid) change, sensor alarms, read
#                                errors, deletions
# Storage limits (checked every PRUNE_EVERY samples):
#   - while $LOGDIR is larger than MAX_MB, the oldest data file is deleted
#   - while the filesystem has less than MIN_FREE_MB free, the oldest data file
#     is deleted; if only today's files are left, writing pauses
#   Today's files and files with other names are never deleted.
set -u
SYS=${SYS:-/sys/bus/pci/devices}
LOGDIR=${LOGDIR:-/var/log/v80}
INTERVAL=${INTERVAL:-10}
MAX_MB=${MAX_MB:-1024}
MIN_FREE_MB=${MIN_FREE_MB:-2048}
READ_TIMEOUT=${READ_TIMEOUT:-8}
PRUNE_EVERY=${PRUNE_EVERY:-30}

# A typo must not turn the loop into a busy one. 78 = EX_CONFIG, not restarted.
for v in MAX_MB MIN_FREE_MB READ_TIMEOUT PRUNE_EVERY INTERVAL; do
    case $v in
        INTERVAL)               re='^([1-9][0-9]*(\.[0-9]+)?|0\.[0-9]*[1-9][0-9]*)$' ;;
        READ_TIMEOUT|PRUNE_EVERY) re='^[1-9][0-9]*$' ;;
        *)                      re='^(0|[1-9][0-9]*)$' ;;
    esac
    [[ ${!v} =~ $re ]] || { echo "invalid $v: '${!v}'" >&2; exit 78; }
done

# Names of the data files, so that no other file in $LOGDIR is touched.
DATA='*:??:??.?_[0-9][0-9][0-9][0-9]-[0-9][0-9]-[0-9][0-9]*.csv'

mkdir -p "$LOGDIR" || { echo "cannot create $LOGDIR" >&2; exit 1; }

declare -A uuid_of=() label_of=() read_ok=() alarm_of=()
LEVEL=(ok WARNING CRITICAL FATAL)
paused=0
n=0

event() {
    local f=$LOGDIR/events.log size
    size=$(stat -c %s "$f" 2>/dev/null)
    (( ${size:-0} > 5242880 )) && mv -f "$f" "$f.1"
    echo "$(date -Is) $*" >> "$f"
    logger -t ami_logger -- "$*"
}

# Delete oldest data files until under MAX_MB and above MIN_FREE_MB.
# Returns 1 if the filesystem is still too full (only today's files left).
prune() {
    local today=$1 used free f
    while :; do
        used=$(du -sm "$LOGDIR" 2>/dev/null | cut -f1)
        free=$(df -Pm "$LOGDIR" 2>/dev/null | awk 'NR==2{print $4}')
        (( ${used:-0} > MAX_MB || ${free:-0} < MIN_FREE_MB )) || return 0
        f=$(ls -1tr "$LOGDIR"/$DATA "$LOGDIR"/$DATA.gz 2>/dev/null | grep -v "_${today}" | head -1)
        if [ -z "$f" ]; then
            (( ${free:-0} < MIN_FREE_MB )) && return 1 || return 0
        fi
        rm -f -- "$f"
        event "storage limit: deleted ${f##*/} (dir ${used} MB, fs free ${free} MB)"
    done
}

# Runs in a child with a timeout, so a hung card/driver cannot stall the logger.
# Prints one "<stem>|<label>|<raw>|<alarm>" line per sensor. <alarm> is the index
# in LEVEL of the highest alarm, empty if the sensor has none or it is unreadable.
# The driver uses the hwmon names max, lcrit and crit for the upper warning,
# critical and fatal limit.
READER='
for f in "$1"/temp*_input "$1"/power*_input "$1"/curr*_input "$1"/in*_input; do
    [ -e "$f" ] || continue
    s=${f%_input}; l=; v=
    { read -r l < "${s}_label"; } 2>/dev/null
    { read -r v < "$f"; } 2>/dev/null
    a=; i=0
    for k in max lcrit crit; do
        i=$((i + 1)); x=
        { read -r x < "${s}_${k}_alarm"; } 2>/dev/null
        case $x in 0) a=${a:-0} ;; 1) a=$i ;; esac
    done
    printf "%s|%s|%s|%s\n" "${s##*/}" "${l//|/_}" "$v" "$a"
done'

trap 'event "logger stopped"; exit 0' TERM INT
event "logger started (interval ${INTERVAL}s, max ${MAX_MB} MB, min free ${MIN_FREE_MB} MB)"

while :; do
    ts=$(date -Is); today=${ts%%T*}

    if (( n % PRUNE_EVERY == 0 )); then
        find "$LOGDIR" -maxdepth 1 -name "$DATA" ! -name "*_${today}*" -exec gzip -q -- {} + 2>/dev/null
        if prune "$today"; then
            (( paused )) && event "free space recovered, logging resumed"; paused=0
        else
            (( paused )) || event "filesystem below ${MIN_FREE_MB} MB free, logging PAUSED"; paused=1
        fi
    fi
    n=$((n + 1))

    declare -A seen=()
    for h in "$SYS"/*/hwmon/hwmon*; do
        name=; { read -r name < "$h/name"; } 2>/dev/null
        [ "$name" = Alveo ] || continue
        dev=$(readlink -f "$h/../.."); bdf=${dev##*/}; seen[$bdf]=1
        uuid=; { read -r uuid < "$dev/logic_uuid"; } 2>/dev/null

        if [ "${uuid_of[$bdf]-<none>}" != "$uuid" ]; then
            event "card $bdf present, logic_uuid=${uuid:-unknown}"
            uuid_of[$bdf]=$uuid
        fi

        if ! out=$(timeout -k 2 "$READ_TIMEOUT" bash -c "$READER" _ "$h") || [ -z "$out" ]; then
            [ "${read_ok[$bdf]-1}" = 1 ] && event "card $bdf: sensor read failed or timed out (sample skipped)"
            read_ok[$bdf]=0
            continue
        fi
        [ "${read_ok[$bdf]-1}" = 0 ] && event "card $bdf: sensor reads OK again"
        read_ok[$bdf]=1

        # Stable column names: label as first seen, else the sysfs name.
        hdr="timestamp,bdf,logic_uuid"; vals=""
        while IFS='|' read -r stem lab raw alarm; do
            key=$bdf/$stem
            if [ -n "${label_of[$key]-}" ]; then lab=${label_of[$key]}
            else lab=${lab:-$stem}; lab=${lab//[^A-Za-z0-9_.-]/_}; label_of[$key]=$lab; fi
            case ${stem%%[0-9]*} in
                temp)  hdr+=",${lab}_C"; div=1000 ;;
                power) hdr+=",${lab}_W"; div=1000000 ;;
                curr)  hdr+=",${lab}_A"; div=1000 ;;
                *)     hdr+=",${lab}_V"; div=1000 ;;
            esac
            vals+="${raw:-NA} $div "
            if [ -n "$alarm" ] && [ "$alarm" != "${alarm_of[$key]:-0}" ]; then
                event "card $bdf: sensor $lab ${LEVEL[$alarm]} (was ${LEVEL[${alarm_of[$key]:-0}]}), reads $(awk -v r="${raw:-NA}" -v d="$div" 'BEGIN { print (r == "NA") ? r : r / d }') ${hdr##*_}"
                alarm_of[$key]=$alarm
            fi
        done <<< "$out"
        row="$ts,$bdf,$uuid$(awk '{for (i = 1; i < NF; i += 2) printf ",%s", ($i ~ /^-?[0-9]+$/) ? sprintf("%.3f", $i / $(i + 1)) : ""}' <<< "$vals")"

        (( paused )) && continue
        # newest file of today for this card (a sensor-set change starts a new one)
        csv=$(ls -1t "$LOGDIR/${bdf}_${today}"*.csv 2>/dev/null | head -1)
        csv=${csv:-$LOGDIR/${bdf}_${today}.csv}
        if [ ! -s "$csv" ]; then
            echo "$hdr" > "$csv"
        elif [ "$(head -1 "$csv")" != "$hdr" ]; then
            csv="$LOGDIR/${bdf}_${today}_$(date +%H%M%S).csv"
            echo "$hdr" > "$csv"
            event "card $bdf: sensor set changed, continuing in ${csv##*/}"
        fi
        echo "$row" >> "$csv" || event "write to ${csv##*/} failed"
    done

    for b in "${!uuid_of[@]}"; do
        if [ -z "${seen[$b]-}" ]; then
            event "card $b sensors gone (driver unloaded, NO_AMC or card removed)"
            unset "uuid_of[$b]" "read_ok[$b]"
            for k in "${!alarm_of[@]}"; do [[ $k == "$b"/* ]] && unset "alarm_of[$k]"; done
        fi
    done
    unset seen

    sleep "$INTERVAL" & wait $!
done
