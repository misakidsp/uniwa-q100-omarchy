#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Safely flash UNIWA Q100 x Omarchy via fastboot.
#   - Pre-validates boot_ramdiskless.img (Android magic, ramdisk_size == 0, <= 64 MiB)
#   - Pre-validates every userdata sparse chunk BEFORE erasing anything
#   - Verifies device product == g2621tmc_v1_ga_ld_q100_t
#   - Separates fresh install (wipes userdata with confirmation) from --boot-only
#   - Keeps stock boot_b, vendor_boot, super, md1img, nvdata, vbmeta untouched
#   - NEVER relocks the bootloader
#
# Usage:
#   ./scripts/03-flash-fastboot.sh --fresh-install [--yes]
#   ./scripts/03-flash-fastboot.sh --boot-only
set -euo pipefail

REPO="$(cd "$(dirname "$0")/.." && pwd)"
OUT_DIR="${OUT_DIR:-$REPO/out}"
BOOT_IMG="${BOOT_IMG:-$OUT_DIR/boot_ramdiskless.img}"
USERDATA_DIR="${USERDATA_DIR:-$OUT_DIR/userdata}"
MODE=""
ASSUME_YES=0

usage() {
    cat <<EOF
Usage:
  $0 --fresh-install [--yes]   Flash boot_a AND wipe/flash userdata (DESTROYS userdata!)
  $0 --boot-only               Flash boot_a ONLY (keeps userdata; ensure matching kernel modules are installed first!)
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --fresh-install) MODE="fresh"; shift ;;
        --boot-only)     MODE="boot"; shift ;;
        --yes)           ASSUME_YES=1; shift ;;
        -h|--help)       usage; exit 0 ;;
        *) echo "Unknown option: $1" >&2; usage >&2; exit 1 ;;
    esac
done

if [ -z "$MODE" ]; then
    echo "ERROR: Explicitly choose --fresh-install (wipes userdata) or --boot-only." >&2
    usage >&2
    exit 1
fi

# 1. Pre-validate boot image BEFORE touching the device
[ -f "$BOOT_IMG" ] || { echo "Missing $BOOT_IMG — run 02-build-all.sh first" >&2; exit 1; }
python3 - "$BOOT_IMG" <<'PYEOF'
import os, struct, sys
path = sys.argv[1]
sz = os.path.getsize(path)
if sz < 4096 or sz > 67108864:
    raise SystemExit(f"ABORT: unexpected boot image size {sz} bytes (must be 4 KiB..64 MiB)")
with open(path, "rb") as f:
    hdr = f.read(64)
magic, ksz, rsz, osver, hdrsz = struct.unpack_from("<8sIIII", hdr, 0)
if magic != b"ANDROID!":
    raise SystemExit(f"ABORT: bad boot magic {magic!r}")
if ksz == 0:
    raise SystemExit("ABORT: kernel size is 0")
if rsz != 0:
    raise SystemExit(f"ABORT: {path} contains an external ramdisk ({rsz} bytes)! UNIWA Q100 requires ramdisk_size == 0.")
print(f"[*] Verified ramdisk-less boot image: {path} (kernel={ksz} bytes, ramdisk=0, total={sz} bytes)")
PYEOF

# 2. Pre-validate ALL userdata sparse chunks BEFORE erasing anything
CHUNKS=()
if [ "$MODE" = "fresh" ]; then
    [ -d "$USERDATA_DIR" ] || { echo "Missing $USERDATA_DIR — run 02-build-all.sh first" >&2; exit 1; }
    shopt -s nullglob
    CHUNKS=("$USERDATA_DIR"/userdata_*.simg)
    shopt -u nullglob
    if [ "${#CHUNKS[@]}" -eq 0 ]; then
        echo "ABORT: No userdata_*.simg sparse chunks found in $USERDATA_DIR" >&2
        exit 1
    fi
    python3 - "${CHUNKS[@]}" <<'PYEOF'
import os, struct, sys
SPARSE_MAGIC = 0xed26ff3a
total = 0
for p in sys.argv[1:]:
    sz = os.path.getsize(p)
    if sz < 28:
        raise SystemExit(f"ABORT: sparse chunk too small: {p} ({sz} bytes)")
    with open(p, "rb") as f:
        magic, = struct.unpack("<I", f.read(4))
    if magic != SPARSE_MAGIC:
        raise SystemExit(f"ABORT: invalid Android sparse header in {p} (0x{magic:08x})")
    total += sz
print(f"[*] Verified {len(sys.argv)-1} userdata sparse chunks ({total // (1024*1024)} MiB total)")
PYEOF
fi

# 3. Verify connected fastboot target
fastboot devices | grep -q fastboot || { echo "No device detected in fastboot mode." >&2; exit 1; }
prod=$(fastboot getvar product 2>&1 | sed -n 's/^product: *//p' | tr -d '\r')
echo "[*] Connected fastboot product: ${prod:-unknown}"
if [ "$prod" != "g2621tmc_v1_ga_ld_q100_t" ]; then
    echo "ABORT: Expected product 'g2621tmc_v1_ga_ld_q100_t', got '${prod:-unknown}'" >&2
    exit 1
fi

if [ "$MODE" = "fresh" ] && [ "$ASSUME_YES" != "1" ]; then
    echo ""
    echo "WARNING: --fresh-install will ERASE the entire 'userdata' partition on this UNIWA Q100!"
    echo "         For updating an existing installation without data loss, do NOT use --fresh-install."
    read -r -p "Type 'ERASE-USERDATA' to proceed: " ans
    if [ "$ans" != "ERASE-USERDATA" ]; then
        echo "Aborted by user."
        exit 1
    fi
fi

echo "[*] Flashing ramdisk-less Linux 7.3.3 boot image to boot_a (boot_b stays stock)"
fastboot flash boot_a "$BOOT_IMG"

if [ "$MODE" = "fresh" ]; then
    echo "[*] Flashing btrfs Omarchy rootfs sparse chunks to userdata"
    fastboot erase userdata
    for chunk in "${CHUNKS[@]}"; do
        echo "    -> $(basename "$chunk")"
        fastboot flash userdata "$chunk"
    done
    echo "[*] Setting active slot A and rebooting"
    fastboot set_active a
    fastboot reboot
    echo "[+] Fresh install complete! Wait ~30s for first boot, then run ./scripts/04-postinstall-device.sh"
else
    echo "[*] Setting active slot A and rebooting (userdata preserved)"
    fastboot set_active a
    fastboot reboot
    echo "[+] Boot image update complete! (Ensure matching /usr/lib/modules and /usr/local/lib/q100-camera are installed.)"
fi
