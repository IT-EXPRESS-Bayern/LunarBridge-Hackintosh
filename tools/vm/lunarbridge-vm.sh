#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# macOS guest with the Arc 130V passed through by VFIO, for LunarBridge tests.
# Guide: docs/VM_PASSTHROUGH.md. Usage: lunarbridge-vm.sh check|bind|unbind|run
set -euo pipefail

GPU=${LB_GPU:-0000:00:02.0}
GPU_ID=8086:64a0
OSX_KVM=${LB_OSX_KVM:-$HOME/OSX-KVM}
STATE=${LB_STATE:-$HOME/.local/share/lunarbridge-vm}
MEM=${LB_MEM:-8G}
CPU_MODEL=${LB_CPU:-Haswell-noTSX}
VNC=${LB_VNC:-127.0.0.1:1}
SSH_PORT=${LB_SSH_PORT:-2222}

die() { echo "Fehler: $*" >&2; exit 1; }
sysfs=/sys/bus/pci/devices/$GPU

driver() { [ -e "$sysfs/driver" ] && basename "$(readlink -f "$sysfs/driver")" || echo keiner; }

# P cores of a hybrid Intel CPU (perf PMU cpu_core); else all CPUs.
pcores() { cat /sys/devices/cpu_core/cpus 2>/dev/null || echo "0-$(($(nproc) - 1))"; }

