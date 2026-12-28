/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* MTK_VOW_ENABLE through the audio HAL; 0 on success */
int vow_hal_set(bool on);

#ifdef __cplusplus
}
#endif
