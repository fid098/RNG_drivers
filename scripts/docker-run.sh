#!/bin/bash
# Host-side wrapper: run the whole pipeline in the official lab image.
#   scripts/docker-run.sh [test|bench|all]
# Uses KVM when the host exposes /dev/kvm (Linux, or WSL2 on Windows).
set -euo pipefail
REPO=$(cd "$(dirname "$0")/.." && pwd)
KVM=()
[ -e /dev/kvm ] && KVM=(--device /dev/kvm)
exec docker run --rm -it "${KVM[@]}" -v "$REPO:/repo" \
	olivierpierre/comp26020-lab /repo/scripts/lab-run.sh "${1:-all}"
