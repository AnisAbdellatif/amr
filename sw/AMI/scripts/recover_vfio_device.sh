#!/usr/bin/env bash
#
# Copyright (C) 2026 Advanced Micro Devices, Inc. All rights reserved.
# SPDX-License-Identifier: MIT
#
# recover_vfio_device.sh - This script recovers VFIO usability after hot-resets or transient states
set -euo pipefail

# Recover AMI VFIO usability after hot-reset/transient states.
# Rebinds AMI management functions to vfio-pci and verifies AMI readiness.
# Supports one or more devices via repeated -d, or --all to auto-discover every Alveo device.
#
# Usage examples:
#   sudo ./recover_vfio_device.sh --all
#   sudo ./recover_vfio_device.sh -d 0000:e2:00.0
#   sudo ./recover_vfio_device.sh -d 0000:e2:00.0 -d 0000:c1:00.0
#   sudo ./recover_vfio_device.sh -d e2:00.0 -g 76 --skip-verify

DEFAULT_BDF="0000:e2:00.0"
ALVEO_VENDOR="0x10ee"
SYSFS=${SYSFS:-/sys}
DEVFS=${DEVFS:-/dev}
PCI="$SYSFS/bus/pci"
BDFS=()
GROUP=""
ALL=0
FORCE=0
VERIFY=0
OVERVIEW_TIMEOUT_SEC=25
DEBUG_TIMEOUT_SEC=25

usage() {
  cat <<'EOF'
Recover AMI VFIO state by re-binding management functions to vfio-pci.

Options:
  -d, --device <BDF>   PCI BDF (repeatable; accepts e2:00.0 too)
  --all                Recover every Alveo device found on the system
  -g, --group  <N>     IOMMU group number (only valid with a single -d)
  --force              Allow detaching unrelated devices in the group
  --verify             Run ami_tool validation checks after rebind (default: off)
  --overview-timeout N Timeout in seconds for ami_tool overview (default: 25)
  --debug-timeout N    Timeout in seconds for the sensor check (default: 25)
  --skip-verify        Backward-compatible alias (same as default behavior)
  -h, --help           Show this help

If neither -d nor --all is given, defaults to a single device (0000:e2:00.0).
After recovery, clear driver_override (vfio-pci) before manually binding to ami.

Each IOMMU group is recovered on its own: if one fails, its previous drivers are
restored, the others are still recovered and the exit code is 1.
EOF
}

