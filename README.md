# UNIWA Q100 × Omarchy (Mainline Linux 7.3.3 + Arch Linux ARM + Hyprland)

**UNIWA Q100**（MediaTek MT6789 / Helio G99, 8GB RAM / 128GB UFS, 4.2" 720×672 正方形ディスプレイ, 35キー物理 QWERTY ＋ 静電タッチパッド）上で、**メインライン Linux 7.3.3＋Arch Linux ARM＋Hyprland（Omarchy 風構成）**をネイティブ起動するためのオープンソース移植リポジトリ＆再現ビルドスクリプト集です。

> [!IMPORTANT]
> **再配布ポリシー（重要）**
> 本リポジトリには **OS イメージ、ストック ROM、MediaTek/Awinic 等のプロプライエタリファームウェア・バイナリは一切含みません**。
> すべてのカーネルソース・パッケージは公式アップストリームから取得し、Wi-Fi/BT/スピーカー/LTE モデム用ファームウェアは**ユーザー自身の UNIWA Q100 本体内（ストック `super` / `nvdata` / `md1img` パーティション）から直接抽出・マウント**する方式を採用しています。

---

## 1. 重要な安全上の注意（必読）

1. **最初に必ずストック全パーティションをバックアップしてください**（`mtkclient` 推奨：`boot_a/b`, `vendor_boot_a/b`, `dtbo_a/b`, `vbmeta*`, `lk`, `nvdata`, `nvcfg`, `protect1/2`, `persist`, `md1img_a/b`）。
2. **`boot` パーティションに外部 ramdisk を含む `boot.img` を絶対に焼かないでください**。UNIWA Q100 の LK は外部 ramdisk 付き `boot` で正常起動しません。必ず本スクリプトが生成する **ramdisk-less `boot_ramdiskless.img`（`Image.gz` 内蔵 DTB ＋ 内蔵 `initramfs.cpio`）** を使用してください。
3. **カスタムパーティションのままブートローダーを再ロック（relock）しないでください**。また `vbmeta --flags 1` 等で検証設定を壊さないでください（`boot_a` と `userdata` のみを書き換え、`vbmeta` / `super` / `vendor_boot` / `boot_b` はストックのまま保持します）。

---

## 2. ハードウェア動作状況

| サブシステム | ハードウェア / ドライバ | 状態 | 備考 |
| :--- | :--- | :---: | :--- |
| **ディスプレイ** | BOE `NV3051F` 720×672 DSI (`panel-boe-nv3051f-q100`) | 動作 | 輝度調整対応 |
| **GPU** | Mali-G57 MC2 (`panfrost` + Mesa) | 動作 | Hyprland ハードウェア合成 |
| **物理 QWERTY** | `AW9523B` 35キー (`matrix-keypad` + `keyd`) | 動作 | Sym+HJKL カーソル、右Alt 記号、バックライト |
| **静電タッチパッド** | Hynitron `CST5336` (`q100_hynitron_ts`) | 動作 | DWT（入力中無効）＋ `Super + D` 手動トグル |
| **タッチパネル** | Hynitron `CST3530` (`q100_hynitron_ts`) | 動作 | マルチタッチ対応 |
| **Wi-Fi / Bluetooth** | MT6789 CONNSYS (`wlan_drv_gen4m_6789`, `q25-bt-vhci`) | 動作 | 端末自身の `vendor_a` FW を使用 |
| **4G LTE データ通信** | MT6789 MD1 (`ECCCI`/`ccmni` + `modemmanager-q100`) | 動作 | PAP/CHAP 認証・IPv4 単体 `+EIF` 対応（IIJmio 等確認済み） |
| **スピーカー / マイク** | Dual `AW88394` + MT6358 AMIC (`q100_afe_audio`) | 動作 | PipeWire 出力・録音対応（3.5mm 端子は非搭載） |
| **バッテリー / 充電** | MT6358 Gauge + `SCV89602D` (`q100_scv89602_charger`) | 動作 | 残量・電流・充電状態取得 |
| **USB-C PD / Gadget** | `SC2150` (`tcpci` Sink/Device) + USB NCM | 動作 | `10.15.19.82` で USB 経由 SSH |
| **microSD スロット** | `11240000.mmc` (`GPIO7 ACTIVE_HIGH`) | 動作 | UHS-I SDR104、起動時 `/mnt/sdcard` 自動マウント（`nofail`） |
| **NFC** | `ST21NFC` (`i2c3 @ 0x08`, MT6366 `XO_NFC` 有効化) | 動作 | `/dev/st21nfc` NCI 応答確認済み |
| **センサー群 (IIO)** | `QMI8658C` (SPI2 6軸IMU), `MMC5603` (地磁気), `STK6A7x` (照度/近接) | 動作 | `q100_sensors` で一括 IIO 登録 |
| **トーチ LED / バイブ** | `SGM3140` (`GPIO157`) / `mt6366_vibr_reg` | 動作 | `Super + G` トーチ切替、`q100-hwctl buzz` |
| **カメラ / 指紋** | MT6789 CAMSYS / FocalTech TEE | 非対応 | メインライン非対応 / TrustZone 専用 |
| **Deep Sleep / VoLTE** | `s2idle` / IMS 音声 | 未対応 | 電源短押しで疑似省電力（画面OFF＋入力無効）を実装 |