count_cpus() {
    local n=0 part
    for part in ${1//,/ }; do
        if [[ $part == *-* ]]; then n=$((n + ${part#*-} - ${part%-*} + 1)); else n=$((n + 1)); fi
    done
    echo "$n"
}

check() {
    local ok=1
    [ -e "$sysfs" ] || die "kein PCI-Gerät $GPU"
    local id; id=$(cat "$sysfs/vendor" "$sysfs/device" | sed 's/0x//' | paste -sd:)
    echo "GPU $GPU: $id, Subsystem $(sed 's/0x//' "$sysfs/subsystem_vendor"):$(sed 's/0x//' "$sysfs/subsystem_device"), Treiber $(driver)"
    [ "$id" = "$GPU_ID" ] || { echo "  erwartet $GPU_ID (Arc 130V)"; ok=0; }
    if [ -e "$sysfs/iommu_group" ]; then
        local group; group=$(basename "$(readlink -f "$sysfs/iommu_group")")
        echo "IOMMU-Gruppe $group:"; ls "/sys/kernel/iommu_groups/$group/devices" | sed 's/^/  /'
        [ "$(ls "/sys/kernel/iommu_groups/$group/devices" | wc -l)" = 1 ] || { echo "  Gruppe enthält weitere Geräte"; ok=0; }
    else
        echo "IOMMU aus: intel_iommu=on fehlt oder VT-d ist im BIOS abgeschaltet"; ok=0
    fi
    [ -c /dev/kvm ] && echo "KVM: verfügbar" || { echo "KVM: /dev/kvm fehlt"; ok=0; }
    command -v qemu-system-x86_64 >/dev/null && qemu-system-x86_64 --version | head -1 || { echo "QEMU fehlt"; ok=0; }
    echo "P-Kerne für die VM: $(pcores)"
    [ -d "$OSX_KVM" ] && echo "OSX-KVM: $OSX_KVM" || { echo "OSX-KVM fehlt unter $OSX_KVM (LB_OSX_KVM)"; ok=0; }
    [ "$(driver)" = vfio-pci ] && echo "GPU ist an vfio-pci gebunden" || echo "GPU noch nicht an vfio-pci: '$0 bind' oder Kernelparameter"
    [ $ok = 1 ] && echo "Voraussetzungen erfüllt" || exit 1
}

bind() {
    [ "$(id -u)" = 0 ] || die "bind braucht root"
    modprobe vfio-pci
    [ "$(driver)" = vfio-pci ] && { echo "schon an vfio-pci"; return; }
    echo vfio-pci > "$sysfs/driver_override"
    [ -e "$sysfs/driver" ] && echo "$GPU" > "$sysfs/driver/unbind"
    echo "$GPU" > /sys/bus/pci/drivers_probe
    echo "Treiber jetzt: $(driver)"
}

unbind() {
    [ "$(id -u)" = 0 ] || die "unbind braucht root"
    echo > "$sysfs/driver_override"
    [ -e "$sysfs/driver" ] && echo "$GPU" > "$sysfs/driver/unbind"
    echo "$GPU" > /sys/bus/pci/drivers_probe
    echo "Treiber jetzt: $(driver)"
}

first() { local f; for f in "$@"; do [ -e "$f" ] && { echo "$f"; return; }; done; return 1; }

run() {
    [ "$(driver)" = vfio-pci ] || die "GPU nicht an vfio-pci gebunden ('$0 bind')"
    local code vars opencore osk
    code=$(first "$OSX_KVM/OVMF_CODE_4M.fd" "$OSX_KVM/OVMF_CODE.fd") || die "OVMF_CODE fehlt in $OSX_KVM"
    vars=$(first "$OSX_KVM/OVMF_VARS-1920x1080.fd" "$OSX_KVM/OVMF_VARS.fd") || die "OVMF_VARS fehlt in $OSX_KVM"
    opencore=$(first "$OSX_KVM/OpenCore/OpenCore.qcow2") || die "OpenCore.qcow2 fehlt in $OSX_KVM"
    # Apple's SMC key as OSX-KVM's boot script passes it; not stored here.
    osk=$(grep -ho 'osk="[^"]*"' "$OSX_KVM/OpenCore-Boot.sh" | head -1 | tr -d '"')
    [ -n "$osk" ] || die "osk nicht in $OSX_KVM/OpenCore-Boot.sh"
    mkdir -p "$STATE"
    [ -e "$STATE/OVMF_VARS.fd" ] || cp "$vars" "$STATE/OVMF_VARS.fd"
    # Own copy of the OpenCore disk: the LunarBridge entry in its EFI persists.
    [ -e "$STATE/OpenCore.qcow2" ] || cp "$opencore" "$STATE/OpenCore.qcow2"
    [ -e "$STATE/macos.qcow2" ] || qemu-img create -f qcow2 "$STATE/macos.qcow2" 128G
    local cores; cores=$(pcores)
    local args=(
        -name lunarbridge-macos -enable-kvm -m "$MEM"
        -cpu "$CPU_MODEL,kvm=on,vendor=GenuineIntel,+invtsc,vmware-cpuid-freq=on,+ssse3,+sse4.2,+popcnt,+avx,+aes,+xsave,+xsaveopt,check"
        -smp "$(count_cpus "$cores")",sockets=1
        -device "isa-applesmc,$osk" -smbios type=2
        -drive "if=pflash,format=raw,readonly=on,file=$code"
        -drive "if=pflash,format=raw,file=$STATE/OVMF_VARS.fd"
        -device qemu-xhci,id=xhci -device usb-kbd,bus=xhci.0 -device usb-tablet,bus=xhci.0
        -device ich9-ahci,id=sata
        -drive "id=OpenCoreBoot,if=none,format=qcow2,file=$STATE/OpenCore.qcow2" -device ide-hd,bus=sata.2,drive=OpenCoreBoot
        -drive "id=MacHDD,if=none,format=qcow2,file=$STATE/macos.qcow2" -device ide-hd,bus=sata.4,drive=MacHDD
        -netdev "user,id=net0,hostfwd=tcp:127.0.0.1:$SSH_PORT-:22" -device vmxnet3,netdev=net0,id=net0
        -device vmware-svga -display none -vnc "$VNC"
        -serial "file:$STATE/serial.log" -monitor "unix:$STATE/monitor.sock,server,nowait"
    )
    if [ -n "${LB_INSTALLER:-}" ]; then
        args+=(-drive "id=InstallMedia,if=none,format=raw,file=$LB_INSTALLER" -device ide-hd,bus=sata.3,drive=InstallMedia)
    fi
    if [ "${LB_VIOMMU:-0}" = 1 ]; then
        # Virtual VT-d for the guest: exercises the device-mapper DMA path.
        args=(-machine q35,accel=kvm,kernel-irqchip=split -device intel-iommu,intremap=on,caching-mode=on "${args[@]}")
    else
        args=(-machine q35,accel=kvm "${args[@]}")
    fi
    # The GPU behind its own root port, not at guest 00:02.0: no IGD legacy
    # mode, no option ROM, no OpRegion. The guest shows the emulated display.
    args+=(-device pcie-root-port,id=rp1,bus=pcie.0,chassis=1,slot=1
           -device "vfio-pci,host=$GPU,bus=rp1,rombar=0,x-igd-opregion=off")
    echo "VNC: $VNC (Port $((5900 + ${VNC##*:}))), SSH in den Gast: Port $SSH_PORT, Log: $STATE/serial.log"
    exec taskset -c "$cores" qemu-system-x86_64 "${args[@]}"
}

case "${1:-}" in
    check) check ;;
    bind) bind ;;
    unbind) unbind ;;
    run) run ;;
    *) echo "Aufruf: $0 check|bind|unbind|run" >&2; exit 2 ;;
esac
