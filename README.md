# UNIWA Q100 × Omarchy (Mainline Linux 7.3.3 + Arch Linux ARM + Hyprland)

> **Language:** **English** | [日本語 (Japanese)](README.ja.md)

Open-source mainline Linux bring-up and reproducible build scripts for running **Mainline Linux 7.3.3 + Arch Linux ARM + Hyprland (Omarchy-inspired setup)** natively on the **UNIWA Q100** (MediaTek MT6789 / Helio G99, 8 GB RAM / 128 GB UFS, 4.2" 720×672 square IPS display, 35-key physical QWERTY keyboard + capacitive touchpad).

> [!IMPORTANT]
> **No Redistribution of Images or Proprietary Blobs**
> This repository contains **zero OS images, zero stock ROM dumps, and zero proprietary firmware/vendor binaries**.
> Upstream sources (Linux 7.3.3, `zinwa-q25-linux`, Arch Linux ARM packages) are fetched from official repositories, and proprietary Wi-Fi/Bluetooth/speaker/LTE firmware is **extracted or mounted directly from your own UNIWA Q100's stock `super` (`vendor_a`) / `nvdata` / `md1img` partitions**.

---

## 1. Critical Safety Warnings (Read First)

1. **Back up all stock partitions first** using `mtkclient` before modifying anything (`boot_a/b`, `vendor_boot_a/b`, `dtbo_a/b`, `vbmeta*`, `lk`, `nvdata`, `nvcfg`, `protect1/2`, `persist`, `md1img_a/b`).
2. **NEVER flash a `boot.img` containing an external ramdisk to the `boot` partition** on UNIWA Q100. Stock LK fails to boot with an external boot ramdisk. Always use the **ramdisk-less `boot_ramdiskless.img`** produced by these scripts (both DTB and `initramfs.cpio` are embedded inside `Image.gz`). `03-flash-fastboot.sh` automatically checks and aborts if an external ramdisk is present.
3. **NEVER relock the bootloader** with custom partitions flashed, and **do not modify `vbmeta`** (e.g., no `--flags 1`). Only `boot_a` and `userdata` are flashed; `boot_b`, `vendor_boot`, `super`, `md1img`, `nvdata`, and `vbmeta` remain stock.

### Operational Notes (Reboot, `s2idle` & Recovery)

- **Prefer `poweroff` followed by power-on (cold boot) after extended `s2idle` uptime**: On MT6789, a normal warm `reboot` (via PSCI `SYSTEM_RESET`) can skip full cold DRAM re-initialization. After long uptime with many `s2idle` cycles, a warm reboot can occasionally trigger transient memory/read bitflips on the next boot (e.g., kernel Oops in `apply_relocate_add` while loading `wlan_drv_gen4m_6789` causing `q25-connsys.service` to time out, Btrfs `csum failed` / `zstd decompression failed` errors, and `greetd` / `NetworkManager` `SIGSEGV` crashes that leave the screen on `tty0`).
- **Recovery if this occurs**: The underlying files on UFS are not damaged; **hold the Power button to force a PMIC cold reset** to recover cleanly. Afterwards, you can verify filesystem integrity with `sudo btrfs scrub start -B /`.
- **UFS PM stability**: `rootfs/etc/udev/rules.d/65-q100-ufs-stability.rules` sets `rpm_lvl=0`, `spm_lvl=0`, and `power/control=on` on `11270000.ufs` to keep the UFS host/link `ACTIVE` and avoid unnecessary `HIBERN8` / `mphy` power-down / `vreg LPM` transitions during `s2idle` (where `ufsphy` is disabled in DT).

---

## 2. Hardware Support Status

| Subsystem | Hardware / Driver | Status | Notes |
| :--- | :--- | :---: | :--- |
| **Display** | BOE `NV3051F` 720×672 DSI (`panel-boe-nv3051f-q100`) | Working | Full 60 Hz DSI + backlight control |
| **GPU** | Mali-G57 MC2 (`panfrost` + Mesa) | Working | Hardware-accelerated Wayland / Hyprland |
| **Physical QWERTY** | `AW9523B` 35-key matrix (`matrix-keypad` + `keyd`) | Working | Printed Alt legends, `Sym+HJKL` arrows, keyboard backlight |
| **Front Home Button** | AW9523B Row 0 / Col 3 (`keyd` tap/hold) | Working | Tap: cycle workspaces 1–5; Hold (≥350 ms): jump to workspace 1 |
| **Capacitive Touchpad** | Hynitron `CST5336` (`q100_hynitron_ts`) | Working | Disable-while-typing (DWT) via libinput quirk + `Super + D` manual toggle |
| **Touchscreen** | Hynitron `CST3530` (`q100_hynitron_ts`) | Working | Multi-touch capacitive screen |
| **Wi-Fi / Bluetooth** | MT6789 CONNSYS (`wlan_drv_gen4m_6789`, `q25-bt-vhci`) | Working | Uses firmware extracted from device's own `vendor_a` / `nvdata` |
| **4G LTE Mobile Data** | MT6789 MD1 (`ECCCI`/`ccmni` + `modemmanager-q100`) | Working | Standard `nmcli`/`mmcli`; supports PAP/CHAP auth & IPv4-only `+EIF` (verified on IIJmio / NTT DOCOMO) |
| **Speakers / Mic** | Dual `AW88394` + MT6358 AMIC (`q100_afe_audio`) | Working | PipeWire stereo playback + built-in mic capture (no 3.5 mm jack on Q100) |
| **Battery / Charger** | MT6358 Gauge + `SCV89602D` (`q100_scv89602_charger`) | Working | Battery level, current, and charging status |
| **USB-C PD / Gadget** | `SC2150` (`tcpci` Sink/Device) + USB NCM | Working | PD 3.0 role reporting + USB Ethernet SSH (`10.15.19.82`) |
| **microSD Slot** | `11240000.mmc` (`GPIO 7 ACTIVE_HIGH`) | Working | UHS-I SDR104; auto-mounts at `/mnt/sdcard` (`~/SDCard`) with `nofail` |
| **NFC** | `ST21NFC` (`i2c3 @ 0x08`, MT6366 `XO_NFC` enabled) | Working | `/dev/st21nfc` NCI `CORE_RESET_NTF` verified |
| **Sensors (IIO)** | `QMI8658C` (SPI2 6-axis IMU), `MMC5603` (Mag), `STK6A7x` (ALS/PS) | Working | Combined `q100_sensors` IIO module |
| **Torch LED / Vibrator** | `SGM3140` (`GPIO 157`) / `mt6366_vibr_reg` | Working | `Super + G` torch toggle; `q100-hwctl buzz [ms]` haptics |
| **Cameras (Rear & Front)** | Rear Sony `IMX298` (`2328×1748` 4.1MP + `DW9714/CN3927` VCM AF) & Front `GC08A8` (`3264×2448` 8.0MP) (`SENINF` + `CAMSV2` + `libq100isp`) | Working | 100% Mainline ISP-bypass raw capture (`V4L2_PIX_FMT_MTISP_SRGGB10` `'MBRA'`, zero proprietary ISP blobs); native `q100-camera` (`Super + Shift + C`) with live viewfinder, true full-res bilinear JPEG stills, fast zero-lag 10-bit RAW tap-to-focus CDAF, manual focus, AE/AWB, torch & STREAMOFF gallery |
| **Fingerprint** | FocalTech TEE | Unsupported | TrustZone-only sensor |
| **Deep Sleep (`s2idle`)** | Linux `freeze` (`mtk-pmic-keys` wake) | Working | Short-press Power enters kernel `s2idle` (auto-rebinds USB NCM, toggles Wi-Fi PS & BTIF, bounded backoff with automatic standby fallback; verified compatible with camera drivers); `q100-hwctl standby-toggle` for screen-off standby |
| **VoLTE / IMS** | MT6789 IMS voice | Unsupported | Data (4G LTE) works via `ModemManager` |

---

## 3. Repository Layout

```text
.
├── devicetree/mt8781-uniwa-q100.dts      # UNIWA Q100 mainline Device Tree
├── kernel/q100.config                    # Minimal Linux 7.3.3 Kconfig delta over zinwa-q25-linux
├── drivers/                              # UNIWA Q100 GPL-2.0 out-of-tree kernel drivers
│   ├── display/panel-boe-nv3051f-q100.c  # BOE NV3051F 720x672 DSI panel
│   ├── touchscreen/q100_hynitron_ts.c    # CST3530 touchscreen + CST5336 keypad touchpad
│   ├── audio/                            # MT6789 AFE + Dual AW88394 speakers & AMIC
│   ├── power/q100_scv89602_charger.c     # SCV89602D charger
│   ├── sensors/q100_sensors.c            # MMC5603 + STK6A7x + QMI8658C (IIO)
│   ├── nfc/st21nfc.c                     # ST21NFC with MT6366 XO_NFC clock enable + retry
│   └── camera/                           # MT6789 ISP6s SENINF + CAMSV2 + WL28661D + IMX298/VCM + GC08A8
├── apps/q100-camera/                     # Fast C software ISP (libq100isp.c) + PyQt6 camera app (q100-camera)
├── tests/                                # Host-runnable ASan/UBSan C & Python camera regression tests
├── packages/modemmanager-q100/           # ModemManager 1.24.2 mtk-ccci plugin (PAP/CHAP + IPv4 EIF)
├── rootfs/                               # Arch Linux ARM / Hyprland / keyd / systemd config overlay
├── build/                                # Package list & pacman build config
└── scripts/                              # Reproducible build, flash, post-install, and recovery scripts
    ├── 01-setup-sources.sh               # Fetch Linux 7.3.3 & pinned zinwa-q25-linux + apply patches
    ├── 02-build-all.sh                   # Build kernel, drivers, rootfs, sparse userdata & ramdisk-less boot.img
    ├── 03-flash-fastboot.sh              # Safe fastboot flasher (product & ramdisk-less checks)
    ├── 04-postinstall-device.sh          # On-device vendor FW extraction + modemmanager-q100 build + APN setup
    └── restore-stock.sh                  # Restore stock Android 13 from your own backup
```

---

## 4. Reproducible Build & Installation (Linux Host)

### Host Prerequisites (Arch Linux)
```bash
sudo pacman -S --needed base-devel git curl python rsync cpio btrfs-progs \
  arch-install-scripts qemu-user-static qemu-user-static-binfmt \
  aarch64-linux-gnu-gcc android-tools mkbootimg avbtool
```

### Step 1: Clone & Fetch Upstream Sources
```bash
git clone https://github.com/misakidsp/uniwa-q100-omarchy.git
cd uniwa-q100-omarchy
./scripts/01-setup-sources.sh
```
This downloads `linux-7.3.3.tar.xz` from `cdn.kernel.org`, checks out the verified `zinwa-q25-linux` commit, applies the MT6789/BORE patches, and wires in `mt8781-uniwa-q100.dts` and `kernel/q100.config`.

### Step 2: Build Kernel, Drivers, Rootfs & Ramdisk-less Boot Image
`Q100_PASS` and/or `SSH_PUBKEY` must be specified explicitly (weak default credentials and root SSH login are disabled; over Wi-Fi/LTE only SSH key authentication is allowed):
```bash
sudo Q100_USER=youruser Q100_PASS=your_strong_pass SSH_PUBKEY=~/.ssh/id_ed25519.pub \
  ./scripts/02-build-all.sh
```
Outputs in `out/`:
- `out/boot_ramdiskless.img` — Android boot v4 image with 0-byte external ramdisk, embedded DTB + `initramfs.cpio`, and AVB hash footer
- `out/userdata/userdata_*.simg` — 48 MiB sparse btrfs rootfs chunks

### Step 3: Flash via Fastboot (Fresh Install vs Boot-Only Update)
Boot your unlocked UNIWA Q100 into fastboot mode (make sure you have a full stock backup first):
```bash
# Fresh installation (pre-validates boot + all sparse chunks, asks confirmation before erasing userdata):
./scripts/03-flash-fastboot.sh --fresh-install

# Existing installation kernel/DTB update ONLY (preserves userdata; sync matching modules to Q100 first!):
./scripts/03-flash-fastboot.sh --boot-only
```

### Step 4: Post-Install Over SSH (Firmware Extraction + LTE Setup)
After first boot, connect over USB NCM (`10.15.19.82`), connect Q100 to Wi-Fi, and run:
```bash
# Example with PAP/CHAP APN (e.g. IIJmio on NTT DOCOMO):
./scripts/04-postinstall-device.sh \
  --host youruser@10.15.19.82 \
  --apn iijmio.jp --user mio@iij --pass iij --con-name iijmio

# Or without APN authentication:
./scripts/04-postinstall-device.sh \
  --host youruser@10.15.19.82 \
  --apn your.carrier.apn
```
This copies Wi-Fi/BT/speaker firmware directly from the device's own stock `vendor_a` and `nvdata` partitions into `/lib/firmware`, builds and installs `modemmanager-q100` natively on Q100, pins `modemmanager` / `libmm-glib` in `/etc/pacman.conf`, and optionally configures the LTE NetworkManager connection (with route metric `700` so Wi-Fi stays primary and LTE seamlessly takes over when Wi-Fi disconnects).

> **Japanese IME (Optional):** Fcitx5 configs (`Sym + Space` toggle) are included in `rootfs/`. To use Meltype, build its `fcitx5` module against Arch Linux ARM's Fcitx5 and install alongside the official `aarch64` Meltype release.

---

## 5. Keybindings (Hyprland + keyd)

The **Side Custom Button (`GPIO 69`)** acts as **`SUPER`**, while the front **Home button** is dedicated to workspace switching:

| Shortcut | Action |
| :--- | :--- |
| **`Home` (tap, <350 ms)** | Cycle to next workspace (`1 → 2 → 3 → 4 → 5 → 1`) |
| **`Shift + Home` (tap)** | Cycle to previous workspace (`1 → 5 → 4 → 3 → 2 → 1`) |
| **`Home` (hold, ≥350 ms)** | Jump straight back to Workspace 1 |
| **`Side Super + Home` (tap / hold)** | Move active window to next workspace / Workspace 1 |
| **`Sym + H / J / K / L`** | Arrow keys (Left / Down / Up / Right) |
| **`Right Alt + Key`** | Printed symbols & digits |
| **`Sym + Space`** | Toggle IME (Fcitx5 / Japanese ↔ English) |
| **`Super + Return`** | Open terminal (`foot`) |
| **`Super + Space`** | Open app launcher (`fuzzel`) |
| **`Super + Q`** / **`Super + Shift + B`** | Launch `qutebrowser` / `Firefox` |
| **`Super + Shift + C`** | Launch `Q100 Camera` (`Space` shoot, `Tap`/`A` AF, `,`/`.` manual focus, `F` flip, `T` torch, `R` rotate, `G` gallery) |
| **`Super + W`** | Close active window |
| **`Super + D`** | Toggle capacitive touchpad ON/OFF |
| **`Super + G`** | Toggle rear torch LED ON/OFF |
| **`Super + B`** | Toggle keyboard backlight ON/OFF |
| **`Super + P / O`** or **`Super + Vol+/Vol-`** | Screen brightness up / down |
| **`Power` (short press)** | Enter kernel `s2idle` sleep & wake (`q100-hwctl standby-toggle` for non-`s2idle` standby) |
| **`Ctrl + Shift + C / V`** (`foot`) | Copy / paste in terminal |
| **`Ctrl + Shift + O / U`** (`foot`) | Open / copy visible URLs in terminal |

---

## 6. Restoring Stock Android 13

Boot into fastboot mode and point `restore-stock.sh` at your pre-flash stock backup directory:
```bash
./scripts/restore-stock.sh /path/to/your/stock_backup_dir
```
*(The bootloader is intentionally kept unlocked for safety.)*

---

## Credits & License
- Original Q100 drivers, Device Tree, configs, and build scripts are licensed under **GPL-2.0** (see [LICENSE](LICENSE)).
- Built directly upon the MT6789 mainline kernel patches, CONNSYS/ECCCI ports, and ModemManager `mtk-ccci` plugin from [wolf109909/zinwa-q25-linux](https://github.com/wolf109909/zinwa-q25-linux).
- Hardware mapping cross-referenced with [TrissElan/uniwa-q100-lineage-20](https://github.com/TrissElan/uniwa-q100-lineage-20).
