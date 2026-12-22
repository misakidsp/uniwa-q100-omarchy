#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Safely flash UNIWA Q100 x Omarchy via fastboot.
#   - Verifies device product == g2621tmc_v1_ga_ld_q100_t
#   - Verifies boot_ramdiskless.img has NO external ramdisk (critical on Q100!)
#   - Keeps stock boot_b, vendor_boot, super, md1img, nvdata, vbmeta untouched
#   - NEVER relocks the bootloader
#
# Usage:
#   ./scripts/03-flash-fastboot.sh
set -euo pipefail

REPO="$(cd "$(dirname "$0")/.." && pwd)"
OUT_DIR="${OUT_DIR:-$REPO/out}"
BOOT_IMG="${BOOT_IMG:-$OUT_DIR/boot_ramdiskless.img}"
USERDATA_DIR="${USERDATA_DIR:-$OUT_DIR/userdata}"

[ -f "$BOOT_IMG" ] || { echo "Missing $BOOT_IMG — run 02-build-all.sh first" >&2; exit 1; }
[ -d "$USERDATA_DIR" ] || { echo "Missing $USERDATA_DIR — run 02-build-all.sh first" >&2; exit 1; }

# Guardrail: verify Android boot v4 header has ramdisk_size == 0
ramdisk_sz=$(python3 -c '
import struct, sys
with open(sys.argv[1], "rb") as f:
    hdr = f.read(64)
magic, ksz, rsz, osver, hdrsz = struct.unpack_from("<8sIIII", hdr, 0)
assert magic == b"ANDROID!", f"Bad boot magic: {magic!r}"
print(rsz)
' "$BOOT_IMG")
if [ "$ramdisk_sz" != "0" ]; then
    echo "ABORT: $BOOT_IMG contains an external ramdisk ($ramdisk_sz bytes)!" >&2
    echo "UNIWA Q100 MUST ONLY flash a ramdisk-less boot image to boot_a." >&2
    exit 1
fi

fastboot devices | grep -q fastboot || { echo "No device detected in fastboot mode." >&2; exit 1; }
prod=$(fastboot getvar product 2>&1 | sed -n 's/^product: *//p' | tr -d '\r')
echo "[*] Connected fastboot product: ${prod:-unknown}"
if [ "$prod" != "g2621tmc_v1_ga_ld_q100_t" ]; then
    echo "ABORT: Expected product 'g2621tmc_v1_ga_ld_q100_t', got '${prod:-unknown}'" >&2
    exit 1
fi

echo "[*] 1/3 Flashing ramdisk-less Linux 7.3.3 boot image to boot_a (boot_b stays stock)"
fastboot flash boot_a "$BOOT_IMG"

echo "[*] 2/3 Flashing btrfs Omarchy rootfs sparse chunks to userdata"
fastboot erase userdata || true
for chunk in "$USERDATA_DIR"/userdata_*.simg; do
    echo "    -> $(basename "$chunk")"
    fastboot flash userdata "$chunk"
done

echo "[*] 3/3 Setting active slot A and rebooting"
fastboot set_active a
fastboot reboot
echo "[+] Done! Wait ~30s for first boot, then run ./scripts/04-postinstall-device.sh"
