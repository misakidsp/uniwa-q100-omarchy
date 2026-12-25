#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Reproducibly build UNIWA Q100 x Omarchy:
#   1. Mainline Linux 7.3.3 modules + Q100 & shared MT6789 out-of-tree drivers
#   2. Arch Linux ARM aarch64 + Hyprland/Omarchy rootfs + btrfs sparse userdata chunks
#   3. Ramdisk-less Android boot v4 image (embedded DTB + embedded initramfs.cpio + AVB)
#
# Run as root (required by pacstrap/arch-chroot):
#   sudo ./scripts/02-build-all.sh
#
# Environment overrides:
#   WORK_DIR   Sources/staging directory (default: <repo>/work)
#   OUT_DIR    Build output directory    (default: <repo>/out)
#   Q100_USER  Initial login user        (default: omarchy)
#   Q100_PASS  Initial login password    (required unless SSH_PUBKEY is set)
#   SSH_PUBKEY Path to SSH public key    (recommended; enables key-only SSH)
set -euo pipefail

[ "$(id -u)" = 0 ] || { echo "Run as root: sudo $0" >&2; exit 1; }

REPO="$(cd "$(dirname "$0")/.." && pwd)"
WORK_DIR="${WORK_DIR:-$REPO/work}"
OUT_DIR="${OUT_DIR:-$REPO/out}"
Q25_DIR="$WORK_DIR/zinwa-q25-linux"
KSRC="$WORK_DIR/linux-7.3"
KSTAGE="$WORK_DIR/kstage"
ROOT="$OUT_DIR/rootfs"
Q100_USER="${Q100_USER:-omarchy}"
Q100_PASS="${Q100_PASS:-}"
SSH_PUBKEY="${SSH_PUBKEY:-}"
MK=(make -C "$KSRC" ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- LOCALVERSION= -j"$(nproc)")

if [ -z "$Q100_PASS" ] && { [ -z "$SSH_PUBKEY" ] || [ ! -f "$SSH_PUBKEY" ]; }; then
    echo "ERROR: Set Q100_PASS=<strong-password> and/or SSH_PUBKEY=/path/to/key.pub." >&2
    echo "       Default weak credentials are intentionally disabled for security." >&2
    exit 1
fi

log() { printf '\033[1;32m==> %s\033[0m\n' "$*"; }
in_root() { arch-chroot "$ROOT" "$@"; }

for req in "$Q25_DIR" "$KSRC"; do
    [ -d "$req" ] || { echo "Missing $req — run ./scripts/01-setup-sources.sh first" >&2; exit 1; }
done
for tool in aarch64-linux-gnu-gcc pacstrap arch-chroot mkfs.btrfs btrfs mkbootimg avbtool cpio; do
    command -v "$tool" >/dev/null || { echo "Missing required host tool: $tool" >&2; exit 1; }
done

mkdir -p "$OUT_DIR" "$ROOT"

# ---------------------------------------------------------------------------
# 1. Build kernel modules + Q100 & shared MT6789 out-of-tree drivers
# ---------------------------------------------------------------------------
log "1/5 Compiling Q100 DTB, in-tree modules, and out-of-tree drivers"
cp "$REPO/devicetree/mt8781-uniwa-q100.dts" "$KSRC/arch/arm64/boot/dts/mediatek/"
"${MK[@]}" mediatek/mt8781-uniwa-q100.dtb
"${MK[@]}" modules
KREL="$(cat "$KSRC/include/config/kernel.release")"

rm -rf "$KSTAGE"
mkdir -p "$KSTAGE/boot"
"${MK[@]}" INSTALL_MOD_PATH="$KSTAGE" INSTALL_MOD_STRIP=1 modules_install >/dev/null

DEST="$KSTAGE/lib/modules/$KREL/updates/q100"
mkdir -p "$DEST"

# Q100-specific drivers (BOE NV3051F panel, Hynitron TS+pad, AW88394 audio, SCV89602 charger, sensors, ST21NFC)
"${MK[@]}" M="$REPO/drivers" modules
find "$REPO/drivers" -maxdepth 2 -not -path "$REPO/drivers/camera/*" -name '*.ko' -exec install -m644 {} "$DEST/" \;

# Q100 mainline ISP6s camera drivers (kept out of updates/q100 so early udevd never blocks;
# loaded post-boot by q100-camera-load.service)
"${MK[@]}" M="$REPO/drivers/camera" modules

