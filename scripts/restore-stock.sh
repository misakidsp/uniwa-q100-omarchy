#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Restore UNIWA Q100 back to stock Android 13 from your own pre-flash backup.
#
# Usage:
#   ./scripts/restore-stock.sh /path/to/your/stock_backup_dir
#
# Expects at minimum boot_a.bin (or boot_a.img) inside the backup directory.
# Optional: vendor_boot_a.bin, dtbo_a.bin, vbmeta_a.bin.
# NEVER relocks the bootloader automatically.
set -euo pipefail

BACKUP_DIR="${1:-}"
[ -d "$BACKUP_DIR" ] || { echo "Usage: $0 /path/to/stock_backup_dir" >&2; exit 1; }

find_part() {
    for ext in bin img; do
        [ -f "$BACKUP_DIR/$1.$ext" ] && { echo "$BACKUP_DIR/$1.$ext"; return 0; }
    done
    return 1
}

BOOT_A="$(find_part boot_a)" || { echo "Missing boot_a.bin or boot_a.img in $BACKUP_DIR" >&2; exit 1; }

fastboot devices | grep -q fastboot || { echo "No device detected in fastboot mode." >&2; exit 1; }
prod=$(fastboot getvar product 2>&1 | sed -n 's/^product: *//p' | tr -d '\r')
[ "$prod" = "g2621tmc_v1_ga_ld_q100_t" ] || { echo "ABORT: Unexpected product '${prod:-unknown}'" >&2; exit 1; }

echo "[*] Restoring stock boot_a: $BOOT_A"
fastboot flash boot_a "$BOOT_A"

for p in vendor_boot_a dtbo_a vbmeta_a; do
    if f="$(find_part "$p")"; then
        echo "[*] Restoring stock $p: $f"
        fastboot flash "$p" "$f"
    fi
done

echo "[*] Formatting userdata for stock Android first boot"
fastboot -w
fastboot set_active a
fastboot reboot
echo "[+] Stock Android restoration complete (bootloader remains unlocked for safety)."
