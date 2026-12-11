#!/bin/bash
# Build and control a QNX 8.0 x86_64 VM in QEMU.
#
#   scripts/run_qemu.sh start        build the image if needed, boot, wait for SSH
#   scripts/run_qemu.sh push FILE... copy files to /tmp on the target
#   scripts/run_qemu.sh ssh [CMD]    run CMD on the target, or open a shell
#   scripts/run_qemu.sh tty CMD      run a full-screen CMD on the target
#   scripts/run_qemu.sh stop         power the VM off
#
# QEMU user-mode networking is used, so no root access or bridge is needed:
# the target's SSH port is reachable only from this host, on 127.0.0.1:2222.
set -euo pipefail

SDP=${QNX_SDP:-$HOME/qnx800}
VM=${QNX_VM:-$HOME/qnx-vm}
PORT=${QNX_SSH_PORT:-2222}
KEY=$VM/id_ed25519
PID=$VM/vm.pid
CONSOLE=$VM/console.log

# The VM generates its own host key and listens on loopback only.
SSH_OPTS=(-i "$KEY" -o IdentitiesOnly=yes -o StrictHostKeyChecking=no
          -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -o ConnectTimeout=5)

target() { ssh "${SSH_OPTS[@]}" -p "$PORT" root@127.0.0.1 "$@"; }

running() { [ -f "$PID" ] && kill -0 "$(cat "$PID")" 2>/dev/null; }

build_image() {
    set +u
    # shellcheck disable=SC1091
    source "$SDP/qnxsdp-env.sh" >/dev/null
    set -u
    mkdir -p "$VM"
    [ -f "$KEY" ] || ssh-keygen -q -t ed25519 -N '' -f "$KEY"
    # --force: the directory already holds our SSH key.
    (cd "$VM" && mkqnximage --force --type=qemu --arch=x86_64 --hostname=ekovm \
        --ssh-ident="$KEY.pub" --build </dev/null)
    touch "$VM/.built"
}

start() {
    if running; then
        echo "VM already running"
        return
    fi
    [ -f "$VM/.built" ] || build_image

    # QNX does not finish booting under pure emulation, so fail early and clearly.
    if [ ! -w /dev/kvm ]; then
        echo "KVM is not available to $USER. Run setup/1-ubuntu.sh, then restart Ubuntu."
        echo "On a virtual machine, also enable nested virtualization."
        return 1
    fi

    cd "$VM"
    qemu-system-x86_64 -enable-kvm -cpu host -smp 2 -m 1G \
        -drive file=output/disk-qemu.vmdk,if=ide,id=drv0 \
        -netdev "user,id=net0,hostfwd=tcp:127.0.0.1:$PORT-:22" \
        -device virtio-net-pci,netdev=net0 \
        -object rng-random,filename=/dev/urandom,id=rng0 \
        -device virtio-rng-pci,rng=rng0 \
        -kernel output/ifs.bin -display none -serial "file:$CONSOLE" \
        -pidfile "$PID" -daemonize

    for _ in $(seq 60); do
        if target true 2>/dev/null; then
            echo "VM ready: $(target uname -a)"
            return
        fi
        sleep 1
    done
    echo "VM did not answer on SSH; last console lines:"
    tail -20 "$CONSOLE"
    return 1
}

push() {
    local f
    for f in "$@"; do
        target "cat > /tmp/${f##*/} && chmod +x /tmp/${f##*/}" <"$f"
    done
}

stop() {
    if running; then
        kill "$(cat "$PID")"
    fi
    rm -f "$PID"
}

case "${1:-}" in
    start) start ;;
    stop)  stop ;;
    push)  shift; push "$@" ;;
    ssh)   shift; target "$@" ;;
    tty)   shift; ssh -t "${SSH_OPTS[@]}" -p "$PORT" root@127.0.0.1 "$@" ;;
    *)     sed -n '2,10s/^# \{0,1\}//p' "$0"; exit 2 ;;
esac