---

## 3. リポジトリ構成

```text
.
├── devicetree/mt8781-uniwa-q100.dts      # UNIWA Q100 メインライン DTS
├── kernel/q100.config                    # Linux 7.3.3 用 Q100 差分コンフィグ
├── drivers/                              # Q100 専用 GPL-2.0 カーネルドライバ群
│   ├── display/panel-boe-nv3051f-q100.c  # BOE NV3051F DSI パネル
│   ├── touchscreen/q100_hynitron_ts.c    # CST3530 タッチ + CST5336 タッチパッド
│   ├── audio/                            # MT6789 AFE + Dual AW88394 スピーカー/マイク
│   ├── power/q100_scv89602_charger.c     # SCV89602D チャージャー
│   ├── sensors/q100_sensors.c            # MMC5603 + STK6A7x + QMI8658C (IIO)
│   └── nfc/st21nfc.c                     # ST21NFC (XO_NFC クロック有効化対応)
├── packages/modemmanager-q100/           # MTK CCCI + PAP/CHAP + IPv4 EIF プラグイン PKGBUILD
├── rootfs/                               # Arch Linux ARM / Hyprland / keyd / systemd 設定オーバーレイ
├── build/                                # パッケージリスト & pacman 設定
└── scripts/                              # 再現ビルド・書き込み・復旧スクリプト
    ├── 01-setup-sources.sh               # Linux 7.3.3 & zinwa-q25-linux 取得・パッチ適用
    ├── 02-build-all.sh                   # カーネル + ルートFS + ramdisk-less boot.img 一括生成
    ├── 03-flash-fastboot.sh              # 安全チェック付き fastboot 書き込み
    ├── 04-postinstall-device.sh          # 端末自身からの FW 抽出 + modemmanager-q100 導入 + APN 設定
    └── restore-stock.sh                  # バックアップからのストック Android 復旧
```

---

## 4. 再現ビルド＆導入手順（Linux ホスト上）

### 必要なホストツール（Arch Linux の場合）
```bash
sudo pacman -S --needed base-devel git curl python rsync cpio btrfs-progs \
  arch-install-scripts qemu-user-static qemu-user-static-binfmt \
  aarch64-linux-gnu-gcc android-tools mkbootimg avbtool
```

### Step 1: ソース取得＆パッチ適用
```bash
./scripts/01-setup-sources.sh
```
`work/zinwa-q25-linux`（検証済みコミットに固定）と `cdn.kernel.org` の `linux-7.3.3.tar.xz` を取得し、MT6789 パッチと Q100 DTS/コンフィグを適用します。

