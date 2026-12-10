#!/bin/sh
# Install the edu drivers into a Linux 6.6 source tree (idempotent).
#   usage: scripts/apply-to-tree.sh /path/to/linux-6.6
set -eu

REPO=$(cd "$(dirname "$0")/.." && pwd)
TREE=${1:?usage: $0 /path/to/linux-6.6}
[ -f "$TREE/Makefile" ] && [ -d "$TREE/drivers/misc" ] || {
	echo "$TREE does not look like a kernel tree" >&2; exit 1; }

cp "$REPO"/kernel/drivers/misc/edu-*.c "$TREE/drivers/misc/"
mkdir -p "$TREE/include/uapi/misc"
cp "$REPO"/kernel/include/uapi/misc/edu-*.h "$TREE/include/uapi/misc/"

# Built-in, exactly like the original lab submission
for drv in edu-rng-sync edu-rng-async edu-compressor; do
	grep -q "^obj-y += $drv.o" "$TREE/drivers/misc/Makefile" ||
		sed -i "0,/^obj-/s//obj-y += $drv.o\nobj-/" "$TREE/drivers/misc/Makefile"
done

# Early-boot MMIO smoke test of edu-rng-sync (part of the lab)
if ! grep -q "BEGIN EDU-RNG-SYNC TEST" "$TREE/init/main.c"; then
	(cd "$TREE" && patch -p1 -s < "$REPO/kernel/patches/0001-init-edu-rng-sync-boot-test.patch")
fi
echo "edu drivers installed into $TREE"
