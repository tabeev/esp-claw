/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio_hub.h"
#include "audio_mixer.h"
#include "audio_playback.h"
#include "claw_paths.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "mbedtls/base64.h"
#include "voice_private.h"

#define TTS_URL_BASE        "https://translate.google.com/translate_tts?ie=UTF-8&client=tw-ob&tl=" VOICE_LANGUAGE "&q="
#define TTS_USER_AGENT      "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 Chrome/120 Safari/537.36"
#define TTS_FILE_NAME       "voice_tts.mp3"
#define TTS_GEMINI_URL      "https://generativelanguage.googleapis.com/v1beta/interactions"
#define TTS_GEMINI_MODEL    "gemini-3.8-flash-lite-tts"
#define TTS_GEMINI_VOICE    "Kore"
#define TTS_GEMINI_CHUNK    400
#define TTS_GEMINI_TIMEOUT_MS 40000
#define TTS_GEMINI_BODY_MAX (TTS_GEMINI_CHUNK * 2 + 512)
#define TTS_SSE_LINE_MAX    (256 * 1024)
#define TTS_RX_BLOCK        4096
#define TTS_GEMINI_RATE     24000
#define TTS_GEMINI_KEY_MAX  160
#define TTS_B64_BLOCK       4096
#define TTS_CHUNK_BUF       (TTS_GEMINI_CHUNK + 1)
#define TTS_PATH_MAX        96
#define TTS_CHUNK_MAX_BYTES 170
#define TTS_MAX_CHUNKS      5
#define TTS_URL_MAX         (sizeof(TTS_URL_BASE) + TTS_CHUNK_MAX_BYTES * 3 + 8)
#define TTS_TIMEOUT_MS      15000
#define TTS_MIN_MP3_BYTES   512
#define TTS_MIXER_WRITE_MAX 4096

static const char *TAG = "voice_tts";

static SemaphoreHandle_t s_lock;
static audio_playback_handle_t s_player;
static volatile bool s_abort;
static char s_gemini_key[TTS_GEMINI_KEY_MAX];

void voice_tts_set_gemini_key(const char *key)
{
    strlcpy(s_gemini_key, key ? key : "", sizeof(s_gemini_key));
}

static void tts_url_encode(const char *in, char *out, size_t out_size)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t pos = 0;

    for (; *in && pos + 4 < out_size; in++) {
        unsigned char c = (unsigned char)*in;

        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                c == '-' || c == '_' || c == '.' || c == '~') {
            out[pos++] = (char)c;
        } else {
            out[pos++] = '%';
            out[pos++] = hex[c >> 4];
            out[pos++] = hex[c & 0x0f];
        }
    }
    out[pos] = '\0';
}

/* Strip markdown decorations, emoji and URLs that sound bad when read aloud. */
static void tts_sanitize(const char *in, char *out, size_t out_size)
{
    size_t pos = 0;

    while (*in && pos + 5 < out_size) {
        unsigned char c = (unsigned char)*in;

        if (strncmp(in, "http://", 7) == 0 || strncmp(in, "https://", 8) == 0) {
            while (*in && *in != ' ' && *in != '\n') {
                in++;
            }
            continue;
        }
        if (c >= 0xF0) {            /* 4-byte UTF-8: emoji and symbols */
            in += 4;
            continue;
        }
        if (c == '*' || c == '#' || c == '`' || c == '_' || c == '~' || c == '>' || c == '|') {
            in++;
            continue;
        }
        if (c == '\n' || c == '\r' || c == '\t') {
            out[pos++] = ' ';
            in++;
            continue;
        }
        out[pos++] = (char)c;
        in++;
    }
    out[pos] = '\0';
}

/* Length of the next chunk (<= max_bytes), cut at a sentence/word boundary. */
static size_t tts_next_chunk_len(const char *text, size_t max_bytes)
{
    size_t len = strlen(text);
    size_t cut;
    size_t best = 0;

    if (len <= max_bytes) {
        return len;
    }
    cut = max_bytes;
    while (cut > 0 && ((unsigned char)text[cut] & 0xC0) == 0x80) {
        cut--;                      /* do not split a UTF-8 sequence */
    }
    for (size_t i = cut; i > cut / 2; i--) {
        char c = text[i - 1];

        if (c == '.' || c == '!' || c == '?' || c == ';' || c == ':') {
            best = i;
            break;
        }
        if (!best && (c == ',' || c == ' ')) {
            best = i;
        }
    }
    return best ? best : cut;
}

