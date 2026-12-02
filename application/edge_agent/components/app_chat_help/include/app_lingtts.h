/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

typedef int (*app_lingtts_read_fn)(void *ctx, void *buffer, size_t length);

void app_lingtts_init(void);
bool app_lingtts_available(void);
unsigned app_lingtts_voice(void);
esp_err_t app_lingtts_download(unsigned voice);
esp_err_t app_lingtts_download_status(void);
esp_err_t app_lingtts_install(unsigned voice, size_t size, app_lingtts_read_fn read, void *ctx);
esp_err_t app_lingtts_remove(void);
esp_err_t app_lingtts_speak(const char *text, char **result);
