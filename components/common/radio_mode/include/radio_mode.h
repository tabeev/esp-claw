/* SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 * SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include "esp_err.h"

typedef struct radio_mode_t *radio_mode_handle_t;

typedef struct {
    int button_gpio;  /* Active-low play/stop button. */
} radio_mode_config_t;

esp_err_t radio_mode_create(const radio_mode_config_t *config,
                            radio_mode_handle_t *ret_handle);
void radio_mode_delete(radio_mode_handle_t handle);
