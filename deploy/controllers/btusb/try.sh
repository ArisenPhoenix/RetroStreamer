#!/bin/bash
# Loads the fixed Bluetooth driver until the next restart. Installs nothing.
# "try.sh off" goes back to Ubuntu's own driver at once.
set -u
[ "$(id -u)" = 0 ] || { echo "Run this with sudo."; exit 1; }
module="$(dirname "$(readlink -f "$0")")/build/btusb.ko"
[ -e "$module" ] || { echo "Run build.sh first."; exit 1; }
if [ "${1:-}" != off ] && [ "$(modinfo -F vermagic "$module" | cut -d' ' -f1)" != "$(uname -r)" ]; then
    echo "This driver was built for another kernel. Nothing was changed."; exit 1
fi
modprobe -r btusb || { echo "The Bluetooth driver is busy. Nothing was changed."; exit 1; }
if [ "${1:-}" = off ]; then
    modprobe btusb && echo "Ubuntu's own driver is back."
    exit
fi
modprobe -a btmtk btintel btbcm btrtl bluetooth
if insmod "$module"; then
    echo "The fixed driver is on until the next restart."
else
    modprobe btusb; echo "The fixed driver did not load. Ubuntu's own driver is back."; exit 1
fi
