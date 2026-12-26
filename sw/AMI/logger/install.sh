#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
#
# Install the sensor logger as a service, which stays off until it is enabled.
# Also run by the driver package. Usage: install.sh [--uninstall]
set -e
cd "$(dirname "$0")"

[ "$(id -u)" = 0 ] || { echo "ERROR: run this as root" >&2; exit 1; }
command -v systemctl >/dev/null || { echo "ERROR: the logger needs systemd" >&2; exit 1; }

BIN=/usr/local/sbin/ami-logger
CONF=/etc/default/ami-logger
UNIT=/etc/systemd/system/ami-logger.service

case "${1:-}" in
    --uninstall)
        systemctl disable --now ami-logger.service 2>/dev/null || true
        rm -f "$BIN" "$UNIT"
        systemctl daemon-reload || true
        echo "Logger removed. Kept: $CONF, the logs and the user ami-logger"
        exit 0 ;;
    "") ;;
    *) echo "Usage: $0 [--uninstall]" >&2; exit 1 ;;
esac

id ami-logger >/dev/null 2>&1 ||
    useradd --system --user-group --no-create-home --home-dir /nonexistent \
            --shell "$(command -v nologin || echo /bin/false)" ami-logger

install -D -m 755 ami_logger.sh "$BIN"
install -D -m 644 ami-logger.service "$UNIT"
[ -e "$CONF" ] || install -D -m 644 ami-logger.default "$CONF"
# No systemd is running in a container or chroot.
systemctl daemon-reload || true
systemctl try-restart ami-logger.service || true

if [ -e /etc/systemd/system/v80-logger.service ]; then
    echo "WARNING: the old v80-logger writes to the same files. Before you enable this one:"
    echo "  sudo systemctl disable --now v80-logger"
fi
echo "Logger installed. Settings: $CONF. Turn it on with:"
echo "  sudo systemctl enable --now ami-logger"
