# Seeed Studio reSpeaker Clip (nRF5340) — Ultra-Low-Power BLE Port

**Seeed Studio reSpeaker Clip**（nRF5340 + nPM1300 + デュアル PDM マイク + 0.5 インチ CH1115 OLED + バイブレーションモーター + 8 MB 外部 SPI Flash）向けの **超省電力 BLE 専用 Muse Gadget 移植版** です。

## 主な特徴

- **長時間バッテリー駆動（BLE 専用・超省電力設計）**
  - Wi-Fi（nRF7002 / QSPI）・microSD（SPI4 / LDO2）・デバッグ UART・アプリ起動時 USB を完全停止。
  - PDM マイク電源（nPM1300 LDO1 1.8V + `P1.14`）はボタン長押しの録音中のみ ON、終了直後に即遮断。
  - CH1115 OLED は操作・通知の 3.5 秒後にアニメーションタイマー停止＋チャージポンプごと `PM_DEVICE_ACTION_SUSPEND`。
  - BLE 接続は無操作 2 分でスリープ間隔（125〜200 ms / latency 4）へ自動移行し、ボタン押下時に即座にアクティブ復帰。
- **専用サイドチャットへの BLE リレー直送り（Wi-Fi 不使用）**
  - 既存の暗号化 BLE リレー VM セッション（`mg_vm_session`）経由で `POST /chat/stream` に Clip 専用の永続 `session_id`（ZMS 保存 UUID v4）を付与して 16 kHz PCM WAV 音声メモをストリーミング送信。
  - メインチャットを汚さずに Clip 専用のサイドチャットへ発話と Muse のテキスト返答をまとめます（アプリ側でサイドチャットを削除した場合は次回自動で新 UUID を発行）。
- **動く標準 Built-in Pixel Muse OLED UI**
  - 88×48 モノクロ OLED の左側に SDK 標準の Pixel Muse（32×38）を配置し、画面点灯中のみ 4 fps でアニメーション（待機：呼吸＋まばたき＋手振り、話しかけ中：耳当て＋口パク＋音波、送信／思考中：あご当て＋キョロキョロ、返答完了：両手バンザイ＋笑顔）。
  - 右側にバッテリーアイコン・残量（%）・状態を表示。
- **工場出荷時 MCUboot 互換**
  - 工場出荷時の MCUboot（88 KB / `OVERWRITE_ONLY` / RSA-2048 プロジェクト鍵）およびパーティション配置に完全整合。充電ドック接続＋ボタン 8〜10 秒長押しの `Recovery Mode` から `clip.dfu` で安全に書き込み・純正復旧可能。

## 操作方法

- **短押し 1 回（0.25 秒未満）**：録音せず OLED を 3.5 秒点灯し、バッテリー残量と現在の送信先モード（`SIDECHAT` / `MAINCHAT`）を確認。
- **ダブルクリック（短押しを 0.45 秒以内に 2 回）**：送信先を **`SIDECHAT`（専用サイドチャット）⇔ `MAINCHAT`（標準メインチャット）** で切り替え（ダブルバイブ通知＋ ZMS へ永続保存）。
- **長押し（0.25 秒以上）**：押しながら話しかけ、離すと選択中のチャットへ送信。
  - `SIDECHAT` モード：DC 除去付き発話検知ゲートを搭載し、無音や誤長押し時は通信せず `NO VOICE / CANCELED` で破棄。発話時のみ専用サイドチャットへ送信（`TALKING` → `SENDING` → `THINK..` → `DONE!` ＋完了振動）。
  - `MAINCHAT` モード：標準 BLE 音声として Muse アプリのメインチャットへ送信（アプリ側処理のため音声ファイル添付なし）。
- **ファームウェア更新（Recovery Mode）**：USB 接続した充電ドックに本体を載せ、アクションボタンを 8〜10 秒長押し。
- **ペアリング初期化**：コールドブート時にボタンを 5 秒長押しし、`RESET? / RELEASE` で離す。

## ビルドと書き込み

### 前提環境
- **nRF Connect SDK v3.3.0**（`~/ncs/v3.3.0`）＋ **Zephyr SDK 0.17.0** ＋ `dtc`
- 公式 [Seeed-Studio/reSpeaker_Clip](https://github.com/Seeed-Studio/reSpeaker_Clip) リポジトリ（`ZEPHYR_EXTRA_MODULES` として指定、MCUboot パッチ `patches/mcuboot/0*.patch` を適用し `pip install -e sdk[dfu]` で `clip.dfu` を導入）

### 手順

```sh
# 1. SDK トークンをリポジトリ外に保存（初回のみ）
mkdir -p ~/.config/muse-gadgets && chmod 700 ~/.config/muse-gadgets
echo 'CONFIG_MG_SDK_TOKEN="mgst_..."' > ~/.config/muse-gadgets/zephyr-sdk-token.conf
chmod 600 ~/.config/muse-gadgets/zephyr-sdk-token.conf

# 2. 超省電力リリース版をビルド（ビルド出力はリポジトリ外へ）
cd ~/ncs/v3.3.0
export ZEPHYR_TOOLCHAIN_VARIANT=zephyr
export ZEPHYR_SDK_INSTALL_DIR=$HOME/zephyr-sdk-0.17.0
export ZEPHYR_EXTRA_MODULES=/path/to/reSpeaker_Clip
source ~/ncs/v3.3.0/zephyr/zephyr-env.sh

west build --sysbuild --pristine \
  -b clip/nrf5340/cpuapp \
  -d ~/ncs/v3.3.0/build-clip-muse \
  /path/to/muse-gadget-sdk-custom/zephyr -- \
  -DEXTRA_CONF_FILE="$HOME/.config/muse-gadgets/zephyr-sdk-token.conf;/path/to/muse-gadget-sdk-custom/zephyr/overlay-release.conf" \
  -DSB_EXTRA_CONF_FILE="/path/to/muse-gadget-sdk-custom/zephyr/respeaker_clip/sysbuild.conf"

# 3. Recovery Mode（充電ドック＋ボタン 8〜10 秒長押し）にして書き込み
clip.dfu --ports
clip.dfu --port /dev/cu.usbmodem101 ~/ncs/v3.3.0/build-clip-muse/zephyr/zephyr/zephyr.signed.bin
```

> **Note**: macOS では Recovery Mode 時に 2 つのシリアルポート（例: `usbmodem101` / `usbmodem103`）が見える場合があります。若い番号のポートを `--port` で明示指定してください。
