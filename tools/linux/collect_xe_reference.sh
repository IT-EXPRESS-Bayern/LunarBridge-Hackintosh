#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Read-only reference capture from the Linux xe driver on the same laptop,
# before the GPU is handed to vfio-pci. Compare with
# tools/compare_xe_reference.py. Usage: sudo collect_xe_reference.sh [OUT_DIR]
set -euo pipefail

GPU=${LB_GPU:-0000:00:02.0}
OUT=${1:-xe-reference-$(date +%Y%m%d-%H%M%S)}
[ "$(id -u)" = 0 ] || { echo "Fehler: braucht root (debugfs)" >&2; exit 1; }
sysfs=/sys/bus/pci/devices/$GPU
[ "$(basename "$(readlink -f "$sysfs/driver" 2>/dev/null)")" = xe ] ||
    { echo "Fehler: $GPU nicht an xe gebunden" >&2; exit 1; }
mountpoint -q /sys/kernel/debug || mount -t debugfs none /sys/kernel/debug

dri=
for d in /sys/kernel/debug/dri/*/; do
    if grep -qs "$GPU" "$d/name" || [ "$(basename "$d")" = "$GPU" ]; then dri=${d%/}; break; fi
done
[ -n "$dri" ] || { echo "Fehler: kein debugfs-Verzeichnis für $GPU" >&2; exit 1; }

mkdir -p "$OUT/debugfs"
# Only plain dumps. Files that take forcewake or change state on open
# (forcewake_all, *_reset, wedged_mode, *_trigger) are never opened.
SAFE='^(info|gtt_mm|name|clients|pat|mocs|topology|steering|hw_engines|workarounds|register-save-restore|tunings|hwconfig|powergate_info|rcs_default_lrc|ccs_default_lrc|bcs_default_lrc|vcs_default_lrc|vecs_default_lrc|guc_info|guc_log_dmesg_level|huc_info|gsc_info|ggtt|sa_info|stats)$'
find "$dri" -maxdepth 4 > "$OUT/debugfs/listing.txt" 2>/dev/null || true
while IFS= read -r f; do
    [ -f "$f" ] || continue
    [[ $(basename "$f") =~ $SAFE ]] || continue
    rel=${f#"$dri"/}
    mkdir -p "$OUT/debugfs/$(dirname "$rel")"
    timeout 10 cat "$f" > "$OUT/debugfs/$rel" 2>"$OUT/debugfs/$rel.err" || true
    [ -s "$OUT/debugfs/$rel.err" ] || rm -f "$OUT/debugfs/$rel.err"
done < "$OUT/debugfs/listing.txt"

{
    uname -a
    modinfo -F version xe 2>/dev/null || true
    modinfo -F filename xe 2>/dev/null || true
    cat /proc/cmdline
} > "$OUT/system.txt"
lspci -vvvnn -s "${GPU#0000:}" > "$OUT/lspci.txt" 2>&1 || true
dmesg | grep -iE ' xe |xe 0000|\[drm\]|guc|huc|gsc' > "$OUT/dmesg-xe.txt" 2>&1 || true
ls -l /lib/firmware/xe /lib/firmware/i915 2>/dev/null | grep -i lnl > "$OUT/firmware.txt" || true

tar -czf "$OUT.tar.gz" "$OUT"
echo "Referenz: $OUT.tar.gz"
echo "Vergleich: python3 tools/compare_xe_reference.py $OUT"
