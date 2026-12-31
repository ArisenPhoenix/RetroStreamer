#!/bin/bash
# Builds the fixed Bluetooth driver for the running Ubuntu kernel, from that kernel's own source.
# Installs nothing. Needs the kernel's headers, gcc, make, patch and curl.
set -eu
here="$(dirname "$(readlink -f "$0")")"
kernel="$(uname -r)"
case "$kernel" in
    7.0.*) series=resolute ;;
    *) echo "Kernel $kernel is not known here yet: add its Ubuntu series, and check that the fix is still needed."; exit 1 ;;
esac
[ -e "/lib/modules/$kernel/build/Makefile" ] || { echo "Install linux-headers-$kernel first."; exit 1; }
# "Ubuntu 7.0.0-44.44~24.04.1-generic 7.0.14" was built from the tag Ubuntu-7.0.0-44.44.
version="$(cut -d' ' -f2 /proc/version_signature)"
version="${version%%~*}"
tag="Ubuntu-${version%-generic}"
source="https://git.launchpad.net/~ubuntu-kernel/ubuntu/+source/linux/+git/$series/plain/drivers/bluetooth"

work="$here/build"
rm -rf "$work"
mkdir "$work"
echo "Fetching the driver source of $tag"
for file in btusb.c btbcm.h btintel.h btrtl.h btmtk.h; do
    curl -fsS --retry 2 --max-time 60 -o "$work/$file" "$source/$file?h=$tag"
done
patch -s -d "$work" -p3 < "$here/hold-unencrypted-data.patch"
echo 'obj-m := btusb.o' > "$work/Makefile"
make -C "/lib/modules/$kernel/build" M="$work" modules > "$work/build.log" 2>&1 ||
    { tail -20 "$work/build.log"; exit 1; }
echo "Built for $kernel. Next: sudo $here/try.sh, or sudo $here/install.sh to keep it."
