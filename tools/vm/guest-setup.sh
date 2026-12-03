#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-only
# In the macOS guest (or on the Hackintosh): build LunarBridge with the GuC
# bring-up and install it into the OpenCore EFI. Then reboot and run
# guest-test.sh. Usage: tools/vm/guest-setup.sh [--bare-metal] [--efi diskXsY]
set -eu
cd "$(dirname "$0")/../.."
SDK=${LB_SDK:-$HOME/MacKernelSDK}
VMDMA=--vm-dma
EFI_DISK=
while [ $# -gt 0 ]; do
    case "$1" in
        --bare-metal) VMDMA= ;;
        --efi) EFI_DISK=$2; shift ;;
        *) echo "Aufruf: $0 [--bare-metal] [--efi diskXsY]" >&2; exit 2 ;;
    esac
    shift
done

xcode-select -p >/dev/null 2>&1 || { xcode-select --install; echo "Command Line Tools installieren, dann erneut starten"; exit 1; }
[ -d "$SDK/Headers" ] || git clone --depth 1 https://github.com/acidanthera/MacKernelSDK.git "$SDK"
python3 tools/build_native.py --sdk "$SDK" --out build/native --guc-load --debug-log $VMDMA

# The EFI partition that holds OpenCore: the one given, else the first that has EFI/OC/OpenCore.efi.
mount_point() { diskutil info "$1" | sed -n 's/^ *Mount Point: *//p'; }
candidates=$EFI_DISK
[ -n "$candidates" ] || candidates=$(diskutil list | awk '$2 == "EFI" {print $NF}')
EFI_ROOT=
for disk in $candidates; do
    sudo diskutil mount "$disk" >/dev/null 2>&1 || continue
    mp=$(mount_point "$disk")
    if [ -n "$mp" ] && [ -f "$mp/EFI/OC/OpenCore.efi" ]; then EFI_ROOT="$mp/EFI"; break; fi
done
[ -n "$EFI_ROOT" ] || { echo "Keine OpenCore-EFI gefunden; mit --efi diskXsY angeben (diskutil list)"; exit 1; }
echo "OpenCore-EFI: $EFI_ROOT"
python3 installer/install_opencore.py plan --efi-root "$EFI_ROOT" --kext build/native/LunarBridge.kext --enable
sudo python3 installer/install_opencore.py install --efi-root "$EFI_ROOT" --kext build/native/LunarBridge.kext --enable
echo "Installiert. Neu starten, dann: tools/vm/guest-test.sh ~/lnl_guc_70.bin"
