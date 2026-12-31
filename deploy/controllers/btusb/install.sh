#!/bin/bash
# Keeps the fixed Bluetooth driver after restarts, for the kernel it was built for only.
# Another kernel uses Ubuntu's own driver. "install.sh remove" takes it out again.
set -eu
[ "$(id -u)" = 0 ] || { echo "Run this with sudo."; exit 1; }
module="$(dirname "$(readlink -f "$0")")/build/btusb.ko"
[ -e "$module" ] || { echo "Run build.sh first."; exit 1; }
kernel="$(modinfo -F vermagic "$module" | cut -d' ' -f1)"
target="/lib/modules/$kernel/updates/btusb.ko"
[ -d "/lib/modules/$kernel" ] || { echo "Kernel $kernel is not installed. Nothing was changed."; exit 1; }
if [ "${1:-}" = remove ]; then
    rm -f "$target"; depmod "$kernel"
    echo "Removed. Ubuntu's own driver is back after a restart."
    exit
fi
install -D -m 644 "$module" "$target"
depmod "$kernel"
found="$(modinfo -k "$kernel" -F filename btusb)"
if [ "$found" = "$target" ]; then
    echo "Installed for kernel $kernel. It stays on after restarts."
else
    rm -f "$target"; depmod "$kernel"
    echo "Linux would still pick $found, so nothing was changed."; exit 1
fi
