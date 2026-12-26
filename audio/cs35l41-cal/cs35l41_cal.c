/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * cs35l41-cal: apply the chopin factory speaker calibration to the two CS35L41
 * Halo DSPs (bottom amp @0x40, no name prefix; top amp @0x42, "RCV" prefix).
 *
 *
 * Stock MIUI (audio.primary.mt6893.so audio_extn_cirrus_boot_thread) reads
 * /mnt/vendor/persist/audio/cs35l41_cal.bin as two little-endian int32 values,
 * left (bottom) then right (top), accepts 7000..11888 and otherwise uses 8392;
 * the stock kernel (wm_halo_apply_calibration) then writes CAL_R, CAL_STATUS = 1
 * and CAL_CHECKSUM = CAL_R + 1 into the Protection firmware at every DSP power-up.
 *
 * The kernel carries the stock Xiaomi CS35L41 driver, so do what the stock
 * HAL did: write the value to "DSP Set CAL_Z" (wm_adsp_cal_controls, one per
 * amp, prefixed by the component name_prefix: "RCV DSP Set CAL_Z"). The driver
 * keeps it and wm_halo_apply_calibration writes CAL_R, CAL_STATUS and
 * CAL_CHECKSUM from it at every DSP power-up, so one write per boot is
 * enough.
 *
 * No re-calibration: the factory file is only read.
 *
 * The amp gain is set here too. The stock audio_device.xml preload sets
 * "AMP PCM Gain" 17 (bottom) and "RCV AMP PCM Gain" 16 (top), but on
 * this build both read back 0 (0.5 dB, the AMP_GAIN_CTRL reset value) once the
 * amps are up, which leaves the speakers about 17 dB quiet. The value sticks
 * once written after the controls exist (it survives DSP power-up and firmware
 * reloads), so write it with the calibration.
 */

#define LOG_TAG "cs35l41-cal"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <log/log.h>
#include <tinyalsa/asoundlib.h>

/* Factory file written by MIUI spkcal / the stock HAL (stock init.mt6893.rc spkcal copy block). */
#define CAL_FILE "/mnt/vendor/persist/audio/cs35l41_cal.bin"

/*
 * Stock audio.primary.mt6893.so audio_extn_cirrus_boot_thread: a value is valid when
 * (cal - 7000U) <= 0x1318, else 0x20c8 (8392, about 6.0 ohm) is used
 * (4.19 wm_adsp.c CAL_R_DEFAULT 8392), per amp.
 */
#define CAL_R_MIN 7000
#define CAL_R_MAX 11888
#define CAL_R_DEFAULT 8392

/*
 * Bounded wait for the controls: they exist once both amps probed and the sound
 * card registered, which can be after this service starts. Not a hardware
 * value: a userspace timeout.
 */
#define POLL_INTERVAL_MS 250
#define POLL_TIMEOUT_MS 30000

/* ALSA allows card indexes 0..31 (SNDRV_CARDS); the card holding the controls is found by name. */
#define MAX_CARDS 32

#define CTL_NAME_MAX 64

struct amp {
    const char *label;  /* log only */
    const char *prefix; /* component name_prefix + " ", "" for none (chopin-audio.dtsi) */
    int32_t cal_r;
    int gain; /* "AMP PCM Gain", same as the audio_device.xml preload */
};

static void sleep_ms(unsigned int ms) {
    struct timespec ts = {
            .tv_sec = ms / 1000,
            .tv_nsec = (long)(ms % 1000) * 1000000L,
    };

    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {
    }
}

static int32_t le32_at(const uint8_t *p) {
    return (int32_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
                     ((uint32_t)p[3] << 24));
}

static int cal_valid(int32_t v) {
    return v >= CAL_R_MIN && v <= CAL_R_MAX;
}

/* Fill amps[0] (left/bottom) and amps[1] (right/top); out-of-range or missing values use the default. */
static void read_cal_file(struct amp *amps) {
    uint8_t buf[8];
    size_t got = 0;
    int fd;

    amps[0].cal_r = CAL_R_DEFAULT;
    amps[1].cal_r = CAL_R_DEFAULT;

    fd = open(CAL_FILE, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        ALOGW("%s: open failed (%s), using %d for both amps", CAL_FILE, strerror(errno),
              CAL_R_DEFAULT);
        return;
    }

    while (got < sizeof(buf)) {
        ssize_t n = read(fd, buf + got, sizeof(buf) - got);

        if (n < 0) {
            if (errno == EINTR)
                continue;
            ALOGW("%s: read failed (%s)", CAL_FILE, strerror(errno));
            break;
        }
        if (n == 0)
            break;
        got += (size_t)n;
    }
    close(fd);

    for (int i = 0; i < 2; i++) {
        size_t need = (size_t)(i + 1) * 4;
        int32_t v;

        if (got < need) {
            ALOGW("%s: %zu bytes, too short for the %s amp, using %d", CAL_FILE, got,
                  amps[i].label, CAL_R_DEFAULT);
            continue;
        }
        v = le32_at(buf + i * 4);
        if (!cal_valid(v)) {
            ALOGW("%s: %s amp value %d outside %d..%d, using %d", CAL_FILE, amps[i].label, v,
                  CAL_R_MIN, CAL_R_MAX, CAL_R_DEFAULT);
            continue;
        }
        amps[i].cal_r = v;
    }
}

static void cal_z_name(char *out, size_t len, const struct amp *a) {
    snprintf(out, len, "%sDSP Set CAL_Z", a->prefix);
}

