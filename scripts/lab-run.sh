#!/bin/bash
# End-to-end pipeline, run INSIDE the olivierpierre/comp26020-lab container:
#   install drivers -> build kernel -> build tools -> boot VM -> test -> bench
#
#   scripts/lab-run.sh [test|bench|all]      (default: all)
#
# Results land in results/ (TAP + JSON Lines), ready for bench/report.py.
set -euo pipefail

REPO=$(cd "$(dirname "$0")/.." && pwd)
WS=${WS:-/root/workspace}
WHAT=${1:-all}
OUT="$REPO/results"
SSH=(sshpass -p a ssh -o StrictHostKeyChecking=no -o ConnectTimeout=5 -p 1022 root@localhost)

log() { printf '\033[1;34m==>\033[0m %s\n' "$*"; }

log "installing drivers into $WS/linux-6.6"
"$REPO/scripts/apply-to-tree.sh" "$WS/linux-6.6"

log "building kernel"
make -C "$WS/linux-6.6" -j"$(nproc)" -s

log "building user-space tools (static, so they run on the Alpine/musl guest)"
make -C "$REPO/user" -s clean
make -C "$REPO/user" -s LDFLAGS=-static
cp "$REPO"/user/edu-{compress,bench,test} "$WS/shared-folder/"

if ! "${SSH[@]}" true 2>/dev/null; then
	log "booting VM"
	(cd "$WS" && nohup ./launch-vm.sh >/tmp/vm.log 2>&1 </dev/null &)
	for _ in $(seq 1 60); do "${SSH[@]}" true 2>/dev/null && break; sleep 2; done
fi
"${SSH[@]}" true || { echo "VM did not come up, see /tmp/vm.log" >&2; exit 1; }

mkdir -p "$OUT"
"${SSH[@]}" "dmesg | grep -E 'edu_|EDU-RNG'" > "$OUT/dmesg.txt" || true

if [[ $WHAT == test || $WHAT == all ]]; then
	# The course's own test programs ship in the image's shared folder
	rm -rf "$WS/shared-folder/hdr"
	make -C "$WS/linux-6.6" -s headers_install INSTALL_HDR_PATH="$WS/shared-folder/hdr"
	log "running the official lab test suites (regression check)"
	"${SSH[@]}" 'cd shared-folder && set -e
		for t in edu-rng-sync-test-suite edu-rng-async-test-suite; do
			[ -f $t.c ] || continue
			gcc -O2 -Ihdr/include -o /tmp/$t $t.c -lpthread && /tmp/$t
		done
		if [ -f edu-compressor-test.c ]; then
			gcc -O2 -Ihdr/include -o /tmp/ct edu-compressor-test.c -lz
			head -c 300000 /dev/edu_rng_sync | od -An -tx1 > /tmp/in.txt
			/tmp/ct /tmp/in.txt /tmp/in.z /tmp/in.out && /tmp/ct -l 9 /tmp/in.txt /tmp/in9.z /tmp/in9.out
		fi' 2>&1 | tee "$OUT/lab-tests.txt"

	log "running test suite"
	"${SSH[@]}" "cd shared-folder && ./edu-test" | tee "$OUT/test.tap"
fi
if [[ $WHAT == bench || $WHAT == all ]]; then
	log "running benchmarks (takes a while: the emulated compressor is slow)"
	"${SSH[@]}" "cd shared-folder && ./edu-bench all" | tee "$OUT/bench.jsonl"
	for d in edu_compressor/edu-compressor edu_rng_async/edu_rng_async edu_rng_sync/edu_rng_sync; do
		echo "# /sys/class/$d/stats"
		"${SSH[@]}" "cd /sys/class/$d/stats && grep -H . * 2>/dev/null" || true
	done > "$OUT/sysfs.txt"
fi
log "done, results in $OUT"
