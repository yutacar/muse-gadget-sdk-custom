/*
 * Seeed Studio reSpeaker Clip 向け 専用サイドチャット音声送信モジュール
 *
 * Wi-Fi を一切使わず、既存の BLE リレー VM セッション（mg_vm_session）経由で
 * POST /chat/stream へ Clip 専用の永続 session_id（サイドチャット UUID）を付与して
 * 16kHz PCM WAV 音声メモをストリーミング送信する。
 */

#ifndef CLIP_SIDE_CHAT_H
#define CLIP_SIDE_CHAT_H

#include <stdbool.h>

/* 専用サイドチャット送信が動作中（録音・アップロード・返答待ち）かを返す */
bool clip_side_chat_is_active(void);

/* 現在の専用サイドチャットがアップロード中かを返す（OLED 表示用） */
bool clip_side_chat_is_uploading(void);

/* 直前の録音が無音のため送信キャンセルされた直後かを返す（OLED 表示用） */
bool clip_side_chat_is_no_voice(void);

/* 現在メインチャットモード（標準 BLE PTT）が選択されているかを返す */
bool clip_side_chat_is_main_mode(void);

/* サブチャット（SIDECHAT）⇔ メインチャット（MAINCHAT）を切り替える（mg_app_wq 推奨） */
bool clip_side_chat_toggle_mode(void);

/* モード切替直後のフィードバック表示期間中かを返す（OLED 表示用） */
bool clip_side_chat_mode_just_switched(void);

#endif /* CLIP_SIDE_CHAT_H */