# Shared MT6789 drivers from zinwa-q25-linux (MT6358 gauge, CONNSYS Wi-Fi/BT, ECCCI/CCMNI LTE modem)
"${MK[@]}" M="$Q25_DIR/drivers/power" modules
"${MK[@]}" M="$Q25_DIR/drivers/mediatek" modules
install -m644 "$Q25_DIR/drivers/power/q25_mt6358_gauge.ko" "$DEST/"
find "$Q25_DIR/drivers/mediatek" -name '*.ko' -exec install -m644 {} "$DEST/" \;

aarch64-linux-gnu-strip --strip-debug "$DEST"/*.ko 2>/dev/null || true
depmod -b "$KSTAGE" "$KREL"

# ---------------------------------------------------------------------------
# 2. Bootstrap Arch Linux ARM + Hyprland/Omarchy rootfs
# ---------------------------------------------------------------------------
log "2/5 Bootstrapping Arch Linux ARM aarch64 rootfs"
mapfile -t PKGS < <(grep -v '^\s*#' "$REPO/build/packages-q100-omarchy.txt" | grep -v '^\s*$')
pacstrap -C "$REPO/build/pacman-q100-build.conf" -c -G -M "$ROOT" "${PKGS[@]}"

log "3/5 Installing Q25/Q100 helpers (compiled from source) and rootfs overlay"
# Compile open-source C helpers from zinwa-q25-linux/src/ (no prebuilt blobs)
install -d "$ROOT/usr/lib/q25"
aarch64-linux-gnu-gcc -O2 -Wall -shared -fPIC -nostdlib -fno-stack-protector \
    "$Q25_DIR/src/libprop_preload.c" -o "$ROOT/usr/lib/q25/libprop_preload.so"
aarch64-linux-gnu-gcc -O2 -Wall "$Q25_DIR/src/q25-wmt-init.c" -o "$ROOT/usr/lib/q25/q25-wmt-init"
aarch64-linux-gnu-gcc -O2 -Wall "$Q25_DIR/src/q25-bt-vhci.c" -o "$ROOT/usr/lib/q25/q25-bt-vhci"

# Compile Q100 camera software ISP library and install native camera app & modules
install -d "$ROOT/usr/local/lib/q100-camera" "$ROOT/usr/local/bin"
find "$REPO/drivers/camera" -maxdepth 1 -name 'q100cam_*.ko' -exec install -m644 {} "$ROOT/usr/local/lib/q100-camera/" \;
aarch64-linux-gnu-strip --strip-debug "$ROOT/usr/local/lib/q100-camera"/*.ko 2>/dev/null || true
aarch64-linux-gnu-gcc -O3 -Wall -Wextra -shared -fPIC \
    "$REPO/apps/q100-camera/libq100isp.c" -o "$ROOT/usr/local/lib/libq100isp.so" -lm
install -m755 "$REPO/apps/q100-camera/q100-camera" "$ROOT/usr/local/bin/q100-camera"

for f in q25-firstboot q25-boot-ok; do
    [ -f "$Q25_DIR/rootfs/usr/lib/q25/$f" ] && install -m755 "$Q25_DIR/rootfs/usr/lib/q25/$f" "$ROOT/usr/lib/q25/$f"
done
for u in q25-usb-gadget.service q25-firstboot.service q25-boot-ok.service; do
    [ -f "$Q25_DIR/rootfs/usr/lib/systemd/system/$u" ] && \
        install -Dm644 "$Q25_DIR/rootfs/usr/lib/systemd/system/$u" "$ROOT/usr/lib/systemd/system/$u"
done
install -Dm644 "$Q25_DIR/rootfs/etc/systemd/zram-generator.conf" "$ROOT/etc/systemd/zram-generator.conf" 2>/dev/null || true
cp -a --no-preserve=ownership "$Q25_DIR/rootfs/etc/snapper" "$ROOT/etc/" 2>/dev/null || true
install -Dm644 /dev/stdin "$ROOT/etc/pacman.d/mirrorlist" <<'EOF'
Server = http://mirror.archlinuxarm.org/$arch/$repo
EOF

# Apply Q100 overlay (excludes any compiled binaries)
rsync -a --no-owner --no-group --exclude='libprop_preload.so' "$REPO/rootfs/" "$ROOT/"
sed -i "s/^user = .*/user = \"$Q100_USER\"/" "$ROOT/etc/greetd/config.toml"
install -Dm644 /dev/stdin "$ROOT/etc/modules-load.d/q100.conf" <<'EOF'
panel-boe-nv3051f-q100
EOF
install -Dm440 /dev/stdin "$ROOT/etc/sudoers.d/10-wheel-nopasswd" <<'EOF'
%wheel ALL=(ALL:ALL) NOPASSWD: ALL
EOF

