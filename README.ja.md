# UNIWA Q100 × Omarchy (Mainline Linux 7.3.3 + Arch Linux ARM + Hyprland)

> **Language:** [English](README.md) | **日本語 (Japanese)**

**UNIWA Q100**（MediaTek MT6789 / Helio G99, 8GB RAM / 128GB UFS, 4.2" 720×672 正方形 IPS ディスプレイ, 35キー物理 QWERTY ＋ 静電タッチパッド）上で、**メインライン Linux 7.3.3 ＋ Arch Linux ARM ＋ Hyprland（Omarchy 風構成）**をネイティブ起動するためのオープンソース移植リポジトリ＆再現ビルドスクリプト集です。

> [!IMPORTANT]
> **再配布ポリシー（重要）**
> 本リポジトリには **OS イメージ、ストック ROM、MediaTek/Awinic 等のプロプライエタリファームウェア・バイナリは一切含みません**。
> すべてのカーネルソース・パッケージは公式アップストリームから取得し、Wi-Fi/BT/スピーカー/LTE モデム用ファームウェアは**ユーザー自身の UNIWA Q100 本体内（ストック `super` / `nvdata` / `md1img` パーティション）から直接抽出・マウント**する方式を採用しています。

---

## 1. 重要な安全上の注意（必読）

1. **最初に必ずストック全パーティションをバックアップしてください**（`mtkclient` 推奨：`boot_a/b`, `vendor_boot_a/b`, `dtbo_a/b`, `vbmeta*`, `lk`, `nvdata`, `nvcfg`, `protect1/2`, `persist`, `md1img_a/b`）。
2. **`boot` パーティションに外部 ramdisk を含む `boot.img` を絶対に焼かないでください**。UNIWA Q100 の LK は外部 ramdisk 付き `boot` で正常起動しません。必ず本スクリプトが生成する **ramdisk-less `boot_ramdiskless.img`（`Image.gz` 内蔵 DTB ＋ 内蔵 `initramfs.cpio`）** を使用してください。
3. **カスタムパーティションのままブートローダーを再ロック（relock）しないでください**。また `vbmeta --flags 1` 等で検証設定を壊さないでください（`boot_a` と `userdata` のみを書き換え、`vbmeta` / `super` / `vendor_boot` / `boot_b` はストックのまま保持します）。

### 運用上の注意（再起動・`s2idle`・復旧）

- **長時間の `s2idle` 運用後の再起動は `poweroff` → 電源オン（コールドブート）を推奨**：MT6789 の通常 `reboot`（PSCI `SYSTEM_RESET` 経由のウォームリセット）では DRAM がコールド再初期化されない場合があり、長時間稼働・多数回の `s2idle` 後の `reboot` 直後に一過性のメモリ／読み込みビット化けが発生することがあります（症状例：`wlan_drv_gen4m_6789` 読み込み時のカーネル Oops → `q25-connsys.service` タイムアウト、Btrfs `csum failed` / `zstd decompression failed`、`greetd` や `NetworkManager` の `SIGSEGV` により GUI が起動せずコンソール画面に留まる）。
- **発生時の復旧方法**：上記は一過性の読み込み破損でありディスク上のデータ自体は壊れていません。**電源ボタン長押しによる強制リセット（PMIC コールドリセット）** で正常起動へ復旧します。念のため復旧後に `sudo btrfs scrub start -B /` でファイルシステム整合性を確認してください。
- **UFS 電源管理の安定化**：`rootfs/etc/udev/rules.d/65-q100-ufs-stability.rules` により、`11270000.ufs` に `rpm_lvl=0` / `spm_lvl=0` / `power/control=on` を設定し、`ufsphy` 無効環境での `s2idle` 中における不要な `HIBERN8`・`mphy` 電源断・`vreg LPM` 切替を抑止しています。

---

## 2. ハードウェア動作状況

