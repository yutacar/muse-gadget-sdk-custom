# M5Stack CoreP4X (Wi-Fi 6 拡張モジュール付き)

**M5Stack CoreP4X**（Stamp-P4X / ESP32-P4 rev3）に別売りの **Stamp-AddOn C6 For P4**（Wi-Fi 6 / BLE 拡張モジュール）を装着した構成向けの最小構成（MVP）＋ **6軸IMU（LSM6DS3TR-C）持ち上げ・シェイク起動** プロファイルです。

## ハードウェア構成

- **MCU**: ESP32-P4NRW32X（rev3, 400 MHz, 16 MB QIO Flash, 32 MB PSRAM）
- **ディスプレイ**: 2.64インチ 480×480 正方形 IPS 液晶（ST7102, 2-lane MIPI-DSI, 180度回転で正立）
- **タッチ**: CST3530（I2C `0x58`）
- **オーディオ**: ES8311 DAC（`0x18`）+ AW8737A 1Wスピーカー + ES7210 デュアルMEMSマイク（`0x40`）
- **電源・IO**: M5IOE1（`0x6F` / `0x4F` 自動検出）+ M5PM1（`0x6E`）
- **6軸IMU**: LSM6DS3TR-C（I2C `0x6A` / `0x6B` 自動検出, 26 Hz / ±4g）
- **無線（Wi-Fi 6 / BLE）**: Stamp-AddOn C6 For P4（ESP-Hosted 2.12, 4-bit SDIO Slot 1: CLK=43, CMD=44, D0=45, D1=46, D2=47, D3=48, RESET=42）
- **コンソール**: ESP32-P4 内蔵 USB Serial/JTAG（USB-C ポート）

## 持ち上げ・シェイク起動

- 起動初期状態から **持ち上げ起動（Lift）** および **シェイク起動（Shake）** が有効になっています。
- 画面スリープ中に本体を持ち上げて自分の方へ傾けるか、軽く 1.5〜2 往復振ると自動で画面が復帰します。
- 設定画面の **Settings → Auto-sleep → Lift / shake wake** からいつでも ON/OFF 切り替えできます（同じ画面で **Face-down quiet** も切り替え可能）。

## ビルドと書き込み

ESP-IDF **v6.0.3**（`esp32p4` ツールチェーン付き）を有効化してからビルドします。

```sh
# 1. SDKトークンをリポジトリ外に保存（初回のみ）
mkdir -p ~/.config/muse-gadgets && chmod 700 ~/.config/muse-gadgets
echo 'CONFIG_GADGET_SDK_TOKEN="mgst_..."' > ~/.config/muse-gadgets/sdkconfig.sdk_token
chmod 600 ~/.config/muse-gadgets/sdkconfig.sdk_token

# 2. ビルド（日本語フォント＋音声通話返答付き）
MUSE_CJK=1 MUSE_CALLS=1 tools/muse/board.sh build corep4x

# 3. 書き込み
MUSE_CJK=1 MUSE_CALLS=1 tools/muse/board.sh flash corep4x
```

## Stamp-AddOn C6 ファームウェアに関する注意

ホスト側は **ESP-Hosted 2.12** を使用します。Stamp-AddOn C6 For P4 に古いバージョンのスレーブファームウェアが入っている場合は、Tab5 と同様に ESP-Hosted 2.12 系の C6 スレーブファームウェア（例: `esp32c6-v2.12.13.bin`）へ更新してください。
