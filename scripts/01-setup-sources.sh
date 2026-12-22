#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Fetch upstream Linux 7.3.3 + pinned zinwa-q25-linux, apply MT6789/Q25 patches,
# and wire UNIWA Q100 devicetree & kernel config fragment.
#
# Usage:
#   ./scripts/01-setup-sources.sh
# Environment overrides:
#   WORK_DIR   Workspace for upstream sources/staging (default: <repo>/work)
set -euo pipefail

REPO="$(cd "$(dirname "$0")/.." && pwd)"
WORK_DIR="${WORK_DIR:-$REPO/work}"
Q25_DIR="$WORK_DIR/zinwa-q25-linux"
KSRC="$WORK_DIR/linux-7.3"
Q25_COMMIT="ce9e3a4499b47393da6cb59ee96505d52fe92610"
KVER="7.3.3"

log() { printf '\033[1;32m==> %s\033[0m\n' "$*"; }

mkdir -p "$WORK_DIR"

if [ ! -d "$Q25_DIR/.git" ]; then
    log "Cloning upstream zinwa-q25-linux (pinned to $Q25_COMMIT)"
    git clone https://github.com/wolf109909/zinwa-q25-linux.git "$Q25_DIR"
fi
git -C "$Q25_DIR" fetch --quiet origin || true
git -C "$Q25_DIR" checkout --quiet "$Q25_COMMIT"

log "Fixing hardcoded include paths in zinwa-q25-linux out-of-tree Makefiles"
grep -rl "/home/maxsun/zinwa-q25" "$Q25_DIR/drivers" | while read -r f; do
    sed -i "s|/home/maxsun/zinwa-q25|$Q25_DIR|g" "$f"
done

if [ ! -d "$KSRC" ]; then
    log "Downloading & patching Linux $KVER"
    KSRC="$KSRC" "$Q25_DIR/build/prepare-kernel.sh"
fi

log "Installing UNIWA Q100 devicetree, Makefile entry, and embedded DTB hook"
cp "$REPO/devicetree/mt8781-uniwa-q100.dts" "$KSRC/arch/arm64/boot/dts/mediatek/"
if ! grep -q "mt8781-uniwa-q100.dtb" "$KSRC/arch/arm64/boot/dts/mediatek/Makefile"; then
    echo 'dtb-$(CONFIG_ARCH_MEDIATEK) += mt8781-uniwa-q100.dtb' >> "$KSRC/arch/arm64/boot/dts/mediatek/Makefile"
fi
sed -i 's|mt8781-zinwa-q25\.dtb|mt8781-uniwa-q100.dtb|g' "$KSRC/arch/arm64/kernel/head.S"

log "Applying UNIWA Q100 kernel config fragment"
cp "$Q25_DIR/cachyos/config-mt6789-mainline-7.3.aarch64" "$KSRC/.config"
cat "$REPO/kernel/q100.config" >> "$KSRC/.config"
make -C "$KSRC" ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- olddefconfig

log "Sources ready in $WORK_DIR"