| サブシステム | ハードウェア / ドライバ | 状態 | 備考 |
| :--- | :--- | :---: | :--- |
| **ディスプレイ** | BOE `NV3051F` 720×672 DSI (`panel-boe-nv3051f-q100`) | 動作 | 輝度調整対応 |
| **GPU** | Mali-G57 MC2 (`panfrost` + Mesa) | 動作 | Hyprland ハードウェア合成 |
| **物理 QWERTY** | `AW9523B` 35キー (`matrix-keypad` + `keyd`) | 動作 | Sym+HJKL カーソル、右Alt 記号、バックライト |
| **前面ホームボタン** | AW9523B Row 0 / Col 3 (`keyd` 短押し/長押し) | 動作 | 短押し：ワークスペース 1〜5 循環、長押し (0.35s)：ワークスペース 1 へ戻る |
| **静電タッチパッド** | Hynitron `CST5336` (`q100_hynitron_ts`) | 動作 | DWT（入力中無効）＋ `Super + D` 手動トグル |
| **タッチパネル** | Hynitron `CST3530` (`q100_hynitron_ts`) | 動作 | マルチタッチ対応 |
| **Wi-Fi / Bluetooth** | MT6789 CONNSYS (`wlan_drv_gen4m_6789`, `q25-bt-vhci`) | 動作 | 端末自身の `vendor_a` / `nvdata` FW を使用 |
| **4G LTE データ通信** | MT6789 MD1 (`ECCCI`/`ccmni` + `modemmanager-q100`) | 動作 | PAP/CHAP 認証・IPv4 単体 `+EIF` 対応（IIJmio / ドコモ回線確認済み） |
| **スピーカー / マイク** | Dual `AW88394` + MT6358 AMIC (`q100_afe_audio`) | 動作 | PipeWire 出力・録音対応（3.5mm 端子は非搭載） |
| **バッテリー / 充電** | MT6358 Gauge + `SCV89602D` (`q100_scv89602_charger`) | 動作 | 残量・電流・充電状態取得 |
| **USB-C PD / Gadget** | `SC2150` (`tcpci` Sink/Device) + USB NCM | 動作 | PD 3.0 認識＋USB 経由 SSH (`10.15.19.82`) |
| **microSD スロット** | `11240000.mmc` (`GPIO7 ACTIVE_HIGH`) | 動作 | UHS-I SDR104、起動時 `/mnt/sdcard` (`~/SDCard`) 自動マウント（`nofail`） |
| **NFC** | `ST21NFC` (`i2c3 @ 0x08`, MT6366 `XO_NFC` 有効化) | 動作 | `/dev/st21nfc` NCI 応答確認済み |
| **センサー群 (IIO)** | `QMI8658C` (SPI2 6軸IMU), `MMC5603` (地磁気), `STK6A7x` (照度/近接) | 動作 | `q100_sensors` で一括 IIO 登録 |
| **トーチ LED / バイブ** | `SGM3140` (`GPIO157`) / `mt6366_vibr_reg` | 動作 | `Super + G` トーチ切替、`q100-hwctl buzz` |
| **カメラ（背面・前面）** | 背面 Sony `IMX298` (`2328×1748` 4.1MP + `DW9714/CN3927` VCM AF) / 前面 `GC08A8` (`3264×2448` 8.0MP) (`SENINF` + `CAMSV2` + `libq100isp`) | 動作 | メインライン 100%（専用 FourCC `V4L2_PIX_FMT_MTISP_SRGGB10` `'MBRA'`、プロプライエタリ ISP バイナリ不使用）。`Super + Shift + C` で `q100-camera` 起動（リアルタイムプレビュー、フル解像度バイリニア JPEG、高速 10-bit RAW タップ AF / MF、AE/AWB、トーチ、STREAMOFF ギャラリー） |
| **指紋センサー** | FocalTech TEE | 非対応 | TrustZone 専用 |
| **Deep Sleep (`s2idle`)** | Linux `freeze` (`mtk-pmic-keys` 復帰) | 動作 | 電源短押しでカーネル `s2idle` に突入（復帰時 USB NCM 自動再バインド・Wi-Fi PS/BTIF 制御・上限付きバックオフ＋疑似省電力フォールバック、カメラ常駐との両立検証済み）。画面 OFF 維持は `q100-hwctl standby-toggle` |
| **VoLTE / IMS** | MT6789 IMS 音声通話 | 未対応 | 4G LTE データ通信は `ModemManager` で動作 |

---

## 3. 再現ビルド＆導入手順（Linux ホスト上）

### 必要なホストツール（Arch Linux の場合）
```bash
sudo pacman -S --needed base-devel git curl python rsync cpio btrfs-progs \
  arch-install-scripts qemu-user-static qemu-user-static-binfmt \
  aarch64-linux-gnu-gcc android-tools mkbootimg avbtool
```

### Step 1: ソース取得＆パッチ適用
```bash
git clone https://github.com/misakidsp/uniwa-q100-omarchy.git
cd uniwa-q100-omarchy
./scripts/01-setup-sources.sh
```

