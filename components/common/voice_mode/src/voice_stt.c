/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "voice_private.h"

#define STT_URL              "https://api.groq.com/openai/v1/audio/transcriptions"
/* Full v3 is more accurate on Russian and noisy MEMS mic input; turbo is the faster fallback
 * used when the primary model is rate limited or fails. */
#define STT_MODEL            "whisper-large-v3"
#define STT_FALLBACK_MODEL   "whisper-large-v3-turbo"
#define STT_BOUNDARY         "----espclawvoiceboundary7f3a"
#define STT_TIMEOUT_MS       30000
#define STT_TX_BUFFER        2048
#define STT_RX_BUFFER        1024
#define STT_WAV_HEADER_BYTES 44
#define STT_HEAD_MAX         640
#define STT_AUTH_MAX         160
#define STT_WRITE_CHUNK      4096

static const char *TAG = "voice_stt";

static void stt_put_le32(uint8_t *p, uint32_t v)
{
    p[0] = v & 0xff;
    p[1] = (v >> 8) & 0xff;
    p[2] = (v >> 16) & 0xff;
    p[3] = (v >> 24) & 0xff;
}

static void stt_fill_wav_header(uint8_t *h, uint32_t pcm_bytes)
{
    const uint32_t byte_rate = VOICE_SAMPLE_RATE_HZ * VOICE_CHANNELS * VOICE_BITS / 8;

    memcpy(h, "RIFF", 4);
    stt_put_le32(h + 4, 36 + pcm_bytes);
    memcpy(h + 8, "WAVEfmt ", 8);
    stt_put_le32(h + 16, 16);
    h[20] = 1;  /* PCM */
    h[21] = 0;
    h[22] = VOICE_CHANNELS;
    h[23] = 0;
    stt_put_le32(h + 24, VOICE_SAMPLE_RATE_HZ);
    stt_put_le32(h + 28, byte_rate);
    h[32] = VOICE_CHANNELS * VOICE_BITS / 8;
    h[33] = 0;
    h[34] = VOICE_BITS;
    h[35] = 0;
    memcpy(h + 36, "data", 4);
    stt_put_le32(h + 40, pcm_bytes);
}

static esp_err_t stt_write_all(esp_http_client_handle_t client, const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;

    while (len > 0) {
        size_t chunk = len > STT_WRITE_CHUNK ? STT_WRITE_CHUNK : len;
        int written = esp_http_client_write(client, (const char *)p, (int)chunk);

        if (written <= 0) {
            return ESP_FAIL;
        }
        p += written;
        len -= (size_t)written;
    }
    return ESP_OK;
}

static void stt_trim(char *text)
{
    size_t len = strlen(text);
    size_t start = 0;

    while (len > 0 && (text[len - 1] == '\n' || text[len - 1] == '\r' || text[len - 1] == ' ')) {
        text[--len] = '\0';
    }
    while (text[start] == '\n' || text[start] == '\r' || text[start] == ' ') {
        start++;
    }
    if (start > 0) {
        memmove(text, text + start, len - start + 1);
    }
}

static esp_err_t stt_request(const char *api_key, const char *model, const int16_t *pcm,
                             size_t samples, char *out, size_t out_size)
{
    esp_http_client_handle_t client = NULL;
    char *head = NULL;
    char auth[STT_AUTH_MAX];
    uint8_t wav[STT_WAV_HEADER_BYTES];
    static const char tail[] = "\r\n--" STT_BOUNDARY "--\r\n";
    const size_t tail_len = sizeof(tail) - 1;
    const size_t pcm_bytes = samples * sizeof(int16_t);
    int head_len;
    int64_t content_len;
    int status;
    int got = 0;
    esp_err_t err = ESP_FAIL;

    if (!api_key || !api_key[0] || !pcm || samples == 0 || !out || out_size < 2) {
        return ESP_ERR_INVALID_ARG;
    }
    out[0] = '\0';

    head = malloc(STT_HEAD_MAX);
    if (!head) {
        return ESP_ERR_NO_MEM;
    }
    head_len = snprintf(head, STT_HEAD_MAX,
                        "--" STT_BOUNDARY "\r\nContent-Disposition: form-data; name=\"model\"\r\n\r\n%s\r\n"
                        "--" STT_BOUNDARY "\r\nContent-Disposition: form-data; name=\"language\"\r\n\r\n" VOICE_LANGUAGE "\r\n"
                        "--" STT_BOUNDARY "\r\nContent-Disposition: form-data; name=\"response_format\"\r\n\r\ntext\r\n"
                        "--" STT_BOUNDARY "\r\nContent-Disposition: form-data; name=\"file\"; filename=\"voice.wav\"\r\n"
                        "Content-Type: audio/wav\r\n\r\n",
                        model);
    if (head_len <= 0 || head_len >= STT_HEAD_MAX) {
        free(head);
        return ESP_ERR_INVALID_SIZE;
    }
    stt_fill_wav_header(wav, (uint32_t)pcm_bytes);
    content_len = (int64_t)head_len + STT_WAV_HEADER_BYTES + (int64_t)pcm_bytes + (int64_t)tail_len;

    esp_http_client_config_t cfg = {
        .url = STT_URL,
        .method = HTTP_METHOD_POST,
        .timeout_ms = STT_TIMEOUT_MS,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = STT_RX_BUFFER,
        .buffer_size_tx = STT_TX_BUFFER,
    };
    client = esp_http_client_init(&cfg);
    if (!client) {
        free(head);
        return ESP_ERR_NO_MEM;
    }
    snprintf(auth, sizeof(auth), "Bearer %s", api_key);
    esp_http_client_set_header(client, "Authorization", auth);
    esp_http_client_set_header(client, "Content-Type", "multipart/form-data; boundary=" STT_BOUNDARY);

    err = esp_http_client_open(client, (int)content_len);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "open failed: %s", esp_err_to_name(err));
        goto done;
    }
    if (stt_write_all(client, head, (size_t)head_len) != ESP_OK ||
            stt_write_all(client, wav, sizeof(wav)) != ESP_OK ||
            stt_write_all(client, pcm, pcm_bytes) != ESP_OK ||
            stt_write_all(client, tail, tail_len) != ESP_OK) {
        ESP_LOGE(TAG, "upload failed");
        err = ESP_FAIL;
        goto done;
    }
    if (esp_http_client_fetch_headers(client) < 0) {
        ESP_LOGE(TAG, "no response headers");
        err = ESP_FAIL;
        goto done;
    }
    status = esp_http_client_get_status_code(client);
    while (got < (int)out_size - 1) {
        int n = esp_http_client_read(client, out + got, (int)out_size - 1 - got);

        if (n <= 0) {
            break;
        }
        got += n;
    }
    out[got] = '\0';
    if (status != 200) {
        ESP_LOGE(TAG, "Groq STT (%s) HTTP %d: %.160s", model, status, out);
        out[0] = '\0';
        err = ESP_FAIL;
        goto done;
    }
    stt_trim(out);
    err = ESP_OK;

done:
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    free(head);
    return err;
}

esp_err_t voice_stt_transcribe(const char *api_key, const int16_t *pcm, size_t samples,
                               char *out, size_t out_size)
{
    esp_err_t err = stt_request(api_key, STT_MODEL, pcm, samples, out, out_size);

    if (err == ESP_OK || err == ESP_ERR_INVALID_ARG) {
        return err;
    }
    ESP_LOGW(TAG, "%s failed (%s), retrying with %s", STT_MODEL, esp_err_to_name(err), STT_FALLBACK_MODEL);
    return stt_request(api_key, STT_FALLBACK_MODEL, pcm, samples, out, out_size);
}