# Install staged kernel modules
rm -rf "$ROOT/usr/lib/modules"
install -d "$ROOT/usr/lib/modules"
cp -a --no-preserve=ownership "$KSTAGE/lib/modules/." "$ROOT/usr/lib/modules/"
for k in "$ROOT"/usr/lib/modules/*; do
    rm -f "$k/build" "$k/source"
    depmod -b "$ROOT/usr" "$(basename "$k")" 2>/dev/null || depmod -b "$ROOT" "$(basename "$k")"
done

# Configure system identity, user, SSH, and enabled units
echo "q100-omarchy" > "$ROOT/etc/hostname"
cat > "$ROOT/etc/hosts" <<'EOF'
127.0.0.1 localhost
::1       localhost
127.0.1.1 q100-omarchy.localdomain q100-omarchy
EOF
ln -sf /usr/share/zoneinfo/Asia/Tokyo "$ROOT/etc/localtime"
sed -i 's/^#\(en_US.UTF-8 UTF-8\)/\1/; s/^#\(ja_JP.UTF-8 UTF-8\)/\1/' "$ROOT/etc/locale.gen"
echo "LANG=en_US.UTF-8" > "$ROOT/etc/locale.conf"
in_root locale-gen >/dev/null

if ! in_root id "$Q100_USER" >/dev/null 2>&1; then
    in_root useradd -m -u 1000 -G wheel,audio,video,input,seat,network,rfkill,uucp -s /bin/bash "$Q100_USER"
fi
cp -a --no-preserve=ownership "$REPO/rootfs/etc/skel/." "$ROOT/home/$Q100_USER/"
ln -sfn /mnt/sdcard "$ROOT/home/$Q100_USER/SDCard"
in_root chown -R "$Q100_USER:$Q100_USER" "/home/$Q100_USER"
if [ -n "$Q100_PASS" ]; then
    printf '%s:%s\n' "$Q100_USER" "$Q100_PASS" | in_root chpasswd
else
    in_root passwd -l "$Q100_USER" >/dev/null
fi
# Lock root password by default (use sudo from Q100_USER)
in_root passwd -l root >/dev/null

# Secure SSH defaults: never allow root SSH login; require key auth over Wi-Fi/LTE.
# If no SSH_PUBKEY was provided, allow password auth ONLY on the local USB NCM subnet.
if [ -n "$SSH_PUBKEY" ] && [ -f "$SSH_PUBKEY" ]; then
    install -Dm644 /dev/stdin "$ROOT/etc/ssh/sshd_config.d/10-q100.conf" <<'EOF'
PermitRootLogin no
PasswordAuthentication no
KbdInteractiveAuthentication no
PubkeyAuthentication yes
EOF
    install -d -m700 "$ROOT/home/$Q100_USER/.ssh"
    cat "$SSH_PUBKEY" >> "$ROOT/home/$Q100_USER/.ssh/authorized_keys"
    chmod 600 "$ROOT/home/$Q100_USER/.ssh/authorized_keys"
    in_root chown -R "$Q100_USER:$Q100_USER" "/home/$Q100_USER/.ssh"
else
    install -Dm644 /dev/stdin "$ROOT/etc/ssh/sshd_config.d/10-q100.conf" <<'EOF'
PermitRootLogin no
PasswordAuthentication no
KbdInteractiveAuthentication no
PubkeyAuthentication yes

# Local USB NCM gadget link only (10.15.19.0/24) when built without SSH_PUBKEY
Match Address 10.15.19.0/24
    PasswordAuthentication yes
EOF
fi

in_root systemctl enable \
    NetworkManager.service ModemManager.service bluetooth.service sshd.service \
    systemd-timesyncd.service systemd-resolved.service \
    seatd.service greetd.service keyd.service \
    q25-usb-gadget.service q25-firstboot.service q25-boot-ok.service \
    q25-android.service q25-connsys.service q25-bt-vhci.service \
    q100-wlan-quiet.service \
    q100-camera-load.service \
    q25-ccci@ccci_mdinit.service >/dev/null
in_root systemctl set-default graphical.target >/dev/null
in_root systemctl mask systemd-networkd.service systemd-networkd-wait-online.service >/dev/null 2>&1 || true
ln -sf /run/systemd/resolve/stub-resolv.conf "$ROOT/etc/resolv.conf"

in_root pacman-key --init >/dev/null 2>&1 || true
in_root pacman-key --populate archlinuxarm >/dev/null 2>&1 || true
in_root gpgconf --homedir /etc/pacman.d/gnupg --kill gpg-agent 2>/dev/null || true
rm -rf "$ROOT/var/cache/pacman/pkg/"*

# ---------------------------------------------------------------------------
# 3. Build btrfs rootfs + 48 MiB sparse userdata chunks
# ---------------------------------------------------------------------------
log "4/5 Creating btrfs rootfs image and sparse userdata chunks"
used_mb=$(du -sm --apparent-size "$ROOT" | cut -f1)
size_mb=$(( used_mb * 13 / 10 + 512 ))
layout=$(mktemp -d "$OUT_DIR/.btrfs-layout.XXXXXX")
trap 'rm -rf "$layout"' EXIT
cp -a --reflink=auto "$ROOT" "$layout/@"
subvols=(--subvol default:@)
for pair in home:@home root:@root srv:@srv var/cache:@cache var/log:@log var/tmp:@tmp .snapshots:@snapshots; do
    path=${pair%:*}
    name=${pair#*:}
    mkdir -p "$layout/@/$path"
    mv "$layout/@/$path" "$layout/$name"
    mkdir -p "$layout/@/$path"
    chmod --reference="$layout/$name" "$layout/@/$path"
    chown --reference="$layout/$name" "$layout/@/$path"
    subvols+=(--subvol "rw:$name")
done
chmod 750 "$layout/@snapshots" "$layout/@/.snapshots"
mkdir -p "$layout/q25-boot/good"
chmod 700 "$layout/q25-boot"

IMG="$OUT_DIR/q100-omarchy-rootfs.img"
rm -f "$IMG"
truncate -s "${size_mb}M" "$IMG"
mkfs.btrfs -q -f -L q100-root --rootdir "$layout" "${subvols[@]}" --compress zstd:1 "$IMG"
btrfs check --readonly "$IMG"
rm -rf "$OUT_DIR/userdata"
python3 "$Q25_DIR/build/mksparse-chunks.py" "$IMG" "$OUT_DIR/userdata" 48

# ---------------------------------------------------------------------------
# 4. Build initramfs.cpio, embed into Image.gz, pack RAMDISK-LESS boot v4 + AVB
#    (CRITICAL for UNIWA Q100: NEVER put a ramdisk in the boot partition!)
# ---------------------------------------------------------------------------
log "5/5 Embedding initramfs into Image.gz and packing ramdisk-less boot_ramdiskless.img"
LC_ALL=C "$Q25_DIR/build/build-initramfs.sh" "$ROOT" "$OUT_DIR/initramfs.cpio.gz"
gzip -dc "$OUT_DIR/initramfs.cpio.gz" > "$OUT_DIR/initramfs.cpio"

sed -i "s|^CONFIG_INITRAMFS_SOURCE=.*|CONFIG_INITRAMFS_SOURCE=\"$OUT_DIR/initramfs.cpio\"|" "$KSRC/.config"
grep -q "^CONFIG_INITRAMFS_SOURCE=" "$KSRC/.config" || \
    echo "CONFIG_INITRAMFS_SOURCE=\"$OUT_DIR/initramfs.cpio\"" >> "$KSRC/.config"
touch "$KSRC/arch/arm64/kernel/head.S"
"${MK[@]}" Image.gz

BOOT_IMG="$OUT_DIR/boot_ramdiskless.img"
mkbootimg --header_version 4 --os_version 12.0.0 --os_patch_level 2026-01 \
    --kernel "$KSRC/arch/arm64/boot/Image.gz" \
    --cmdline "console=tty0 quiet root=/dev/disk/by-partlabel/userdata rootfstype=btrfs rootflags=subvol=@ rw clk_ignore_unused pd_ignore_unused" \
    -o "$BOOT_IMG"
avbtool add_hash_footer --image "$BOOT_IMG" --partition_name boot --partition_size 67108864

[ -n "${SUDO_USER:-}" ] && chown -R "$SUDO_USER:" "$OUT_DIR" "$KSTAGE"
log "Build complete! Outputs in $OUT_DIR:"
ls -lh "$BOOT_IMG" "$IMG"
echo "  userdata sparse chunks: $(ls "$OUT_DIR"/userdata/userdata_*.simg | wc -l) files"