### Step 2: フルビルド（カーネル・ドライバ・rootfs・ramdisk-less boot.img）
```bash
sudo Q100_USER=youruser Q100_PASS=yourpass SSH_PUBKEY=~/.ssh/id_ed25519.pub \
  ./scripts/02-build-all.sh
```
生成物（`out/` 配下）：
- `out/boot_ramdiskless.img`（外部 ramdisk 0 バイト、AVB ハッシュフッター付き）
- `out/userdata/userdata_*.simg`（48 MiB 分割 btrfs スパースイメージ）

### Step 3: Fastboot で書き込み
ブートローダーアンロック済みの UNIWA Q100 を fastboot モードで接続して実行します（事前に必ずバックアップを取得してください）：
```bash
./scripts/03-flash-fastboot.sh
```

### Step 4: 初回起動後のデバイスセットアップ（FW 抽出・LTE プラグイン導入）
起動後（USB NCM `10.15.19.82` で SSH 接続可能）、実機を Wi-Fi につないだ状態で実行します：
```bash
# 例: IIJmio (ドコモ回線) の場合
./scripts/04-postinstall-device.sh \
  --host youruser@10.15.19.82 \
  --apn iijmio.jp --user mio@iij --pass iij --con-name iijmio
```
これにより、端末自身のストック `vendor_a` / `nvdata` から Wi-Fi・BT・スピーカー FW が `/lib/firmware` へ抽出され、`modemmanager-q100` が実機ビルド・導入されます。

> **日本語入力（Meltype）について**: Fcitx5 設定（`Sym + Space` で日英切替）は `rootfs/` に同梱済みです。Meltype 本体は公式リリース（`Meltype` の `aarch64` リリース＋`fcitx5` アドオン）を Arch Linux ARM の Fcitx5 向けにビルドして導入してください。

---

## 5. キーバインド一覧（Hyprland + keyd）

| 操作 | 動作 |
| :--- | :--- |
| **`Sym + H / J / K / L`** | カーソル移動（左 / 下 / 上 / 右） |
| **`右 Alt + キー`** | 記号・数字入力（物理刻印準拠） |
| **`Sym + Space`** | 日本語入力（IME）ON/OFF 切替 |
| **`Super + Return`** | ターミナル（`foot`）起動 |
| **`Super + Space`** | アプリランチャー（`fuzzel`） |
| **`Super + Q`** / **`Super + Shift + B`** | `qutebrowser` / `Firefox` 起動 |
| **`Super + W`** | アクティブウィンドウを閉じる |
| **`Super + D`** | 静電タッチパッド手動 ON/OFF |
| **`Super + G`** | 背面トーチ LED ON/OFF |
| **`ホームボタン短押し`** / **`Shift + ホーム`** | ワークスペース切替（1〜5 循環 / 逆循環） |
| **`ホームボタン長押し`**（0.35秒） | ワークスペース 1 へ直接戻る |
| **`Super（サイドボタン）+ ホーム短押し / 長押し`** | アクティブウィンドウを次のワークスペース / ワークスペース 1 へ移動 |
| **`Super + K`** | キーボードバックライト ON/OFF |
| **`電源ボタン短押し`** | 疑似省電力モード（画面 OFF＋タッチ/タッチパッド無効）トグル |

---

## 6. ストック Android への復旧

事前に取得したストックバックアップディレクトリを指定して fastboot モードで実行します：
```bash
./scripts/restore-stock.sh /path/to/your/stock_backup_dir
```
（※安全のためブートローダーの再ロックは行いません）

---

## クレジット・ライセンス
- 本リポジトリの独自ドライバ・DTS・スクリプトは **GPL-2.0-only** / **GPL-2.0-or-later** で提供されます。
- MT6789 メインライン基盤・CONNSYS/ECCCI 移植・ModemManager `mtk-ccci` プラグインは [wolf109909/zinwa-q25-linux](https://github.com/wolf109909/zinwa-q25-linux) の多大な成果をベースに UNIWA Q100 向けに適合・拡張したものです。
- デバイス解析の参照元として [TrissElan/uniwa-q100-lineage-20](https://github.com/TrissElan/uniwa-q100-lineage-20) を活用しています。
