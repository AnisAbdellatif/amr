#!/bin/bash
set -e

# SPDX-License-Identifier: GPL-2.0-only
# Copyright (c) 2023-2026 Advanced Micro Devices, Inc. All rights reserved.

MOD_NAME="$1"
MOD_VER_STR="$2"

# The generators embed the name and version, leaving $1 for dpkg or RPM.
# On RPM upgrades the old preun can run after the new post.
case "$1" in
    remove|0) ;;
    *) exit 0 ;;
esac

echo "Removing ${MOD_NAME} ${MOD_VER_STR}"

# Leave packaged sources and headers to the package manager.
src="/usr/src/${MOD_NAME}-${MOD_VER_STR}"
if [ "${MOD_NAME}" = "ami" ]; then
    rm -f /usr/local/bin/ami-check /usr/local/bin/ami-report
    # Before rmmod, as it may have a sensor file of the module open
    bash "$src/logger/install.sh" --uninstall || echo "WARNING: could not remove the sensor logger" >&2
    if lsmod | grep -qE '^ami[[:space:]]+[0-9]+[[:space:]]+0([[:space:]]|$)'; then
        rmmod ami || echo "WARNING: could not unload ami" >&2
    fi
    if command -v dkms >/dev/null 2>&1; then
        dkms remove -m ami -v "${MOD_VER_STR}" --all || echo "WARNING: could not remove ami/${MOD_VER_STR}" >&2
    fi
elif [ "${MOD_NAME}" = "libami" ]; then
    rm -rf "$src/api/build"
    library="/usr/local/lib/libami.so.$(echo "${MOD_VER_STR}" | cut -d. -f1,2).0"
    if [ "$(readlink /usr/local/lib/libami.so)" = "$library" ]; then
        rm -f /usr/local/lib/libami.so
    fi
    rm -f "$library"
    if command -v ldconfig >/dev/null 2>&1; then
        ldconfig
    fi
elif [ "${MOD_NAME}" = "amitool" ]; then
    rm -rf "$src/api/build" "$src/app/build"
    rm -f /usr/local/bin/ami_tool

    if [ -f /etc/systemd/system/ami-vfio-recover.service ] && command -v systemctl >/dev/null 2>&1; then
        systemctl disable --now ami-vfio-recover.service 2>/dev/null || true
    fi
    wants=/etc/systemd/system/multi-user.target.wants/ami-vfio-recover.service
    if [ -L "$wants" ]; then
        rm -f "$wants"
    fi
    rm -f /etc/udev/rules.d/90-ami-vfio.rules
    rm -f /usr/local/sbin/ami-vfio-group
    rm -f /etc/systemd/system/ami-vfio-recover.service
    rm -f /usr/local/sbin/ami-recover-vfio
    if command -v systemctl >/dev/null 2>&1; then
        systemctl daemon-reload 2>/dev/null || true
    fi
    if command -v udevadm >/dev/null 2>&1; then
        udevadm control --reload-rules 2>/dev/null || true
    fi
    for link in /dev/ami-bdf-*; do
        [ -L "$link" ] || continue
        case "$(readlink "$link")" in
            /dev/vfio/[0-9]*|vfio/[0-9]*) rm -f "$link" ;;
        esac
    done
fi

echo "Pre-removal complete"