static esp_err_t tts_download(const char *chunk, const char *path)
{
    char *encoded = malloc(TTS_CHUNK_MAX_BYTES * 3 + 8);
    char *url = malloc(TTS_URL_MAX);
    FILE *file = NULL;
    esp_http_client_handle_t client = NULL;
    esp_err_t err = ESP_FAIL;
    int status;
    int total = 0;
    char buf[1024];

    if (!encoded || !url) {
        free(encoded);
        free(url);
        return ESP_ERR_NO_MEM;
    }
    tts_url_encode(chunk, encoded, TTS_CHUNK_MAX_BYTES * 3 + 8);
    snprintf(url, TTS_URL_MAX, "%s%s", TTS_URL_BASE, encoded);

    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = TTS_TIMEOUT_MS,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 2048,
        .buffer_size_tx = 2048,
    };
    client = esp_http_client_init(&cfg);
    file = fopen(path, "wb");
    if (!client || !file) {
        goto done;
    }
    esp_http_client_set_header(client, "User-Agent", TTS_USER_AGENT);
    if (esp_http_client_open(client, 0) != ESP_OK) {
        goto done;
    }
    if (esp_http_client_fetch_headers(client) < 0) {
        goto done;
    }
    status = esp_http_client_get_status_code(client);
    if (status != 200) {
        ESP_LOGE(TAG, "Google TTS HTTP %d", status);
        goto done;
    }
    for (;;) {
        int n = esp_http_client_read(client, buf, sizeof(buf));

        if (n <= 0) {
            break;
        }
        if (fwrite(buf, 1, (size_t)n, file) != (size_t)n) {
            goto done;
        }
        total += n;
    }
    err = total >= TTS_MIN_MP3_BYTES ? ESP_OK : ESP_FAIL;
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Google TTS returned only %d bytes", total);
    }

done:
    if (file) {
        fclose(file);
    }
    if (client) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
    }
    free(encoded);
    free(url);
    return err;
}

/* JSON-escape text into out (quotes, backslashes, control characters). */
static bool tts_json_escape(const char *in, char *out, size_t out_size)
{
    size_t pos = 0;

    for (; *in; in++) {
        unsigned char c = (unsigned char)*in;

        if (pos + 7 > out_size) {
            return false;
        }
        if (c == '"' || c == '\\') {
            out[pos++] = '\\';
            out[pos++] = (char)c;
        } else if (c < 0x20) {
            out[pos++] = ' ';
        } else {
            out[pos++] = (char)c;
        }
    }
    out[pos] = '\0';
    return true;
}

static esp_err_t tts_write_pcm(const void *data, size_t bytes, void *ctx)
{
    audio_mixer_track_handle_t track = (audio_mixer_track_handle_t)ctx;
    const uint8_t *p = (const uint8_t *)data;

    while (bytes > 0) {
        size_t chunk = bytes > TTS_MIXER_WRITE_MAX ? TTS_MIXER_WRITE_MAX : bytes;
        size_t written = audio_mixer_track_write(track, p, chunk);

        if (written == 0) {
            return ESP_FAIL;
        }
        p += written;
        bytes -= written;
    }
    return ESP_OK;
}

/* Resample 16-bit mono PCM (in_rate -> out_rate, linear) and write it to the mixer. */
static esp_err_t tts_write_resampled(audio_mixer_track_handle_t track, const int16_t *in,
                                     size_t in_samples, uint32_t in_rate,
                                     uint32_t out_rate, uint8_t out_channels)
{
    int16_t block[TTS_MIXER_WRITE_MAX / sizeof(int16_t)];
    const size_t out_samples = (size_t)((uint64_t)in_samples * out_rate / in_rate);
    const size_t per_block = sizeof(block) / sizeof(int16_t) / out_channels;
    size_t i = 0;

    while (i < out_samples && !s_abort) {
        size_t n = 0;

        for (; n < per_block && i < out_samples; n++, i++) {
            uint64_t pos = (uint64_t)i * in_rate;
            size_t idx = (size_t)(pos / out_rate);
            int frac = (int)((pos % out_rate) * 256 / out_rate);
            int a = in[idx];
            int b = idx + 1 < in_samples ? in[idx + 1] : a;
            int16_t v = (int16_t)(a + (((b - a) * frac) >> 8));

            for (uint8_t c = 0; c < out_channels; c++) {
                block[n * out_channels + c] = v;
            }
        }
        if (tts_write_pcm(block, n * out_channels * sizeof(int16_t), track) != ESP_OK) {
            return ESP_FAIL;
        }
    }
    return ESP_OK;
}

