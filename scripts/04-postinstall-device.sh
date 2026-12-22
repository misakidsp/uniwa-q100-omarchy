#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Post-install setup over SSH on a newly booted UNIWA Q100 x Omarchy:
#   1. Extracts proprietary Wi-Fi/BT/AW88394 firmware DIRECTLY from the device's
#      own stock Android super (vendor_a) and nvdata partitions (zero blobs redistributed).
#   2. Builds & installs modemmanager-q100 (MTK CCCI + PAP/CHAP + IPv4 EIF plugin)
#      natively on Q100 and pins modemmanager/libmm-glib in pacman.conf.
#   3. Optionally configures a NetworkManager LTE APN profile (--apn / --user / --pass).
#
# Usage:
#   ./scripts/04-postinstall-device.sh [options]
# Options:
#   --host USER@IP    SSH target (default: omarchy@10.15.19.82)
#   --key PATH        Optional SSH private key
#   --apn APN         Optional LTE APN to configure (e.g. iijmio.jp)
#   --user USER       Optional APN username (e.g. mio@iij)
#   --pass PASS       Optional APN password (e.g. iij)
#   --con-name NAME   NetworkManager LTE connection name (default: mobile)
set -euo pipefail

REPO="$(cd "$(dirname "$0")/.." && pwd)"
TARGET="${TARGET:-omarchy@10.15.19.82}"
SSH_KEY=""
LTE_APN=""
LTE_USER=""
LTE_PASS=""
CON_NAME="mobile"

while [ $# -gt 0 ]; do
    case "$1" in
        --host)     TARGET="$2"; shift 2 ;;
        --key)      SSH_KEY="$2"; shift 2 ;;
        --apn)      LTE_APN="$2"; shift 2 ;;
        --user)     LTE_USER="$2"; shift 2 ;;
        --pass)     LTE_PASS="$2"; shift 2 ;;
        --con-name) CON_NAME="$2"; shift 2 ;;
        -h|--help)  sed -n '2,22p' "$0"; exit 0 ;;
        *) echo "Unknown option: $1" >&2; exit 1 ;;
    esac
done

SSH_OPTS=(-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null)
[ -n "$SSH_KEY" ] && SSH_OPTS+=(-i "$SSH_KEY")
rsh() { ssh "${SSH_OPTS[@]}" "$TARGET" "$@"; }
log() { printf '\033[1;32m==> %s\033[0m\n' "$*"; }

log "1/3 Extracting Wi-Fi/BT/AW88394 firmware from device's own stock vendor_a & nvdata"
rsh '
set -e
sudo systemctl start q25-android.service
VF=/var/lib/q25/android/vendor/firmware
NV=/var/lib/q25/android/mnt/vendor/nvdata/APCFG/APRDEB
sudo install -d /lib/firmware
for f in WMT_SOC.cfg BT_FW.cfg aw883xx_acf.bin \
         WIFI_RAM_CODE_soc2_2_1d_1.bin WIFI_RAM_CODE_soc2_2_1e_1.bin \
         soc2_2_ram_bt_1d_1_hdr.bin soc2_2_ram_bt_1e_1_hdr.bin \
         soc2_2_ram_mcu_1d_1_hdr.bin soc2_2_ram_mcu_1e_1_hdr.bin \
         soc2_2_ram_wifi_1d_1_hdr.bin soc2_2_ram_wifi_1e_1_hdr.bin; do
    [ -f "$VF/$f" ] && sudo install -m644 "$VF/$f" "/lib/firmware/$f"
done
[ -f /lib/firmware/aw883xx_acf.bin ] && sudo ln -sfn /lib/firmware/aw883xx_acf.bin /lib/firmware/aw88395_acf.bin
for f in WIFI BT_Addr; do
    [ -f "$NV/$f" ] && sudo install -m644 "$NV/$f" "/lib/firmware/$f"
done
sudo systemctl restart q25-connsys.service q25-bt-vhci.service || true
echo "Vendor firmware extracted cleanly from on-device stock partitions."
'

log "2/3 Building & installing modemmanager-q100 natively on Q100 (requires internet)"
tar -C "$REPO/packages" --exclude='*.pkg.tar.*' --exclude='src' --exclude='pkg' --exclude='*.tar.gz' \
    -cf - modemmanager-q100 | rsh 'rm -rf /tmp/modemmanager-q100 && tar -C /tmp -xf -'

rsh '
set -e
sudo pacman -Sy --needed --noconfirm \
    modemmanager meson ninja gcc pkgconf libgudev libmbim libqmi libqrtr-glib patchelf glib2-devel libxslt patch
cd /tmp/modemmanager-q100
makepkg -f --noconfirm
sudo pacman -U --noconfirm modemmanager-q100-*.pkg.tar.*
rm -rf /tmp/modemmanager-q100
if ! grep -q "^IgnorePkg.*modemmanager" /etc/pacman.conf; then
    sudo sed -i "/^#IgnorePkg/a IgnorePkg = modemmanager libmm-glib" /etc/pacman.conf
fi
sudo udevadm control --reload-rules
sudo udevadm trigger --subsystem-match=tty --subsystem-match=net
sudo udevadm settle
sudo systemctl enable --now q25-ccci@ccci_mdinit.service ModemManager.service
'

if [ -n "$LTE_APN" ]; then
    log "3/3 Configuring NetworkManager LTE profile '$CON_NAME' (APN: $LTE_APN)"
    rsh "
set -e
sudo nmcli connection delete '$CON_NAME' 2>/dev/null || true
sudo nmcli connection add type gsm ifname '*' con-name '$CON_NAME' \
    gsm.apn '$LTE_APN' \
    gsm.initial-eps-bearer-configure yes \
    gsm.initial-eps-bearer-apn '$LTE_APN' \
    gsm.home-only yes \
    ipv4.route-metric 700 \
    ipv6.method disabled \
    connection.autoconnect yes
if [ -n '$LTE_USER' ]; then
    sudo nmcli connection modify '$CON_NAME' \
        gsm.username '$LTE_USER' \
        gsm.password '$LTE_PASS' \
        gsm.password-flags 0 \
        gsm.initial-eps-bearer-username '$LTE_USER' \
        gsm.initial-eps-bearer-password '$LTE_PASS' \
        gsm.initial-eps-bearer-password-flags 0 \
        gsm.initial-eps-bearer-noauth no
fi
sudo nmcli connection up '$CON_NAME' || echo 'Profile saved; check mmcli -m any once registered.'
"
else
    log "3/3 Skipping LTE APN profile (re-run with --apn <apn> [--user <u> --pass <p>] when ready)"
fi

log "Post-install complete!"
