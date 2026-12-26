#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Runs ami-check and ami-report on a fake sysfs. Needs no card and no root.
set -eu
cd "$(dirname "$0")"
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
fail() { echo "FAIL: $*" >&2; exit 1; }
U=0123456789abcdef0123456789abcdef

n=0
card() {     # a healthy card in a new directory; $1: base, $2: "single" leaves function 1 off the bus
    n=$((n + 1)); export SYS=$T/$n/bus
    port=$T/$n/devices/0000:40:01.1; pf0=$port/0000:41:00.0; pf1=$port/0000:41:00.1; h=$pf0/hwmon/hwmon2
    mkdir -p "$h" "$pf1" "$SYS" "$T/drivers/ami"
    ln -s "$port" "$pf0" "$SYS"
    [ "${2:-}" = single ] || ln -s "$pf1" "$SYS"
    for f in "$pf0" "$pf1"; do
        printf '\xee\x10\xb4\x50\0\0\0\0\0\0\0\0\0\0\x80\0' > "$f/config"
        echo 0x10ee > "$f/vendor"; echo 0x50b4 > "$f/device"
    done
    for f in "$port" "$pf0"; do
        echo "32.0 GT/s PCIe" | tee "$f/max_link_speed" > "$f/current_link_speed"
        echo 8 | tee "$f/max_link_width" > "$f/current_link_width"
    done
    ln -s "$T/drivers/${3:-ami}" "$pf0/driver"
    echo READY > "$pf0/dev_state"; echo "2.3.0 +0 *0" > "$pf0/amc_version"
    echo $U > "$pf0/logic_uuid"; echo "${1:-aved}" > "$pf0/base"
    echo SECRET1 > "$pf0/board_serial"; echo SECRET2 > "$pf0/mac_addr"
    echo PCB > "$h/temp1_label"; echo 40000 > "$h/temp1_input"
    for k in max lcrit crit; do echo 0 > "$h/temp1_${k}_alarm"; done
}
# expect <exit status> <pattern> <ami-check arguments...>
expect() {
    local want=$1 pat=$2 rc=0 out; shift 2
    out=$(./ami-check "$@" 2>&1) || rc=$?
    [ $rc = "$want" ] && grep -q -- "$pat" <<< "$out" || fail "'$pat', exit $want expected, got exit $rc: $out"
}

card;                                             expect 0 '^PASS'
expect 0 'runs the image' --uuid ${U^^} 41:00.1
expect 1 'FAIL  runs the image' --uuid ${U/0/f}
expect 1 'should be 64 GT/s x8' --speed 64
expect 1 'not on the PCI bus' 0000:99:00.0
expect 2 '32 hex digits' --uuid abc
echo "16.0 GT/s PCIe" > "$pf0/current_link_speed"; expect 1 'FAIL  PCIe link 16.0 GT/s x8, should be 32'
echo "16.0 GT/s PCIe" > "$port/max_link_speed";    expect 0 'ok    PCIe link 16.0'
card; echo 4 > "$pf0/current_link_width";         expect 1 'FAIL  PCIe link 32.0 GT/s x4'
card; printf '\xff\xff' > "$pf1/config";          expect 1 'FAIL  function 0000:41:00.1 does not answer'
card aved single;                                 expect 1 'only .0 is on the bus'
card aved both vfio-pci;                          expect 1 'ami is not bound (driver: vfio-pci)'
card; echo NO_AMC > "$pf0/dev_state";             expect 1 'state NO_AMC'
card; echo 1 > "$h/temp1_max_alarm";              expect 0 'WARN  sensor PCB is above its warning'
echo 1 > "$h/temp1_crit_alarm";                   expect 1 'FAIL  sensor PCB is above its fatal'
card; : > "$h/temp1_input";                       expect 1 'no sensor can be read'
card amr;                                         expect 0 'WARN  an AMR card' --uuid $U
mkdir "$T/empty"; SYS=$T/empty;                   expect 2 'no Alveo card'

# ami-report, with an ami_tool which hangs in one command
card; mkdir "$T/bin" "$T/out"
printf '#!/bin/sh\n[ "$1" = sensors ] && exec sleep 60\necho "tool: $*"\n' > "$T/bin/ami_tool"
printf '#!/bin/sh\n[ "$1" = -tv ] || echo "Device Serial Number SECRET3"; echo "LnkSta: fine"\n' > "$T/bin/lspci"
chmod +x "$T"/bin/*
PATH=$T/bin:$PATH STEP_TIMEOUT=2 ./ami-report "$T/out" > "$T/stdout" 2>&1 || fail "ami-report: $(cat "$T/stdout")"
tar -C "$T/out" -xzf "$T"/out/*.tar.gz; r=$(echo "$T"/out/*/)
grep -q '^PASS' "$r/check.txt" || fail "no check in the report"
grep -q 'LnkSta: fine' "$r/card-0000-41-00.0.txt" || fail "no lspci in the report"
grep -q 'temp1_input: 40000' "$r/card-0000-41-00.0.txt" || fail "no sensors in the report"
grep -q 'cfgmem_info -d 41:00.0 -t primary' "$r/ami_tool.txt" || fail "no partition table in the report"
grep -q 'given up' "$r/ami_tool.txt" || fail "hanging command not given up"
! grep -r SECRET "$r" || fail "serial number or MAC address in the report"
echo PASS
