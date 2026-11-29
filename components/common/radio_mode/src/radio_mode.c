/* SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 * SPDX-License-Identifier: Apache-2.0 */
#include "radio_mode.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio_hub.h"
#include "audio_mixer.h"
#include "audio_playback.h"
#include "button_gpio.h"
#include "claw_paths.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "iot_button.h"

#define RADIO_STATION_FILE "radio/station.url"
#define RADIO_URL_MAX 512
#define RADIO_TASK_STACK 6144
#define RADIO_TASK_PRIORITY 4
#define RADIO_MIXER_WRITE_MAX 4096

typedef enum { RADIO_TOGGLE, RADIO_EXIT } radio_command_t;

struct radio_mode_t {
    button_handle_t button;
    QueueHandle_t commands;
    SemaphoreHandle_t exited;
    TaskHandle_t task;
    audio_mixer_track_handle_t track;
    audio_playback_handle_t player;
};

static const char *TAG = "radio_mode";

static esp_err_t read_station_from(claw_path_root_t root, char *url, size_t size)
{
    char path[128];
    FILE *file;
    size_t length;

    if (claw_paths_join(root, RADIO_STATION_FILE, path, sizeof(path)) != ESP_OK) {
        return ESP_ERR_INVALID_SIZE;
    }
    file = fopen(path, "r");
    if (!file) {
        return ESP_ERR_NOT_FOUND;
    }
    if (!fgets(url, size, file)) {
        fclose(file);
        return ESP_FAIL;
    }
    if (!strchr(url, '\n') && !feof(file)) {
        fclose(file);
        return ESP_ERR_INVALID_SIZE;
    }
    fclose(file);
    length = strcspn(url, "\r\n");
    url[length] = '\0';
    if ((strncmp(url, "http://", 7) != 0 &&
         strncmp(url, "https://", 8) != 0) ||
        strpbrk(url, " \t") != NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

static esp_err_t read_station(char *url, size_t size)
{
    esp_err_t err = read_station_from(CLAW_PATH_DATA, url, size);
    if (err == ESP_ERR_NOT_FOUND) {
        err = read_station_from(CLAW_PATH_SYSTEM, url, size);
    }
    return err;
}

static esp_err_t write_pcm(const void *data, size_t bytes, void *ctx)
{
    radio_mode_handle_t radio = ctx;
    const uint8_t *cursor = data;
    while (bytes > 0) {
        size_t chunk = bytes > RADIO_MIXER_WRITE_MAX ? RADIO_MIXER_WRITE_MAX : bytes;
        size_t written = audio_mixer_track_write(radio->track, cursor, chunk);
        if (written == 0) {
            return ESP_FAIL;
        }
        cursor += written;
        bytes -= written;
    }
    return ESP_OK;
}

static void stop_radio(radio_mode_handle_t radio)
{
    if (radio->player) {
        audio_playback_delete(radio->player);
        radio->player = NULL;
    }
    if (radio->track) {
        audio_mixer_close_track(radio->track);
        radio->track = NULL;
    }
}

static esp_err_t start_radio(radio_mode_handle_t radio)
{
    char url[RADIO_URL_MAX];
    audio_mixer_handle_t mixer = NULL;
    uint32_t rate = 0;
    uint8_t channels = 0;
    uint8_t bits = 0;
    esp_err_t err = read_station(url, sizeof(url));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "No valid station URL in DATA or SYSTEM %s: %s",
                 RADIO_STATION_FILE, esp_err_to_name(err));
        return err;
    }
    err = audio_hub_get_mixer(&mixer);
    if (err == ESP_OK) {
        err = audio_mixer_open_track(mixer, AUDIO_MIXER_TRACK_APP,
                                     "radio_mode", &radio->track);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Open radio output failed: %s", esp_err_to_name(err));
        return err;
    }
    err = audio_mixer_track_info(radio->track, &rate, &channels, &bits);
    if (err == ESP_OK) {
        const audio_playback_config_t config = {
            .output_format = { .sample_rate = rate, .channels = channels, .bits = bits },
            .write = write_pcm,
            .write_ctx = radio,
        };
        err = audio_playback_create(&config, &radio->player);
    }
    if (err == ESP_OK) {
        err = audio_playback_play(radio->player, url, 0, false);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Start radio failed: %s", esp_err_to_name(err));
        stop_radio(radio);
        return err;
    }
    ESP_LOGI(TAG, "Playing %s", url);
    return ESP_OK;
}

