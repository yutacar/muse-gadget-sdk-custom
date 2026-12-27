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

#endif /* CLIP_SIDE_CHAT_H */
