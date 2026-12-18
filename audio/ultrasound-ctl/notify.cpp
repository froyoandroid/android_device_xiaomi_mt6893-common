/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Replacement for the stock libnotifyaudiohal.so (MIUI V14.0.6.0.TKPMIXM vendor/lib64, SONAME
 * libnotifyaudiohal@7.0.so, HIDL android.hardware.audio@7.0 IPrimaryDevice::setParameters), for the
 * stock Elliptic sensor sub-HAL sensors.elliptic@2.0.so on the lyriq AIDL audio HAL (no HIDL audio
 * service, no ultrasound controller in the HAL).
 *
 * Same two exported C symbols and contracts as the stock library (Ghidra 12.2, stock dynsym):
 *   int elliptic_notify_audio_hal(const char *kv)  stock 0x2014: "key=value" -> 0 applied, 1 failed
 *   int elliptic_ultrasound_supported(void)        stock 0x2688: mov w0, #1; ret
 * The request is forwarded to the ultrasound-ctl daemon (init socket), which owns tinyalsa.
 */
#define LOG_TAG "libnotifyaudiohal"

#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <cutils/sockets.h>
#include <log/log.h>

#include "ultrasound_ctl_protocol.h"

static void set_timeouts(int fd) {
    struct timeval tv;

    tv.tv_sec = ULTRASOUND_CTL_TIMEOUT_MS / 1000;
    tv.tv_usec = (ULTRASOUND_CTL_TIMEOUT_MS % 1000) * 1000;
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
}

extern "C" __attribute__((visibility("default"))) int elliptic_notify_audio_hal(const char *kv) {
    const char *eq;
    size_t len;
    int fd;
    int32_t status = ULTRASOUND_CTL_FAIL;
    ssize_t n;

    /* stock: split at the first '=', key must not be empty ("Invalid input string: %s") */
    if (kv == nullptr) {
        ALOGE("Invalid input string: (null)");
        return ULTRASOUND_CTL_FAIL;
    }
    len = strnlen(kv, ULTRASOUND_CTL_MAX_MSG + 1);
    eq = strchr(kv, '=');
    if (eq == nullptr || eq == kv || len > ULTRASOUND_CTL_MAX_MSG) {
        ALOGE("Invalid input string: %s", kv);
        return ULTRASOUND_CTL_FAIL;
    }
    ALOGD("setting value: %s", kv);

    fd = socket_local_client(ULTRASOUND_CTL_SOCKET, ANDROID_SOCKET_NAMESPACE_RESERVED, SOCK_SEQPACKET);
    if (fd < 0) {
        ALOGE("connect %s failed: %s", ULTRASOUND_CTL_SOCKET, strerror(errno));
        return ULTRASOUND_CTL_FAIL;
    }
    set_timeouts(fd);

    n = TEMP_FAILURE_RETRY(send(fd, kv, len, 0));
    if (n != (ssize_t)len) {
        ALOGE("send failed: %s", n < 0 ? strerror(errno) : "short write");
        close(fd);
        return ULTRASOUND_CTL_FAIL;
    }
    n = TEMP_FAILURE_RETRY(recv(fd, &status, sizeof(status), 0));
    close(fd);
    if (n != (ssize_t)sizeof(status)) {
        ALOGE("no reply for %s: %s", kv, n < 0 ? strerror(errno) : "short read");
        return ULTRASOUND_CTL_FAIL;
    }
    if (status != ULTRASOUND_CTL_OK) {
        ALOGE("setParameters failed: %s", kv);
        return ULTRASOUND_CTL_FAIL;
    }
    ALOGD("successfully set value: %s", kv);
    return ULTRASOUND_CTL_OK;
}

extern "C" __attribute__((visibility("default"))) int elliptic_ultrasound_supported(void) {
    /* stock 0x2688 returns 1 unconditionally */
    return 1;
}