### Step 2: フルビルド（カーネル・ドライバ・rootfs・ramdisk-less boot.img）
セキュリティ上、既定の弱いパスワード・root SSH ログインは無効化されています。必ず `SSH_PUBKEY` または強い `Q100_PASS` を明示指定してください（Wi-Fi/LTE 経由の SSH は鍵認証のみ許可）：
```bash
sudo Q100_USER=youruser Q100_PASS=your_strong_pass SSH_PUBKEY=~/.ssh/id_ed25519.pub \
  ./scripts/02-build-all.sh
```

### Step 3: Fastboot で書き込み（初回導入 vs ブート更新の分離）
```bash
# 新規インストール（boot と全 sparse chunk を事前検証し、確認のうえ userdata を消去して書き込み）
./scripts/03-flash-fastboot.sh --fresh-install

# 既存環境のカーネル／DTB のみ更新（userdata 保持。先に対応するカーネルモジュールを実機へ反映してください）
./scripts/03-flash-fastboot.sh --boot-only
```

### Step 4: 初回起動後のデバイスセットアップ（FW 抽出・LTE プラグイン導入）
```bash
# 例: IIJmio (ドコモ回線) の場合
./scripts/04-postinstall-device.sh \
  --host youruser@10.15.19.82 \
  --apn iijmio.jp --user mio@iij --pass iij --con-name iijmio
```

---

## 4. キーバインド一覧（Hyprland + keyd）

**サイドボタン（`GPIO 69`）が `Super` キー**、前面の **ホームボタンがワークスペース切替専用** です。

| 操作 | 動作 |
| :--- | :--- |
| **`ホームボタン短押し`**（0.35秒未満） | 次のワークスペースへ循環切替（`1 → 2 → 3 → 4 → 5 → 1`） |
| **`Shift + ホームボタン短押し`** | 前のワークスペースへ逆循環（`1 → 5 → 4 → 3 → 2 → 1`） |
| **`ホームボタン長押し`**（0.35秒以上） | **ワークスペース 1 へ直接戻る** |
| **`サイドボタン (Super) + ホーム短押し / 長押し`** | アクティブウィンドウを次のワークスペース / ワークスペース 1 へ移動 |
| **`Sym + H / J / K / L`** | カーソル移動（左 / 下 / 上 / 右） |
| **`右 Alt + キー`** | 記号・数字入力（物理刻印準拠） |
| **`Sym + Space`** | 日本語入力（IME）ON/OFF 切替 |
| **`Super + Return`** / **`Super + Space`** | ターミナル（`foot`） / ランチャー（`fuzzel`） |
| **`Super + Q`** / **`Super + Shift + B`** | `qutebrowser` / `Firefox` 起動 |
| **`Super + Shift + C`** | `Q100 Camera` 起動（`Space` 撮影、`タップ`/`A` AF、`,`/`.`: MF、`F` 切替、`T` トーチ、`R` 回転、`G` ギャラリー） |
| **`Super + W`** | アクティブウィンドウを閉じる |
| **`Super + D`** | 静電タッチパッド手動 ON/OFF |
| **`Super + G`** | 背面トーチ LED ON/OFF |
| **`Super + B`** | キーボードバックライト ON/OFF |
| **`Super + P / O`** または **`Super + Vol+/Vol-`** | 画面輝度 上げる / 下げる |
| **`電源ボタン短押し`** | カーネル `s2idle` スリープ / 復帰（非 `s2idle` の画面 OFF 待機は `q100-hwctl standby-toggle`） |
| **`Ctrl + Shift + C / V`** (`foot`) | ターミナル内コピー / ペースト |
| **`Ctrl + Shift + O / U`** (`foot`) | ターミナル内の URL を開く / コピー |

---

## 5. ストック Android への復旧

```bash
./scripts/restore-stock.sh /path/to/your/stock_backup_dir
```

---

## クレジット・ライセンス
- 本リポジトリの独自ドライバ・DTS・スクリプトは **GPL-2.0**（[LICENSE](LICENSE)）で提供されます。
- MT6789 メインライン基盤・CONNSYS/ECCCI 移植・ModemManager `mtk-ccci` プラグインは [wolf109909/zinwa-q25-linux](https://github.com/wolf109909/zinwa-q25-linux) をベースに UNIWA Q100 向けに適合・拡張したものです。
- デバイス解析の参照元として [TrissElan/uniwa-q100-lineage-20](https://github.com/TrissElan/uniwa-q100-lineage-20) を活用しています。