/* Find the base64 payload of the last "data" field in an SSE line, decode and play it. */
static esp_err_t tts_play_sse_line(char *line, uint8_t *pcm, size_t pcm_cap,
                                   audio_mixer_track_handle_t track,
                                   uint32_t out_rate, uint8_t out_channels, bool *first)
{
    char *key = NULL;
    char *cursor = line;
    char *b64;
    char *end;
    size_t olen = 0;

    while ((cursor = strstr(cursor, "\"data\"")) != NULL) {
        key = cursor;
        cursor += 6;
    }
    if (!key || !strstr(line, "audio")) {
        return ESP_OK;
    }
    b64 = key + 6;
    while (*b64 == ' ' || *b64 == ':') {
        b64++;
    }
    if (*b64 != '"') {
        return ESP_OK;
    }
    b64++;
    end = strchr(b64, '"');
    if (!end || end == b64) {
        return ESP_OK;
    }
    if (mbedtls_base64_decode(pcm, pcm_cap, &olen, (const unsigned char *)b64, (size_t)(end - b64)) != 0) {
        return ESP_OK;
    }
    if (*first) {
        ESP_LOGI(TAG, "first audio chunk (%u bytes)", (unsigned)olen);
        *first = false;
    }
    return tts_write_resampled(track, (const int16_t *)pcm, olen / sizeof(int16_t),
                               TTS_GEMINI_RATE, out_rate, out_channels);
}

/* Stream one chunk of text from Gemini TTS and play the audio as it arrives. */
static esp_err_t tts_stream_gemini(const char *chunk, audio_mixer_track_handle_t track,
                                   uint32_t out_rate, uint8_t out_channels)
{
    char *escaped = malloc(TTS_GEMINI_CHUNK * 2 + 16);
    char *body = malloc(TTS_GEMINI_BODY_MAX);
    char *line = heap_caps_malloc(TTS_SSE_LINE_MAX, MALLOC_CAP_SPIRAM);
    uint8_t *pcm = heap_caps_malloc(TTS_SSE_LINE_MAX, MALLOC_CAP_SPIRAM);
    char *rx = malloc(TTS_RX_BLOCK);
    esp_http_client_handle_t client = NULL;
    esp_err_t err = ESP_FAIL;
    size_t line_len = 0;
    bool overflow = false;
    bool first = true;
    int body_len;
    int status;

    if (!escaped || !body || !line || !pcm || !rx) {
        err = ESP_ERR_NO_MEM;
        goto done;
    }
    if (!tts_json_escape(chunk, escaped, TTS_GEMINI_CHUNK * 2 + 16)) {
        goto done;
    }
    body_len = snprintf(body, TTS_GEMINI_BODY_MAX,
                        "{\"model\":\"" TTS_GEMINI_MODEL "\",\"stream\":true,\"input\":[{\"type\":\"user_input\","
                        "\"content\":[{\"type\":\"text\",\"text\":\"%s\"}]}],\"response_format\":{\"type\":\"audio\"},"
                        "\"generation_config\":{\"speech_config\":[{\"voice\":\"" TTS_GEMINI_VOICE "\"}]}}",
                        escaped);
    if (body_len <= 0 || body_len >= TTS_GEMINI_BODY_MAX) {
        goto done;
    }
    esp_http_client_config_t cfg = {
        .url = TTS_GEMINI_URL,
        .method = HTTP_METHOD_POST,
        .timeout_ms = TTS_GEMINI_TIMEOUT_MS,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 2048,
        .buffer_size_tx = 2048,
    };
    client = esp_http_client_init(&cfg);
    if (!client) {
        goto done;
    }
    esp_http_client_set_header(client, "x-goog-api-key", s_gemini_key);
    esp_http_client_set_header(client, "Content-Type", "application/json");
    if (esp_http_client_open(client, body_len) != ESP_OK ||
            esp_http_client_write(client, body, body_len) != body_len ||
            esp_http_client_fetch_headers(client) < 0) {
        goto done;
    }
    status = esp_http_client_get_status_code(client);
    if (status != 200) {
        int n = esp_http_client_read(client, rx, TTS_RX_BLOCK - 1);

        rx[n > 0 ? n : 0] = '\0';
        ESP_LOGE(TAG, "Gemini TTS HTTP %d: %.200s", status, rx);
        goto done;
    }
    err = ESP_OK;
    while (!s_abort && err == ESP_OK) {
        int n = esp_http_client_read(client, rx, TTS_RX_BLOCK);

        if (n <= 0) {
            break;
        }
        for (int i = 0; i < n && err == ESP_OK; i++) {
            if (rx[i] != '\n') {
                if (line_len + 1 < TTS_SSE_LINE_MAX) {
                    line[line_len++] = rx[i];
                } else {
                    overflow = true;
                }
                continue;
            }
            line[line_len] = '\0';
            if (!overflow && line_len > 0) {
                err = tts_play_sse_line(line, pcm, TTS_SSE_LINE_MAX, track, out_rate, out_channels, &first);
            }
            line_len = 0;
            overflow = false;
        }
    }
    if (first && err == ESP_OK) {
        ESP_LOGE(TAG, "Gemini TTS stream had no audio");
        err = ESP_FAIL;
    }

done:
    if (client) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
    }
    free(escaped);
    free(body);
    free(line);
    free(pcm);
    free(rx);
    return err;
}

