/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#define VOICE_SAMPLE_RATE_HZ     16000
#define VOICE_CHANNELS           1
#define VOICE_BITS               16
#define VOICE_LANGUAGE           "ru"
#define VOICE_CHANNEL_NAME       "voice"
#define VOICE_CHAT_ID            "voice"

/**
 * Send 16 kHz mono 16-bit PCM to Groq Whisper.
 * @param out Receives the recognised text (NUL terminated).
 */
esp_err_t voice_stt_transcribe(const char *api_key, const int16_t *pcm, size_t samples,
                               char *out, size_t out_size);

/** Gemini API key for TTS (copied); empty/NULL selects the Google Translate fallback. */
void voice_tts_set_gemini_key(const char *key);

/** Handle returned to abort a running playback (barge-in). */
void voice_tts_abort(void);

/** Speak text (blocking): chunk, download from Google TTS, play. */
esp_err_t voice_tts_speak(const char *text);
