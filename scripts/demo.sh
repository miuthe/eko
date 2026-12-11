#!/bin/bash
# Interactive demo: build, boot QNX in QEMU, open the ASCII console.
set -euo pipefail

cd "$(dirname "$0")/.."
set +u
# shellcheck disable=SC1091
source "${QNX_SDP:-$HOME/qnx800}/qnxsdp-env.sh" >/dev/null
set -u

make -s
bash scripts/run_qemu.sh start
bash scripts/run_qemu.sh ssh 'slay -f ekod demo-ecu eko-tui eko-worker >/dev/null 2>&1; sleep 1'
bash scripts/run_qemu.sh push build/x86_64/* configs/* scripts/demo_target.sh
bash scripts/run_qemu.sh tty 'sh /tmp/demo_target.sh'