static esp_err_t tts_play_file(const char *path)
{
    audio_mixer_handle_t mixer = NULL;
    audio_mixer_track_handle_t track = NULL;
    audio_playback_handle_t player = NULL;
    uint32_t rate = 0;
    uint8_t channels = 0;
    uint8_t bits = 0;
    esp_err_t err;

    err = audio_hub_get_mixer(&mixer);
    if (err != ESP_OK) {
        return err;
    }
    err = audio_mixer_open_track(mixer, AUDIO_MIXER_TRACK_SYSTEM, "voice_mode", &track);
    if (err != ESP_OK) {
        return err;
    }
    (void)audio_mixer_track_info(track, &rate, &channels, &bits);
    audio_playback_config_t config = {
        .output_format = {.sample_rate = rate, .channels = channels, .bits = bits},
        .write = tts_write_pcm,
        .write_ctx = track,
    };
    err = audio_playback_create(&config, &player);
    if (err == ESP_OK) {
        s_player = player;
        err = audio_playback_play(player, path, 0, true);
        s_player = NULL;
        audio_playback_delete(player);
    }
    audio_mixer_close_track(track);
    return err;
}

void voice_tts_abort(void)
{
    s_abort = true;
    if (s_player) {
        audio_playback_stop(s_player);
    }
}

esp_err_t voice_tts_speak(const char *text)
{
    char path[TTS_PATH_MAX];
    char *clean = NULL;
    char chunk[TTS_CHUNK_BUF];
    const bool gemini = s_gemini_key[0] != '\0';
    const size_t max_chunk = gemini ? TTS_GEMINI_CHUNK : TTS_CHUNK_MAX_BYTES;
    const char *cursor;
    audio_mixer_track_handle_t track = NULL;
    uint32_t rate = 0;
    uint8_t channels = 0;
    uint8_t bits = 0;
    esp_err_t err = ESP_OK;

    if (!text || !text[0]) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
        if (!s_lock) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (claw_paths_join(CLAW_PATH_DATA, TTS_FILE_NAME, path, sizeof(path)) != ESP_OK) {
        return ESP_FAIL;
    }
    clean = malloc(strlen(text) + 8);
    if (!clean) {
        return ESP_ERR_NO_MEM;
    }
    tts_sanitize(text, clean, strlen(text) + 8);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_abort = false;
    cursor = clean;
    if (gemini) {
        audio_mixer_handle_t mixer = NULL;

        err = audio_hub_get_mixer(&mixer);
        if (err == ESP_OK) {
            err = audio_mixer_open_track(mixer, AUDIO_MIXER_TRACK_APP, "voice_mode", &track);
        }
        if (err != ESP_OK) {
            xSemaphoreGive(s_lock);
            free(clean);
            return err;
        }
        (void)audio_mixer_track_info(track, &rate, &channels, &bits);
    }
    for (int i = 0; i < TTS_MAX_CHUNKS && !s_abort; i++) {
        size_t len;

        while (*cursor == ' ') {
            cursor++;
        }
        if (!*cursor) {
            break;
        }
        len = tts_next_chunk_len(cursor, max_chunk);
        memcpy(chunk, cursor, len);
        chunk[len] = '\0';
        cursor += len;

        const int64_t t0 = esp_timer_get_time();

        if (gemini) {
            err = tts_stream_gemini(chunk, track, rate, channels ? channels : 1);
            ESP_LOGI(TAG, "TTS chunk (%u bytes) streamed in %d ms", (unsigned)len,
                     (int)((esp_timer_get_time() - t0) / 1000));
            if (err != ESP_OK) {
                break;
            }
            continue;
        }
        err = tts_download(chunk, path);
        if (err != ESP_OK) {
            break;
        }
        if (s_abort) {
            break;
        }
        err = tts_play_file(path);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "playback failed: %s", esp_err_to_name(err));
            break;
        }
    }
    if (track) {
        audio_mixer_close_track(track);
    }
    xSemaphoreGive(s_lock);
    free(clean);
    return err;
}
