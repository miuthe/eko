#!/bin/bash
# Prepare Ubuntu (WSL2) for QNX development: compiler, QEMU/KVM, VM network.
set -euo pipefail

if [ "$(id -u)" -eq 0 ]; then
    echo "Run this without sudo; it asks for your password when needed."
    exit 1
fi

sudo apt-get update
sudo apt-get install -y build-essential git file python3 openssh-client \
    qemu-system-x86 qemu-utils bridge-utils net-tools \
    libvirt-clients libvirt-daemon-system default-jre libswt-gtk-4-java

# Allow this user to run hardware-accelerated virtual machines.
sudo usermod -aG kvm,libvirt "$USER"

echo
echo "=== CHECK ==="
qemu-system-x86_64 --version | head -1
if [ -e /dev/kvm ]; then echo "KVM: OK"; else echo "KVM: MISSING"; fi
if ip link show virbr0 >/dev/null 2>&1; then echo "virbr0: OK"; else echo "virbr0: MISSING"; fi
echo "STEP 1 DONE"
