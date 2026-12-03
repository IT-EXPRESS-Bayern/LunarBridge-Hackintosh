#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-only
# After guest-setup.sh and a reboot: GuC bring-up, store probe, own kernel
# on CCS (Python and lbrun) and on RCS; everything lands in one archive.
# Usage: tools/vm/guest-test.sh /path/to/lnl_guc_70.bin
set -u
cd "$(dirname "$0")/../.."
FW=${1:-$HOME/lnl_guc_70.bin}
[ -f "$FW" ] || { echo "GuC-Firmware fehlt: $FW (aus linux-firmware, xe/lnl_guc_70.bin)"; exit 1; }
OUT=lunarbridge-test-$(date +%Y%m%d-%H%M%S)
mkdir -p "$OUT"
{ sw_vers; uname -a; sysctl -n machdep.cpu.brand_string; } > "$OUT/system.txt" 2>&1
kmutil showloaded --bundle-identifier de.nordapps.LunarBridge > "$OUT/kext.txt" 2>&1
ioreg -r -c LunarBridgePCI -l > "$OUT/ioreg-before.txt" 2>&1
if ! grep -q LunarBridgePCI "$OUT/ioreg-before.txt"; then
    echo "LunarBridgePCI läuft nicht; siehe $OUT/kext.txt und den OpenCore-Eintrag"
fi
# One bring-up per boot: the first run uploads the firmware, later runs reuse it.
sudo python3 tools/collect_macos.py --out "$OUT/1-ccs" --guc-firmware "$FW" --compute-test ccs --minutes 5
sudo python3 tools/collect_macos.py --out "$OUT/2-store" --submit-test --minutes 2
sudo python3 tools/collect_macos.py --out "$OUT/3-rcs" --compute-test rcs --minutes 2
LBRUN=build/native/lbrun
if [ -x "$LBRUN" ]; then
    python3 gpu-toolchain/xe2_dispatch.py --image "$OUT/kernel.bin"
    sudo "$LBRUN" "$OUT/kernel.bin" "$OUT/result.bin" > "$OUT/4-lbrun.txt" 2>&1
    python3 gpu-toolchain/xe2_dispatch.py --check "$OUT/result.bin" >> "$OUT/4-lbrun.txt" 2>&1
fi
ioreg -r -c LunarBridgePCI -l > "$OUT/ioreg-after.txt" 2>&1
log show --last 15m --predicate 'sender == "LunarBridge"' > "$OUT/kernel-log.txt" 2>&1
sudo chown -R "$(id -un)" "$OUT"
tar -czf "$OUT.tar.gz" "$OUT"
grep -h '"gpu_kernel_executed"\|"gpu_store_observed"' "$OUT"/*/diagnostics.json 2>/dev/null
cat "$OUT/4-lbrun.txt" 2>/dev/null
echo "Bericht: $PWD/$OUT.tar.gz (zusammen mit serial.log vom Host hochladen)"
