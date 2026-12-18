/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Wire protocol between libnotifyaudiohal.so (inside the sensors Multi-HAL, hal_sensors_default) and the
 * ultrasound-ctl daemon (vendor_ultrasound_ctl).
 *
 * The sensors HAL may not open /dev/snd (system/sepolicy private/hal_audio.te neverallow for every HAL
 * server except audio/omx), so the tinyalsa work runs in the daemon. One SOCK_SEQPACKET connection per
 * request on the init-created socket: the client sends the stock "key=value" string (no NUL needed,
 * at most ULTRASOUND_CTL_MAX_MSG bytes), the daemon answers one int32_t: 0 = applied, 1 = failed
 * (the stock elliptic_notify_audio_hal return values).
 */
#pragma once

#define ULTRASOUND_CTL_SOCKET "vendor_ultrasound_ctl"
#define ULTRASOUND_CTL_MAX_MSG 256
#define ULTRASOUND_CTL_TIMEOUT_MS 2000
#define ULTRASOUND_CTL_OK 0
#define ULTRASOUND_CTL_FAIL 1
