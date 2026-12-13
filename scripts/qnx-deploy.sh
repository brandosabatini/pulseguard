#!/bin/sh
# Build for QNX 8.0 and run the full demo on a target over SSH.
#
#   source ~/qnx800/qnxsdp-env.sh
#   ./scripts/qnx-deploy.sh 192.168.122.50            # QEMU (x86_64) target IP
#   ARCH=aarch64le ./scripts/qnx-deploy.sh 10.0.0.42  # Raspberry Pi
#
# Copies binaries + dashboard to /tmp/pulseguard on the target, runs
# qnx/run-on-target.sh there and pulls the logs back into ./qnx-logs/.
set -eu
cd "$(dirname "$0")/.."
TARGET=${1:?usage: $0 <target-ip>}
ARCH=${ARCH:-x86_64}
USER_AT=${QNX_USER:-root}@$TARGET
command -v qcc >/dev/null || { echo "qcc not found: source ~/qnx800/qnxsdp-env.sh first"; exit 1; }
make -C qnx ARCH="$ARCH"
ssh "$USER_AT" "mkdir -p /tmp/pulseguard/web"
scp qnx/build/"$ARCH"/* qnx/run-on-target.sh "$USER_AT":/tmp/pulseguard/
scp web/index.html "$USER_AT":/tmp/pulseguard/web/
ssh -t "$USER_AT" "PERIOD=${PERIOD:-1} DUR=${DUR:-18} sh /tmp/pulseguard/run-on-target.sh" | tee qnx-run-console.txt
mkdir -p qnx-logs
scp -r "$USER_AT":/tmp/pulseguard/pg-run/* qnx-logs/
echo "logs copied to qnx-logs/ ; console in qnx-run-console.txt"