static void radio_button_cb(void *button, void *user_ctx)
{
    radio_mode_handle_t radio = user_ctx;
    const radio_command_t command = RADIO_TOGGLE;
    (void)button;
    (void)xQueueSend(radio->commands, &command, 0);
}

static void radio_task(void *arg)
{
    radio_mode_handle_t radio = arg;
    radio_command_t command;
    for (;;) {
        if (xQueueReceive(radio->commands, &command, pdMS_TO_TICKS(1000)) == pdTRUE) {
            if (command == RADIO_EXIT) {
                break;
            }
            if (radio->player) {
                stop_radio(radio);
                ESP_LOGI(TAG, "Stopped");
            } else {
                (void)start_radio(radio);
            }
        } else if (radio->player) {
            audio_playback_status_t status;
            if (audio_playback_get_status(radio->player, &status) == ESP_OK &&
                (status.state == AUDIO_PLAYER_ERROR ||
                 status.state == AUDIO_PLAYER_FINISHED ||
                 status.state == AUDIO_PLAYER_STOPPED)) {
                ESP_LOGW(TAG, "Stream ended: %s", audio_playback_state_name(status.state));
                stop_radio(radio);
            }
        }
    }
    stop_radio(radio);
    xSemaphoreGive(radio->exited);
    vTaskDelete(NULL);
}

esp_err_t radio_mode_create(const radio_mode_config_t *config,
                            radio_mode_handle_t *ret_handle)
{
    radio_mode_handle_t radio;
    button_config_t button_config = {0};
    button_gpio_config_t gpio_config = {0};
    esp_err_t err;

    if (!config || !ret_handle || config->button_gpio < 0 || config->button_gpio > 48) {
        return ESP_ERR_INVALID_ARG;
    }
    *ret_handle = NULL;
    radio = calloc(1, sizeof(*radio));
    if (!radio) {
        return ESP_ERR_NO_MEM;
    }
    radio->commands = xQueueCreate(4, sizeof(radio_command_t));
    radio->exited = xSemaphoreCreateBinary();
    if (!radio->commands || !radio->exited) {
        radio_mode_delete(radio);
        return ESP_ERR_NO_MEM;
    }
    button_config.long_press_time = 1500;
    gpio_config.gpio_num = config->button_gpio;
    gpio_config.active_level = 0;
    err = iot_button_new_gpio_device(&button_config, &gpio_config, &radio->button);
    if (err == ESP_OK) {
        err = iot_button_register_cb(radio->button, BUTTON_SINGLE_CLICK, NULL,
                                     radio_button_cb, radio);
    }
    if (err != ESP_OK ||
        xTaskCreate(radio_task, "radio_mode", RADIO_TASK_STACK,
                    radio, RADIO_TASK_PRIORITY, &radio->task) != pdPASS) {
        radio_mode_delete(radio);
        return err != ESP_OK ? err : ESP_ERR_NO_MEM;
    }
    *ret_handle = radio;
    ESP_LOGI(TAG, "Radio button on GPIO%d", config->button_gpio);
    return ESP_OK;
}

void radio_mode_delete(radio_mode_handle_t radio)
{
    if (!radio) {
        return;
    }
    if (radio->button) {
        iot_button_delete(radio->button);
    }
    if (radio->task) {
        const radio_command_t command = RADIO_EXIT;
        (void)xQueueSend(radio->commands, &command, portMAX_DELAY);
        (void)xSemaphoreTake(radio->exited, portMAX_DELAY);
    }
    if (radio->exited) {
        vSemaphoreDelete(radio->exited);
    }
    if (radio->commands) {
        vQueueDelete(radio->commands);
    }
    free(radio);
}
