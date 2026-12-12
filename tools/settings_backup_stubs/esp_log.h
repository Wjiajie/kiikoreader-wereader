/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
/* Keep arguments type-checked and referenced, without printing in tests. */
#include <stdio.h>
#define ESP_LOGW(tag, ...) do { if (0) { (void)(tag); fprintf(stderr, __VA_ARGS__); } } while (0)
#define ESP_LOGE(...) ((void)0)
#define ESP_LOGI(...) ((void)0)