/* 1 when the CAL_Z control of both amps exists on this mixer. */
static int mixer_has_all(struct mixer *mixer, const struct amp *amps) {
    char name[CTL_NAME_MAX];

    for (int i = 0; i < 2; i++) {
        cal_z_name(name, sizeof(name), &amps[i]);
        if (!mixer_get_ctl_by_name(mixer, name))
            return 0;
    }
    return 1;
}

/* tinyalsa reads the control list once in mixer_open(), so every poll opens the cards again. */
static struct mixer *open_mixer_with_controls(const struct amp *amps) {
    for (unsigned int card = 0; card < MAX_CARDS; card++) {
        struct mixer *mixer = mixer_open(card);

        if (!mixer)
            continue;
        if (mixer_has_all(mixer, amps)) {
            ALOGI("controls found on card %u (%s)", card, mixer_get_name(mixer));
            return mixer;
        }
        mixer_close(mixer);
    }
    return NULL;
}

static int apply_amp(struct mixer *mixer, const struct amp *a) {
    char name[CTL_NAME_MAX];
    struct mixer_ctl *ctl;
    int ret;

    cal_z_name(name, sizeof(name), a);
    ctl = mixer_get_ctl_by_name(mixer, name);
    if (!ctl) {
        ALOGE("%s: control missing", name);
        return -ENOENT;
    }

    ret = mixer_ctl_set_value(ctl, 0, a->cal_r);
    if (ret < 0) {
        ALOGE("%s = %d: write failed (%d, %s)", name, a->cal_r, ret, strerror(errno));
        return ret;
    }

    ALOGI("%s amp: %s %d", a->label, name, mixer_ctl_get_value(ctl, 0));
    return 0;
}

static int set_gain(struct mixer *mixer, const struct amp *a) {
    char name[CTL_NAME_MAX];
    struct mixer_ctl *ctl;
    int ret;

    snprintf(name, sizeof(name), "%sAMP PCM Gain", a->prefix);
    ctl = mixer_get_ctl_by_name(mixer, name);
    if (!ctl) {
        ALOGE("%s: control missing", name);
        return -ENOENT;
    }

    ret = mixer_ctl_set_value(ctl, 0, a->gain);
    if (ret < 0) {
        ALOGE("%s = %d: write failed (%d, %s)", name, a->gain, ret, strerror(errno));
        return ret;
    }

    ALOGI("%s amp: %s %d", a->label, name, mixer_ctl_get_value(ctl, 0));
    return 0;
}

/*
 * Keep both DSPs booted between streams. audio_device.xml sets the preload
 * switches, but like the gain they do not stick on this build, so every stream
 * after a standby powers the DSPs up from scratch and downloads the firmware
 * again (about 1.4 s for both amps, which delays every sound after a pause).
 * Setting the switch loads the firmware once and keeps it booted.
 *
 * The firmware is picked by "DSP1 Firmware", which the xml sets to Protection
 * but which also does not stick: left at its default (MBC/VSS) the preload
 * requests cs35l41-dsp1-mbc-vss.wmfw, which is not shipped, the DSP never
 * starts and the speakers stay silent. Select Protection first; the driver
 * only accepts the change while the DSP is not booted.
 */
static void set_preload(const struct amp *amps) {
    for (unsigned int card = 0; card < MAX_CARDS; card++) {
        struct mixer *mixer = mixer_open(card);
        int found = 0;

        if (!mixer)
            continue;
        for (int i = 0; i < 2; i++) {
            char name[CTL_NAME_MAX];
            struct mixer_ctl *ctl;

            snprintf(name, sizeof(name), "%sDSP1 Firmware", amps[i].prefix);
            ctl = mixer_get_ctl_by_name(mixer, name);
            if (ctl && mixer_ctl_set_enum_by_string(ctl, "Protection") < 0)
                ALOGE("%s = Protection: write failed (%s)", name, strerror(errno));

            snprintf(name, sizeof(name), "%sDSP1 Preload Switch", amps[i].prefix);
            ctl = mixer_get_ctl_by_name(mixer, name);
            if (!ctl)
                continue;
            found = 1;
            if (mixer_ctl_set_value(ctl, 0, 1) < 0)
                ALOGE("%s = 1: write failed (%s)", name, strerror(errno));
            else
                ALOGI("%s amp: %s %d", amps[i].label, name, mixer_ctl_get_value(ctl, 0));
        }
        mixer_close(mixer);
        if (found)
            return;
    }
    ALOGE("DSP1 Preload Switch controls not found");
}

int main(void) {
    struct amp amps[2] = {
            {.label = "left (bottom, @0x40)", .prefix = "", .gain = 20},
            {.label = "right (top, @0x42)", .prefix = "RCV ", .gain = 20},
    };
    struct mixer *mixer = NULL;
    unsigned int waited = 0;
    int ret = 0;

    read_cal_file(amps);
    set_preload(amps);

    for (;;) {
        mixer = open_mixer_with_controls(amps);
        if (mixer || waited >= POLL_TIMEOUT_MS)
            break;
        sleep_ms(POLL_INTERVAL_MS);
        waited += POLL_INTERVAL_MS;
    }

    if (!mixer) {
        ALOGE("CS35L41 CAL_Z controls not found after %u ms, calibration not applied",
              waited);
        return 1;
    }

    for (int i = 0; i < 2; i++) {
        if (apply_amp(mixer, &amps[i]) < 0)
            ret = 1;
        if (set_gain(mixer, &amps[i]) < 0)
            ret = 1;
    }

    mixer_close(mixer);
    return ret;
}
