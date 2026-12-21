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
 * On the GKI kernel the upstream wm_adsp exposes the firmware
 * coefficients as ALSA byte controls named "<dsp> <fw> <alg> <coeff>"
 * (wm_adsp.c wm_adsp_control_add, wmfw v3 = "DSP1 Protection cd CAL_R"),
 * prefixed by the component name_prefix ("RCV DSP1 Protection cd CAL_R",
 * soc-core.c snd_soc_cnew "%s %s"). cs_dsp keeps the written value in the
 * control cache and writes it to the DSP on every power-up and run
 * (cs_dsp_coeff_sync_controls), so one write per boot after the first
 * firmware load (the audio_device.xml preload) is enough.
 *
 * Values are 4-byte big-endian words: the controls are plain BYTES controls
 * (len 4 <= ADSP_MAX_STD_CTRL_SIZE, no TLV), wm_coeff_put copies the bytes to
 * the cache and cs_dsp_coeff_write_ctrl_raw does regmap_raw_write with the
 * cs35l41 regmap (val_format_endian = REGMAP_ENDIAN_BIG, cs35l41-lib.c).
 *
 * No re-calibration: the factory file is only read.
 *
 * The amp gain is set here too. The stock audio_device.xml preload sets
 * "Analog PCM Volume" 17 (bottom) and "RCV Analog PCM Volume" 16 (top), but on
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
#define CAL_STATUS_CALIBRATED 1

/*
 * Bounded wait for the controls: wm_adsp creates them from a workqueue after the
 * first Protection firmware load (the HAL preload), so they appear some time after
 * the audio HAL is running. Not a hardware value: a userspace timeout.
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
    int gain; /* "Analog PCM Volume", stock audio_device.xml preload value */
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

static void ctl_name(char *out, size_t len, const struct amp *a, const char *coeff) {
    snprintf(out, len, "%sDSP1 Protection cd %s", a->prefix, coeff);
}

static struct mixer_ctl *find_byte_ctl(struct mixer *mixer, const char *name) {
    struct mixer_ctl *ctl = mixer_get_ctl_by_name(mixer, name);

    if (!ctl)
        return NULL;
    if (mixer_ctl_get_type(ctl) != MIXER_CTL_TYPE_BYTE || mixer_ctl_get_num_values(ctl) != 4) {
        ALOGE("%s: unexpected type %d / %u bytes", name, (int)mixer_ctl_get_type(ctl),
              mixer_ctl_get_num_values(ctl));
        return NULL;
    }
    return ctl;
}

/* 1 when every control of both amps exists on this mixer with the expected shape. */
static int mixer_has_all(struct mixer *mixer, const struct amp *amps) {
    static const char *const coeffs[] = {"CAL_R", "CAL_STATUS", "CAL_CHECKSUM"};
    char name[CTL_NAME_MAX];

    for (int i = 0; i < 2; i++) {
        for (size_t c = 0; c < sizeof(coeffs) / sizeof(coeffs[0]); c++) {
            ctl_name(name, sizeof(name), &amps[i], coeffs[c]);
            if (!find_byte_ctl(mixer, name))
                return 0;
        }
    }
    return 1;
}

/*
 * The controls are added after the HAL opened its mixer and tinyalsa reads the
 * control list once in mixer_open(), so every poll opens the cards again.
 */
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

static int write_word(struct mixer *mixer, const struct amp *a, const char *coeff,
                      int32_t value) {
    char name[CTL_NAME_MAX];
    uint8_t be[4], rb[4];
    struct mixer_ctl *ctl;
    uint32_t u = (uint32_t)value;
    int ret;

    ctl_name(name, sizeof(name), a, coeff);
    ctl = find_byte_ctl(mixer, name);
    if (!ctl) {
        ALOGE("%s: control missing", name);
        return -ENOENT;
    }

    be[0] = (uint8_t)(u >> 24);
    be[1] = (uint8_t)(u >> 16);
    be[2] = (uint8_t)(u >> 8);
    be[3] = (uint8_t)u;

    ret = mixer_ctl_set_array(ctl, be, sizeof(be));
    if (ret < 0) {
        ALOGE("%s = %d: write failed (%d, %s)", name, value, ret, strerror(errno));
        return ret;
    }

    /* Read back: the control cache, or the DSP word when the DSP is running. */
    ret = mixer_ctl_get_array(ctl, rb, sizeof(rb));
    if (ret < 0) {
        ALOGW("%s: read back failed (%d)", name, ret);
        return 0;
    }
    if (memcmp(be, rb, sizeof(be)))
        ALOGW("%s: read back %02x%02x%02x%02x, wrote %d", name, rb[0], rb[1], rb[2], rb[3],
              value);
    return 0;
}

static int apply_amp(struct mixer *mixer, const struct amp *a) {
    int ret;

    /* Order as in stock wm_halo_apply_calibration: CAL_R, CAL_STATUS, CAL_CHECKSUM. */
    ret = write_word(mixer, a, "CAL_R", a->cal_r);
    if (ret < 0)
        return ret;
    ret = write_word(mixer, a, "CAL_STATUS", CAL_STATUS_CALIBRATED);
    if (ret < 0)
        return ret;
    ret = write_word(mixer, a, "CAL_CHECKSUM", a->cal_r + 1);
    if (ret < 0)
        return ret;

    ALOGI("%s amp: CAL_R %d, CAL_STATUS %d, CAL_CHECKSUM %d", a->label, a->cal_r,
          CAL_STATUS_CALIBRATED, a->cal_r + 1);
    return 0;
}

static int set_gain(struct mixer *mixer, const struct amp *a) {
    char name[CTL_NAME_MAX];
    struct mixer_ctl *ctl;
    int ret;

    snprintf(name, sizeof(name), "%sAnalog PCM Volume", a->prefix);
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
 * Setting the switch loads the firmware once and keeps it booted; that first
 * load also adds the Protection controls polled for below.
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
            {.label = "left (bottom, @0x40)", .prefix = "", .gain = 17},
            {.label = "right (top, @0x42)", .prefix = "RCV ", .gain = 16},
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
        ALOGE("CS35L41 Protection controls not found after %u ms, calibration not applied",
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