normalize_bdf() {
  local in="$1"
  if [[ "$in" =~ ^[0-9a-fA-F]{4}:[0-9a-fA-F]{2}:[0-9a-fA-F]{2}\.[0-7]$ ]]; then
    printf '%s\n' "${in,,}"
  elif [[ "$in" =~ ^[0-9a-fA-F]{2}:[0-9a-fA-F]{2}\.[0-7]$ ]]; then
    local matches=("$PCI"/devices/????:"${in,,}")
    if [[ ${#matches[@]} -gt 1 ]]; then
      err "Ambiguous BDF $in; specify the PCI domain"
      exit 1
    fi
    printf '0000:%s\n' "${in,,}"
  else
    echo "Invalid BDF format: $in" >&2
    exit 2
  fi
}

log() { echo "[INFO] $*"; }
warn() { echo "[WARN] $*"; }
err() { echo "[ERROR] $*" >&2; }

# Match the AMI PF0 IDs used by the VFIO package rules.
is_ami_pf0() {
  local d="$1"
  [[ "$d" == *.0 && -r "$d/vendor" && -r "$d/device" ]] || return 1
  [[ "$(<"$d/vendor")" == "$ALVEO_VENDOR" ]] || return 1
  case "$(<"$d/device")" in
    0x50b4|0x50f4|0x5710) return 0 ;;
    *) return 1 ;;
  esac
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    -d|--device)
      [[ $# -ge 2 ]] || { err "Missing value for $1"; exit 2; }
      BDFS+=("$(normalize_bdf "$2")")
      shift 2
      ;;
    --all)
      ALL=1
      shift
      ;;
    --force)
      FORCE=1
      shift
      ;;
    -g|--group)
      [[ $# -ge 2 ]] || { err "Missing value for $1"; exit 2; }
      GROUP="$2"
      shift 2
      ;;
    --verify)
      VERIFY=1
      shift
      ;;
    --overview-timeout)
      [[ $# -ge 2 ]] || { err "Missing value for $1"; exit 2; }
      OVERVIEW_TIMEOUT_SEC="$2"
      shift 2
      ;;
    --debug-timeout)
      [[ $# -ge 2 ]] || { err "Missing value for $1"; exit 2; }
      DEBUG_TIMEOUT_SEC="$2"
      shift 2
      ;;
    --skip-verify)
      VERIFY=0
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      err "Unknown argument: $1"
      usage
      exit 2
      ;;
  esac
done

if [[ "$EUID" -ne 0 ]]; then
  err "Run as root (use sudo)."
  exit 1
fi

if ! [[ "$OVERVIEW_TIMEOUT_SEC" =~ ^[0-9]+$ ]] || ! [[ "$DEBUG_TIMEOUT_SEC" =~ ^[0-9]+$ ]]; then
  err "Timeout values must be non-negative integers"
  exit 2
fi

# Build the list of target BDFs.
if [[ $ALL -eq 1 ]]; then
  for dev in "$PCI"/devices/*; do
    is_ami_pf0 "$dev" || continue
    BDFS+=("$(basename "$dev")")
  done
  if [[ ${#BDFS[@]} -eq 0 ]]; then
    log "No Alveo devices found; nothing to recover."
    exit 0
  fi
elif [[ ${#BDFS[@]} -eq 0 ]]; then
  BDFS=("$DEFAULT_BDF")
fi

# -g only makes sense for a single explicit device.
if [[ -n "$GROUP" && ( $ALL -eq 1 || ${#BDFS[@]} -gt 1 ) ]]; then
  warn "-g/--group is ignored when multiple devices or --all are specified"
  GROUP=""
fi

if [[ -n "$GROUP" ]] && ! [[ "$GROUP" =~ ^[0-9]+$ ]]; then
  err "Invalid IOMMU group: $GROUP"
  exit 2
fi

# Refuse wrong devices before changing any bindings.
for bdf in "${BDFS[@]}"; do
  if ! is_ami_pf0 "$PCI/devices/$bdf"; then
    err "Not a supported AMI management function: $bdf"
    exit 1
  fi
done

declare -A TARGET_GROUP GROUP_ARGS
IOMMU_GROUPS=()
FAILED=()
for bdf in "${BDFS[@]}"; do
  dpath="$PCI/devices/$bdf"
  if ! group_path="$(readlink -e "$dpath/iommu_group")" ||
     [[ ! "$group_path/devices/$bdf" -ef "$dpath" ]]; then
    err "Could not detect IOMMU group for $bdf"
    FAILED+=("$bdf")
    continue
  fi
  g="${group_path##*/}"
  if [[ -n "$GROUP" && "$GROUP" != "$g" ]]; then
    err "$bdf belongs to IOMMU group $g, not $GROUP"
    exit 1
  fi
  TARGET_GROUP[$bdf]="$g"
  if [[ -z "${GROUP_ARGS[$g]:-}" ]]; then
    IOMMU_GROUPS+=("$g")
    log "Target ${bdf} -> IOMMU group ${g}"
  fi
  GROUP_ARGS[$g]+=" -d $bdf"
done

# Run one process per group, so that a failing card is rolled back alone and
# does not keep the others from being recovered.
if [[ ${#BDFS[@]} -gt 1 && $(( ${#IOMMU_GROUPS[@]} + ${#FAILED[@]} )) -gt 1 ]]; then
  opts=(--overview-timeout "$OVERVIEW_TIMEOUT_SEC" --debug-timeout "$DEBUG_TIMEOUT_SEC")
  [[ $FORCE -eq 0 ]] || opts+=(--force)
  [[ $VERIFY -eq 0 ]] || opts+=(--verify)
  # The running group cleans up after itself; do not start the next one.
  trap 'exit 1' HUP INT TERM PIPE
  for g in "${IOMMU_GROUPS[@]}"; do
    # shellcheck disable=SC2086 # a list of "-d <BDF>" words
    "$BASH" "$0" "${opts[@]}" ${GROUP_ARGS[$g]} || FAILED+=("group $g")
  done
  if [[ ${#FAILED[@]} -gt 0 ]]; then
    err "Not recovered: $(printf '%s; ' "${FAILED[@]}")see the messages above"
    exit 1
  fi
  exit 0
fi
[[ ${#FAILED[@]} -eq 0 ]] || exit 1

# A card's other functions share its domain, bus and slot.
MEMBERS=()
for g in "${IOMMU_GROUPS[@]}"; do
  group_devs=("$SYSFS/kernel/iommu_groups/$g/devices/"*)
  log "Group $g devices: ${group_devs[*]##*/}"
  for path in "${group_devs[@]}"; do
    dev="${path##*/}"
    if [[ ! "$path" -ef "$PCI/devices/$dev" ]]; then
      err "Invalid PCI device in IOMMU group $g: $dev"
      exit 1
    fi
    pf0="${dev%.*}.0"
    if [[ "${TARGET_GROUP[$pf0]:-}" != "$g" || "$(<"$path/vendor")" != "$ALVEO_VENDOR" ]]; then
      # PCI bridges do not need to be detached for VFIO.
      if [[ "$(<"$path/class")" == 0x0604* ]]; then
        log "Leaving PCI bridge $dev alone"
        continue
      fi
      if [[ $FORCE -ne 1 ]]; then
        err "Unrelated device $dev in IOMMU group $g; use --force to proceed"
        exit 1
      fi
      warn "Detaching unrelated device $dev"
    fi
    MEMBERS+=("$dev")
  done
done

# Ensure VFIO modules are available.
modprobe vfio || true
modprobe vfio-pci || true
modprobe vfio_iommu_type1 || true
if [[ ! -d "$PCI/drivers/vfio-pci" || ! -w "$PCI/drivers_probe" ]]; then
  err "vfio-pci or PCI driver probing unavailable"
  exit 1
fi

declare -A OLD_DRIVER OLD_OVERRIDE
for dev in "${MEMBERS[@]}"; do
  path="$PCI/devices/$dev"
  OLD_OVERRIDE[$dev]="$(<"$path/driver_override")"
  if [[ "${OLD_OVERRIDE[$dev]}" == "(null)" ]]; then
    OLD_OVERRIDE[$dev]=""
  fi
  OLD_DRIVER[$dev]=""
  if [[ -L "$path/driver" ]]; then
    drv="$(readlink -e "$path/driver")"
    OLD_DRIVER[$dev]="${drv##*/}"
  fi
done

CHANGED=()

# Undo all changes, including after a failed probe or verification.
rollback() {
  local i dev path drv
  for ((i=${#CHANGED[@]}-1; i>=0; i--)); do
    dev="${CHANGED[i]}"
    path="$PCI/devices/$dev"
    drv="${OLD_DRIVER[$dev]}"
    log "Restoring $dev to ${drv:-unbound}"
    if [[ -L "$path/driver" && ! "$path/driver" -ef "$PCI/drivers/$drv" ]]; then
      if ! echo "$dev" > "$path/driver/unbind"; then
        err "Failed to unbind $dev during rollback"
      fi
    fi
    if [[ -n "$drv" && ! -L "$path/driver" ]]; then
      # The previous driver may itself require an override (e.g. vfio-pci).
      if ! echo "$drv" > "$path/driver_override" ||
         ! echo "$dev" > "$PCI/drivers/$drv/bind" ||
         [[ ! "$path/driver" -ef "$PCI/drivers/$drv" ]]; then
        err "Failed to restore $dev to $drv"
      fi
    fi
    if ! echo "${OLD_OVERRIDE[$dev]}" > "$path/driver_override"; then
      err "Failed to restore driver_override for $dev"
    fi
  done
}

tmpdir=""
cleanup() {
  local rc=$?
  trap '' HUP INT TERM PIPE
  set +e
  if [[ $rc -ne 0 ]]; then
    rollback
  fi
  if [[ -n "$tmpdir" ]]; then
    rm -rf -- "$tmpdir"
  fi
}

trap cleanup EXIT
trap 'exit 1' HUP INT TERM PIPE

if [[ "$VERIFY" -eq 1 ]]; then
  if ! command -v ami_tool >/dev/null 2>&1; then
    err "ami_tool not found in PATH; cannot verify recovery"
    exit 1
  fi
  tmpdir="$(mktemp -d)"
fi

# Secondary functions stay unbound so the group remains VFIO-viable.
for dev in "${MEMBERS[@]}"; do
  path="$PCI/devices/$dev"
  drv="${OLD_DRIVER[$dev]}"
  CHANGED+=("$dev")
  if [[ -n "$drv" ]]; then
    log "Unbinding $dev from $drv"
    if ! echo "$dev" > "$PCI/drivers/$drv/unbind" || [[ -L "$path/driver" ]]; then
      err "Failed to unbind $dev from $drv"
      exit 1
    fi
  else
    log "$dev already unbound"
  fi
done

for dev in "${!TARGET_GROUP[@]}"; do
  path="$PCI/devices/$dev"
  log "Binding $dev to vfio-pci"
  if ! echo vfio-pci > "$path/driver_override" ||
     ! echo "$dev" > "$PCI/drivers_probe" ||
     [[ ! "$path/driver" -ef "$PCI/drivers/vfio-pci" ]]; then
    err "Failed to bind $dev to vfio-pci"
    exit 1
  fi
done

for dev in "${MEMBERS[@]}"; do
  path="$PCI/devices/$dev"
  if [[ ( -n "${TARGET_GROUP[$dev]:-}" || -L "$path/driver" ) &&
        ! "$path/driver" -ef "$PCI/drivers/vfio-pci" ]]; then
    err "Unexpected driver for $dev; IOMMU group not VFIO-viable"
    exit 1
  fi
done

for g in "${IOMMU_GROUPS[@]}"; do
  if [[ ! -e "$DEVFS/vfio/$g" ]]; then
    err "$DEVFS/vfio/$g missing"
    exit 1
  fi
  log "Group $g is now bound to vfio-pci"
done

log "All targeted IOMMU groups are now bound to vfio-pci"

if [[ "$VERIFY" -ne 1 ]]; then
  log "Recovery rebind completed (verification disabled by default)."
  log "To run checks explicitly, use: --verify"
  exit 0
fi

# Check readiness without changing the firmware debug level.
log "Running: ami_tool overview"
if ! timeout -k 2 "$OVERVIEW_TIMEOUT_SEC" ami_tool overview >"$tmpdir/overview"; then
  err "overview timed out or failed after ${OVERVIEW_TIMEOUT_SEC}s"
  exit 1
fi

for bdf in "${BDFS[@]}"; do
  # The first column may omit the domain, including for nonzero domains.
  short_bdf="${bdf#*:}"
  match="$(awk -v full="$bdf" -v short="$short_bdf" '
    { sub(/\r$/, "") }
    tolower($1) == full { found = full; exit }
    tolower($1) == short { found = short }
    END { print found }
  ' "$tmpdir/overview")"
  if [[ -z "$match" ]]; then
    err "overview did not list $bdf"
    exit 1
  fi
  if [[ "$match" == "$short_bdf" ]]; then
    for other in "$PCI"/devices/????:"$short_bdf"; do
      if [[ "${other##*/}" != "$bdf" && "$other/driver" -ef "$PCI/drivers/vfio-pci" ]]; then
        err "Ambiguous domainless BDF in overview: $short_bdf"
        exit 1
      fi
    done
  fi
  log "overview lists $match"

  log "Running: ami_tool sensors -d $match"
  if ! timeout -k 2 "$DEBUG_TIMEOUT_SEC" ami_tool sensors -d "$match" >/dev/null; then
    err "sensors timed out or failed for $bdf"
    exit 1
  fi
done

log "Recovery script completed"
