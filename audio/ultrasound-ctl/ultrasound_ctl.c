/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * ultrasound-ctl: vendor tinyalsa controller for the SCP ultrasound engine + Elliptic proximity on chopin
 * (POCO X3 GT) with the GKI kernel and the lyriq AIDL audio HAL, which has no ultrasound controller.
 *
 * It replaces the stock MIUI audio HAL's UltrasoundOutOfCallManager / AudioALSAUltrasoundOutOfCallController
 * (vendor/lib64/hw/audio.primary.mt6893.so, decoded with Ghidra 12.2; addresses below are Ghidra addresses =
 * ELF vaddr + 0x100000). Requests come from libnotifyaudiohal.so (sensor Multi-HAL) over the init socket
 * ULTRASOUND_CTL_SOCKET as the stock "key=value" strings.
 *
 * No hardcoded values: control names, values, PCM names/configs and the route policy come from
 * /vendor/etc/ultrasound_ctl.xml (stock literals, each with its Ghidra address there), mixer paths and the card
 * name from /vendor/etc/audio_device.xml, timings from /vendor/etc/audio_param/Ultrasound_AudioParam.xml.
 * The only literal here is the path of ultrasound_ctl.xml itself (argv[1] overrides it).
 *
 * Route ownership: the lyriq AIDL HAL owns every codec route (receiver_output, mics). With
 * route_policy "hal" this daemon never writes those controls: it runs the engine only while the HAL's
 * earpiece route is up (in-call proximity, the stock in-call behaviour) and stops when it drops.
 * With "own" it also applies route_output/own_input itself, the way the stock controller's
 * startForceUseReceiver/startInputDevice (startInternal 0x24a5c0) take a reference on them, but only
 * while no HAL stream is open on the card. Each control is given back to the value it had before,
 * and only while it still holds the value written here; a HAL stream that starts meanwhile takes the
 * route over (earpiece) or gets it back (speaker playback, capture) before the engine goes on.
 */
#define LOG_TAG "ultrasound-ctl"

#include "vow_hal.h"

#include <cutils/properties.h>

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <cutils/sockets.h>
#include <expat.h>
#include <log/log.h>
#include <sound/asound.h>
#include <tinyalsa/asoundlib.h>

#include "ultrasound_ctl_protocol.h"

#define DEFAULT_CONFIG "/vendor/etc/ultrasound_ctl.xml"
#define MAX_ITEMS 128
#define MAX_KCTL 32
#define NAME_LEN 128
#define WAIT_EVENT_MS 1000
#define RECOVER_RETRY_MS 5000

/* ------------------------------------------------------------------ config tables */

struct kv {
    char key[NAME_LEN];
    char val[NAME_LEN];
};

struct kctl_set {
    char name[NAME_LEN];
    char value[NAME_LEN];
};

struct mixer_path {
    char name[NAME_LEN];
    bool turnon;               /* value="turnon" (true) or "turnoff" (false) */
    int n;
    struct kctl_set k[MAX_KCTL];
};

static struct kv g_cfg[MAX_ITEMS];
static int g_ncfg;
static struct kv g_aparam[MAX_ITEMS];      /* Ultrasound_AudioParam.xml: param_id -> unit values */
static int g_naparam;
static struct mixer_path g_paths[MAX_ITEMS];
static int g_npaths;
static char g_card_name[NAME_LEN];

static const char *cfg(const char *key) {
    for (int i = 0; i < g_ncfg; i++)
        if (!strcmp(g_cfg[i].key, key))
            return g_cfg[i].val;
    return NULL;
}

static bool cfg_long(const char *key, long *out) {
    const char *v = cfg(key);
    char *end;

    if (!v || !*v)
        return false;
    errno = 0;
    *out = strtol(v, &end, 0);
    if (errno || *end)
        return false;
    return true;
}

static bool cfg_ulong(const char *key, unsigned long *out) {
    const char *v = cfg(key);
    char *end;

    if (!v || !*v)
        return false;
    errno = 0;
    *out = strtoul(v, &end, 0);
    if (errno || *end)
        return false;
    return true;
}

static void kv_add(struct kv *t, int *n, const char *k, const char *v) {
    if (*n >= MAX_ITEMS || !k || !v)
        return;
    snprintf(t[*n].key, NAME_LEN, "%s", k);
    snprintf(t[*n].val, NAME_LEN, "%s", v);
    (*n)++;
}

static const char *attr(const XML_Char **a, const char *name) {
    for (int i = 0; a[i]; i += 2)
        if (!strcmp(a[i], name))
            return a[i + 1];
    return NULL;
}

static bool parse_file(const char *path, XML_StartElementHandler start, XML_EndElementHandler end) {
    FILE *f = fopen(path, "re");
    XML_Parser p;
    char buf[4096];
    bool ok = true;
    size_t n;

    if (!f) {
        ALOGE("cannot open %s: %s", path, strerror(errno));
        return false;
    }
    p = XML_ParserCreate(NULL);
    if (!p) {
        fclose(f);
        return false;
    }
    XML_SetElementHandler(p, start, end);
    do {
        n = fread(buf, 1, sizeof(buf), f);
        if (XML_Parse(p, buf, (int)n, n == 0) == XML_STATUS_ERROR) {
            ALOGE("%s:%lu: %s", path, (unsigned long)XML_GetCurrentLineNumber(p),
                  XML_ErrorString(XML_GetErrorCode(p)));
            ok = false;
            break;
        }
    } while (n > 0);
    XML_ParserFree(p);
    fclose(f);
    return ok;
}

/* ultrasound_ctl.xml: <param name= value=/> */
static void cfg_start(void *ud, const XML_Char *el, const XML_Char **a) {
    (void)ud;
    if (!strcmp(el, "param"))
        kv_add(g_cfg, &g_ncfg, attr(a, "name"), attr(a, "value"));
}

static void no_end(void *ud, const XML_Char *el) {
    (void)ud;
    (void)el;
}

/* audio_device.xml: <card name=/>, <path name= value=turnon|turnoff> <kctl name= value=/> </path> */
static struct mixer_path *g_cur_path;

/*
 * audio_device.xml carries a few hundred paths and the ultrasound ones sit at
 * the end, so keep only the paths this config names instead of the first
 * MAX_ITEMS.
 */
static bool path_wanted(const char *name) {
    static const char *const keys[] = {
        "usecase", "usecase_speaker", "path_playback", "path_playback_2in1",
        "path_capture", "route_output", "route_block", "own_input",
    };

    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        const char *v = cfg(keys[i]);

        if (v && !strcmp(v, name))
            return true;
    }
    return false;
}

static void ad_start(void *ud, const XML_Char *el, const XML_Char **a) {
    const char *n, *v;

    (void)ud;
    if (!strcmp(el, "card")) {
        n = attr(a, "name");
        if (n)
            snprintf(g_card_name, sizeof(g_card_name), "%s", n);
    } else if (!strcmp(el, "path")) {
        n = attr(a, "name");
        v = attr(a, "value");
        g_cur_path = NULL;
        if (n && v && g_npaths < MAX_ITEMS && path_wanted(n) &&
            (!strcmp(v, "turnon") || !strcmp(v, "turnoff"))) {
            g_cur_path = &g_paths[g_npaths++];
            snprintf(g_cur_path->name, NAME_LEN, "%s", n);
            g_cur_path->turnon = !strcmp(v, "turnon");
            g_cur_path->n = 0;
        }
    } else if (!strcmp(el, "kctl") && g_cur_path) {
        n = attr(a, "name");
        v = attr(a, "value");
        if (n && v && g_cur_path->n < MAX_KCTL) {
            snprintf(g_cur_path->k[g_cur_path->n].name, NAME_LEN, "%s", n);
            snprintf(g_cur_path->k[g_cur_path->n].value, NAME_LEN, "%s", v);
            g_cur_path->n++;
        }
    }
}

static void ad_end(void *ud, const XML_Char *el) {
    (void)ud;
    if (!strcmp(el, "path"))
        g_cur_path = NULL;
}

/* Ultrasound_AudioParam.xml: <ParamTree><Param path= param_id=/></ParamTree>,
 * <ParamUnit param_id=><Param name= value=/></ParamUnit>. Store "path:<p>" -> id and "<id>:<name>" -> value. */
static char g_unit_id[NAME_LEN];
static bool g_in_tree;

static void ap_start(void *ud, const XML_Char *el, const XML_Char **a) {
    char key[NAME_LEN];
    const char *n, *v;

    (void)ud;
    if (!strcmp(el, "ParamTree")) {
        g_in_tree = true;
    } else if (!strcmp(el, "ParamUnit")) {
        v = attr(a, "param_id");
        snprintf(g_unit_id, sizeof(g_unit_id), "%s", v ? v : "");
    } else if (!strcmp(el, "Param")) {
        if (g_in_tree) {
            n = attr(a, "path");
            v = attr(a, "param_id");
            if (n && v) {
                snprintf(key, sizeof(key), "path:%s", n);
                kv_add(g_aparam, &g_naparam, key, v);
            }
        } else if (g_unit_id[0]) {
            n = attr(a, "name");
            v = attr(a, "value");
            if (n && v) {
                snprintf(key, sizeof(key), "%s:%s", g_unit_id, n);
                kv_add(g_aparam, &g_naparam, key, v);
            }
        }
    }
}

static void ap_end(void *ud, const XML_Char *el) {
    (void)ud;
    if (!strcmp(el, "ParamTree"))
        g_in_tree = false;
    else if (!strcmp(el, "ParamUnit"))
        g_unit_id[0] = '\0';
}

static const char *aparam_lookup(const char *key) {
    for (int i = 0; i < g_naparam; i++)
        if (!strcmp(g_aparam[i].key, key))
            return g_aparam[i].val;
    return NULL;
}

/* timing/2in1 values of the configured ParamTree path; -1 when absent */
static long aparam(const char *name) {
    char key[NAME_LEN];
    const char *p = cfg("audio_param_path");
    const char *id, *v;

    if (!p)
        return -1;
    snprintf(key, sizeof(key), "path:%s", p);
    id = aparam_lookup(key);
    if (!id)
        return -1;
    snprintf(key, sizeof(key), "%s:%s", id, name);
    v = aparam_lookup(key);
    return v ? strtol(v, NULL, 0) : -1;
}

static const struct mixer_path *find_path(const char *name, bool turnon) {
    if (!name)
        return NULL;
    for (int i = 0; i < g_npaths; i++)
        if (g_paths[i].turnon == turnon && !strcmp(g_paths[i].name, name))
            return &g_paths[i];
    return NULL;
}

/* ------------------------------------------------------------------ ALSA lookup by name */

/* /proc/asound/cards: " 0 [mt6885mt6359p  ]: mt6885-mt6359p - mt6885-mt6359p" */
static int find_card(const char *name) {
    FILE *f = fopen("/proc/asound/cards", "re");
    char line[256], id[NAME_LEN];
    int num, found = -1, count = 0, last = -1;

    if (!f)
        return -1;
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, " %d [%127[^] ]", &num, id) != 2)
            continue;
        count++;
        last = num;
        if (name && name[0] && (!strcmp(id, name) || strstr(line, name))) {
            found = num;
            break;
        }
    }
    fclose(f);
    if (found < 0 && count == 1)
        found = last;   /* single card: audio_device.xml names the stock card id, accept the only one */
    return found;
}

/* /proc/asound/pcm: "00-07: Playback_7 (*) :  : playback 1"; match the first token of the id */
static int find_pcm(int card, const char *name) {
    FILE *f = fopen("/proc/asound/pcm", "re");
    char line[256], tok[NAME_LEN];
    int c, d, found = -1;

    if (!f || !name)
        return f ? (fclose(f), -1) : -1;
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "%d-%d: %127s", &c, &d, tok) != 3)
            continue;
        if (c == card && !strcmp(tok, name)) {
            found = d;
            break;
        }
    }
    fclose(f);
    return found;
}

/* ------------------------------------------------------------------ mixer helpers */

static struct mixer *g_mixer;      /* writes (server thread, under g_lock) */
static struct mixer *g_evmixer;    /* event subscription (watch thread) */
static int g_card = -1;
static int g_ctl_fd = -1;          /* PCM_INFO queries (stream use by the HAL) */

static int set_ctl_int(const char *name, long value) {
    struct mixer_ctl *ctl;
    int ret;

    if (!name)
        return -EINVAL;
    ctl = mixer_get_ctl_by_name(g_mixer, name);
    if (!ctl) {
        ALOGE("ctrl %s not support", name);
        return -ENOENT;
    }
    ret = mixer_ctl_set_value(ctl, 0, (int)value);
    ALOGD("ctrl %s value 0x%lx ret %d", name, value, ret);
    return ret;
}

static int set_ctl_str(struct mixer *m, const char *name, const char *value) {
    struct mixer_ctl *ctl = name && value ? mixer_get_ctl_by_name(m, name) : NULL;
    unsigned int n;
    int ret = 0;

    if (!ctl) {
        ALOGE("ctrl %s not support", name ? name : "(null)");
        return -ENOENT;
    }
    if (mixer_ctl_get_type(ctl) == MIXER_CTL_TYPE_ENUM)
        return mixer_ctl_set_enum_by_string(ctl, value);
    n = mixer_ctl_get_num_values(ctl);
    for (unsigned int i = 0; i < n && ret == 0; i++)
        ret = mixer_ctl_set_value(ctl, i, atoi(value));
    return ret;
}

static bool ctl_equals(struct mixer *m, const char *name, const char *value) {
    struct mixer_ctl *ctl = name && value ? mixer_get_ctl_by_name(m, name) : NULL;
    const char *s;

    if (!ctl)
        return false;
    if (mixer_ctl_get_type(ctl) == MIXER_CTL_TYPE_ENUM) {
        s = mixer_ctl_get_enum_string(ctl, mixer_ctl_get_value(ctl, 0));
        return s && !strcmp(s, value);
    }
    return mixer_ctl_get_value(ctl, 0) == atoi(value);
}

/* current value as audio_device.xml writes it: enum string or the first integer */
static bool ctl_read(struct mixer *m, const char *name, char *out, size_t len) {
    struct mixer_ctl *ctl = name ? mixer_get_ctl_by_name(m, name) : NULL;
    const char *s;

    if (!ctl)
        return false;
    if (mixer_ctl_get_type(ctl) == MIXER_CTL_TYPE_ENUM) {
        s = mixer_ctl_get_enum_string(ctl, mixer_ctl_get_value(ctl, 0));
        if (!s)
            return false;
        snprintf(out, len, "%s", s);
    } else {
        snprintf(out, len, "%d", mixer_ctl_get_value(ctl, 0));
    }
    return true;
}

/* audio_device.xml ApplyDeviceTurnon/TurnoffSequenceByName equivalent */
static void apply_path(const char *name, bool turnon) {
    const struct mixer_path *p = find_path(name, turnon);

    if (!p) {
        ALOGW("path %s %s not in audio_device.xml", name ? name : "(null)", turnon ? "turnon" : "turnoff");
        return;
    }
    for (int i = 0; i < p->n; i++)
        set_ctl_str(g_mixer, p->k[i].name, p->k[i].value);
}

/* true when every kctl of <name> turnon reads back its turnon value */
static bool path_is_up(struct mixer *m, const char *name) {
    const struct mixer_path *p = find_path(name, true);

    if (!p || p->n == 0)
        return false;
    for (int i = 0; i < p->n; i++)
        if (!ctl_equals(m, p->k[i].name, p->k[i].value))
            return false;
    return true;
}

/* ------------------------------------------------------------------ HAL streams */

#define HAL_PLAYBACK 1
#define HAL_CAPTURE 2

static int g_own_dev[3] = {-1, -1, -1};   /* pcm_capture, pcm_playback, pcm_ultra */
#define MAX_IGNORE_DEV 4
static int g_ignore_dev[MAX_IGNORE_DEV] = {-1, -1, -1, -1};   /* pcm_ignore */
static unsigned int g_dac_ctls[MAX_ITEMS];
static int g_ndac;
static int g_last_busy = -1;

static const char *playback_path(void);

static void find_own_pcms(void) {
    static const char *const keys[] = {"pcm_capture", "pcm_playback", "pcm_ultra"};

    const char *ignore = cfg("pcm_ignore");
    char list[NAME_LEN * MAX_IGNORE_DEV], *save = NULL, *tok;
    int n = 0;

    for (int i = 0; i < 3; i++)
        g_own_dev[i] = find_pcm(g_card, cfg(keys[i]));
    if (!ignore)
        return;
    snprintf(list, sizeof(list), "%s", ignore);
    for (tok = strtok_r(list, " ,", &save); tok && n < MAX_IGNORE_DEV; tok = strtok_r(NULL, " ,", &save))
        g_ignore_dev[n++] = find_pcm(g_card, tok);
}

static bool pcm_ignored(int dev) {
    for (int i = 0; i < MAX_IGNORE_DEV; i++)
        if (g_ignore_dev[i] >= 0 && g_ignore_dev[i] == dev)
            return true;
    return false;
}

/*
 * Every other switch into the sinks of the ultrasound playback path ("ADDA_DL_CH1 DL7_CH1" ->
 * "ADDA_DL_CH1 *"): when one is on, the HAL plays through the same DAC (earpiece, voice call).
 */
static void find_dac_ctls(void) {
    const struct mixer_path *p = find_path(playback_path(), true);
    unsigned int n = mixer_get_num_ctls(g_mixer);

    g_ndac = 0;
    for (unsigned int i = 0; p && i < n && g_ndac < MAX_ITEMS; i++) {
        const char *name = mixer_ctl_get_name(mixer_get_ctl(g_mixer, i));
        bool ours = false, sink = false;

        if (!name)
            continue;
        for (int k = 0; k < p->n; k++) {
            size_t len = strcspn(p->k[k].name, " ");

            if (!strcmp(name, p->k[k].name))
                ours = true;
            else if (p->k[k].name[len] == ' ' && !strncmp(name, p->k[k].name, len + 1))
                sink = true;
        }
        if (sink && !ours)
            g_dac_ctls[g_ndac++] = i;
    }
    ALOGI("%d HAL switches share the ultrasound playback sink", g_ndac);
}

static bool hal_uses_dac(void) {
    for (int i = 0; i < g_ndac; i++)
        if (mixer_ctl_get_value(mixer_get_ctl(g_mixer, g_dac_ctls[i]), 0) > 0)
            return true;
    return false;
}

/*
 * PCMs held open by anyone but this daemon (HAL streams, voice call hostless links, BT CVSD):
 * HAL_PLAYBACK / HAL_CAPTURE bits. The stock controller knows the HAL's routing from inside the HAL
 * (calUsndOnOffState 0x2483a4: routing, phone call, wired headset); outside it, an open substream
 * is the HAL using the card.
 */
static int hal_busy(void) {
    int dev = -1, busy = 0;

    if (g_ctl_fd < 0)
        return 0;
    while (ioctl(g_ctl_fd, SNDRV_CTL_IOCTL_PCM_NEXT_DEVICE, &dev) == 0 && dev >= 0) {
        if (dev == g_own_dev[0] || dev == g_own_dev[1] || dev == g_own_dev[2] || pcm_ignored(dev))
            continue;
        for (int s = SNDRV_PCM_STREAM_PLAYBACK; s <= SNDRV_PCM_STREAM_CAPTURE; s++) {
            struct snd_pcm_info info;

            memset(&info, 0, sizeof(info));
            info.device = (unsigned int)dev;
            info.stream = s;
            if (ioctl(g_ctl_fd, SNDRV_CTL_IOCTL_PCM_INFO, &info) == 0 &&
                info.subdevices_avail < info.subdevices_count)
                busy |= s == SNDRV_PCM_STREAM_PLAYBACK ? HAL_PLAYBACK : HAL_CAPTURE;
        }
    }
    if (busy != g_last_busy) {
        ALOGI("HAL streams:%s%s%s", busy & HAL_PLAYBACK ? " playback" : "",
              busy & HAL_CAPTURE ? " capture" : "", busy ? "" : " none");
        g_last_busy = busy;
    }
    return busy;
}

/* ------------------------------------------------------------------ own route (route_policy own) */

struct owned_ctl {
    char name[NAME_LEN];
    char ours[NAME_LEN];       /* value written here */
    char saved[NAME_LEN];      /* value before it */
    bool input;                /* own_input (mic) control, else route_output */
    bool held;                 /* written here and not given back yet */
    unsigned int round;
};

static struct owned_ctl g_own[MAX_KCTL * 2];
static int g_nown;
static unsigned int g_own_round;
static bool g_own_route_applied;

static struct owned_ctl *own_find(const char *name) {
    for (int i = 0; i < g_nown; i++)
        if (!strcmp(g_own[i].name, name))
            return &g_own[i];
    if (g_nown >= (int)(sizeof(g_own) / sizeof(g_own[0])))
        return NULL;
    memset(&g_own[g_nown], 0, sizeof(g_own[0]));
    snprintf(g_own[g_nown].name, NAME_LEN, "%s", name);
    return &g_own[g_nown++];
}

static bool own_held(void) {
    for (int i = 0; i < g_nown; i++)
        if (g_own[i].held)
            return true;
    return false;
}

/* turnon of route_output + own_input, remembering what each control held before */
static void own_apply(void) {
    const char *names[2] = {cfg("route_output"), cfg("own_input")};

    g_own_round++;
    for (int j = 0; j < 2; j++) {
        const struct mixer_path *p = find_path(names[j], true);

        if (!p) {
            ALOGW("path %s turnon not in audio_device.xml", names[j] ? names[j] : "(null)");
            continue;
        }
        for (int i = 0; i < p->n; i++) {
            struct owned_ctl *o = own_find(p->k[i].name);
            char cur[NAME_LEN];

            if (!o || o->round == g_own_round || !ctl_read(g_mixer, o->name, cur, sizeof(cur)))
                continue;
            /* a control still held from the last time keeps the value from before that */
            if (!o->held || strcmp(cur, o->ours))
                snprintf(o->saved, NAME_LEN, "%s", cur);
            snprintf(o->ours, NAME_LEN, "%s", p->k[i].value);
            o->input = j == 1;
            o->held = true;
            o->round = g_own_round;
            set_ctl_str(g_mixer, o->name, o->ours);
        }
    }
    g_own_route_applied = true;
}

/*
 * Give the own route back. A control the HAL has changed since is left alone. With the HAL playing
 * through the DAC (earpiece, voice call) the receiver route is the HAL's now and stays as it is; mic
 * controls wait while a HAL capture runs and are given back once it ends (usnd_update).
 */
static void own_release(int busy, bool dac) {
    for (int i = 0; i < g_nown; i++) {
        struct owned_ctl *o = &g_own[i];

        if (!o->held)
            continue;
        if (!ctl_equals(g_mixer, o->name, o->ours) || (!o->input && dac)) {
            o->held = false;
            continue;
        }
        if (o->input && (busy & HAL_CAPTURE))
            continue;
        if (strcmp(o->saved, o->ours))
            set_ctl_str(g_mixer, o->name, o->saved);
        o->held = false;
    }
    g_own_route_applied = false;
}

/* ------------------------------------------------------------------ state machine (stock mUsndState) */

enum usnd_state { USND_CLOSED = 0, USND_OPENED = 1, USND_STARTED = 2, USND_STOPPED = 3 };

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static enum usnd_state g_state = USND_CLOSED;
static int g_enabled;                  /* HandleUsecaseRequest reference: 0/1 (one usecase) */
static struct pcm *g_pcm_cap, *g_pcm_pb, *g_pcm_ultra;
static bool g_recover;                 /* engine lost to an SCP reset: reopen it */
static struct timespec g_recover_at;
static struct timespec g_mute_at;      /* muteUsndAsyncRequest(true) deadline, tv_sec 0 = none */
static struct timespec g_start_at;     /* delayStartUsndAsyncRequest deadline, tv_sec 0 = none */
static long g_rampdown_ms, g_delay_start_ms, g_mute_ms, g_two_in_one;

static void deadline_in(struct timespec *t, long ms) {
    clock_gettime(CLOCK_MONOTONIC, t);
    t->tv_sec += ms / 1000;
    t->tv_nsec += (ms % 1000) * 1000000L;
    if (t->tv_nsec >= 1000000000L) {
        t->tv_sec++;
        t->tv_nsec -= 1000000000L;
    }
    if (t->tv_sec == 0)
        t->tv_sec = 1;
}

static bool deadline_passed(const struct timespec *t) {
    struct timespec now;

    if (t->tv_sec == 0)
        return false;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec > t->tv_sec || (now.tv_sec == t->tv_sec && now.tv_nsec >= t->tv_nsec);
}

/* ms until t (>= 0), or cap when t is unset */
static int ms_until(const struct timespec *t, int cap) {
    struct timespec now;
    long long ms;

    if (t->tv_sec == 0)
        return cap;
    clock_gettime(CLOCK_MONOTONIC, &now);
    ms = (long long)(t->tv_sec - now.tv_sec) * 1000 + (t->tv_nsec - now.tv_nsec) / 1000000;
    if (ms < 0)
        return 0;
    return ms < cap ? (int)ms : cap;
}

static void wake_lock(bool on) {
    const char *name = cfg("wake_lock");
    int fd;

    if (!name || !*name)
        return;
    fd = open(on ? "/sys/power/wake_lock" : "/sys/power/wake_unlock", O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        ALOGW("wake_lock %d: %s", on, strerror(errno));
        return;
    }
    if (write(fd, name, strlen(name)) < 0)
        ALOGW("wake_lock write: %s", strerror(errno));
    close(fd);
}

static bool route_policy_own(void) {
    const char *p = cfg("route_policy");

    return p && !strcmp(p, "own");
}

/*
 * calUsndOnOffState (0x2483a4) for a controller outside the HAL: never with the headphone route up
 * (stock: no wired headset/headphone); run on the HAL's earpiece route when it is up, else on the
 * own route, which is only taken while no HAL stream is open. Stock waits the same way for the HAL's
 * output routing (waitingOutOn, beforeOutputDeviceRouting 0x2478a8) and never runs its speaker usecase
 * here: setEngineMode (0x24a808) picks Mode 951 only when 2in1_speaker != 0 (Common: 0).
 *
 * BT and USB: stock stops the engine when one connects (updateDeviceConnectionState 0x24851c) and
 * starts it again after delay_start_duration (SCO) or on the next update (USB); it does not keep it
 * off while they are used. Their streams do not reach this card except BT CVSD and voice call links,
 * which are HAL streams here.
 */
static bool route_ok(int busy) {
    if (path_is_up(g_mixer, cfg("route_block")))
        return false;
    if (g_own_route_applied)
        return true;
    if (path_is_up(g_mixer, cfg("route_output")))
        return true;
    return route_policy_own() && !busy;
}

static struct pcm *open_pcm(const char *name_key, const char *flags_key, unsigned int channels,
                            unsigned int rate, unsigned int period_size) {
    unsigned long flags, stop_thr, count;
    struct pcm_config c;
    struct pcm *pcm;
    int dev = find_pcm(g_card, cfg(name_key));

    if (dev < 0 || !cfg_ulong(flags_key, &flags) || !cfg_ulong("pcm_period_count", &count) ||
        !cfg_ulong("pcm_stop_threshold", &stop_thr)) {
        ALOGE("pcm %s: not found / config missing", cfg(name_key) ? cfg(name_key) : name_key);
        return NULL;
    }
    memset(&c, 0, sizeof(c));
    c.channels = channels;
    c.rate = rate;
    c.period_size = period_size;
    c.period_count = (unsigned int)count;
    c.format = PCM_FORMAT_S16_LE;      /* format_in/format_out 0 = HAL_FORMAT_S16_LE (checked in load) */
    c.start_threshold = 0;
    c.stop_threshold = (unsigned int)stop_thr;
    pcm = pcm_open((unsigned int)g_card, (unsigned int)dev, (unsigned int)flags, &c);
    if (!pcm || !pcm_is_ready(pcm)) {
        ALOGE("pcm_open %s (%d) failed: %s", cfg(name_key), dev, pcm ? pcm_get_error(pcm) : "nomem");
        if (pcm)
            pcm_close(pcm);
        return NULL;
    }
    if (pcm_prepare(pcm) || pcm_start(pcm)) {
        ALOGE("pcm %s prepare/start failed: %s", cfg(name_key), pcm_get_error(pcm));
        pcm_close(pcm);
        return NULL;
    }
    return pcm;
}

static void close_pcm(struct pcm **p) {
    if (*p) {
        pcm_stop(*p);
        pcm_close(*p);
        *p = NULL;
    }
}

static const char *playback_path(void) {
    /* stopInternal 0x24ac34: PLAYBACK7_TO_I2S3 only with a smart-PA 2-in-1 speaker (2in1_speaker == 2) */
    return g_two_in_one == 2 ? cfg("path_playback_2in1") : cfg("path_playback");
}

/* startInternal (0x249f0c); called with g_lock held, state OPENED or STOPPED */
static void usnd_start(void) {
    long rate_in, rate_out, ch_in, period_ms, pb_ch, pb_period, v;

    if (!cfg_long("rate_in", &rate_in) || !cfg_long("rate_out", &rate_out) || !cfg_long("channels_in", &ch_in) ||
        !cfg_long("period_ms", &period_ms) || !cfg_long("pcm_playback_channels", &pb_ch) ||
        !cfg_long("pcm_playback_period_size", &pb_period))
        return;
    g_state = USND_STARTED;
    if (route_policy_own() && !g_own_route_applied && !path_is_up(g_mixer, cfg("route_output")))
        own_apply();
    apply_path(playback_path(), true);
    apply_path(cfg("path_capture"), true);
    g_pcm_cap = open_pcm("pcm_capture", "pcm_capture_flags", (unsigned int)ch_in, (unsigned int)rate_in,
                         (unsigned int)(period_ms * rate_in / 1000));
    g_pcm_pb = open_pcm("pcm_playback", "pcm_playback_flags", (unsigned int)pb_ch, (unsigned int)rate_out,
                        (unsigned int)pb_period);
    set_ctl_int(cfg("ctl_suspend"), 1);
    /* setEngineMode (0x24a808), earpiece branch: turnoff both usecase paths, turnon the earpiece one */
    apply_path(cfg("usecase"), false);
    apply_path(cfg("usecase_speaker"), false);
    apply_path(g_two_in_one == 2 ? cfg("usecase_speaker") : cfg("usecase"), true);
    if (cfg_long("custom_setting_1_builtin_mic", &v))
        set_ctl_int(cfg("ctl_custom_setting_1"), v);
    deadline_in(&g_mute_at, g_mute_ms > 0 ? g_mute_ms : 0);
    g_pcm_ultra = open_pcm("pcm_ultra", "pcm_ultra_flags", (unsigned int)ch_in, (unsigned int)rate_in,
                           (unsigned int)(period_ms * rate_in / 1000));
    if (g_pcm_ultra && cfg_long("engine_start", &v) && set_ctl_int(cfg("ctl_engine_state"), v) != 0) {
        ALOGE("engine start refused, reopening it");
        g_recover = true;
    }
    ALOGI("started (ultra pcm %s)", g_pcm_ultra ? "running" : "failed");
}

/* stopInternal (0x24a8b4); g_lock held */
static void usnd_stop(bool rampdown, bool suspend) {
    long v;

    if (g_state != USND_STARTED)
        return;
    g_state = USND_STOPPED;
    g_mute_at.tv_sec = 0;
    g_start_at.tv_sec = 0;
    if (rampdown) {
        set_ctl_str(g_mixer, cfg("ctl_rampdown"), "1");
        if (g_rampdown_ms > 0)
            usleep((useconds_t)g_rampdown_ms * 1000);
    }
    if (suspend)
        set_ctl_int(cfg("ctl_suspend"), 1);
    set_ctl_str(g_mixer, cfg("ctl_rampdown"), "0");
    if (cfg_long("engine_stop", &v))
        set_ctl_int(cfg("ctl_engine_state"), v);
    close_pcm(&g_pcm_ultra);
    close_pcm(&g_pcm_cap);
    close_pcm(&g_pcm_pb);
    apply_path(playback_path(), false);
    apply_path(cfg("path_capture"), false);
    if (g_own_route_applied) {
        int busy = hal_busy();

        own_release(busy, busy && hal_uses_dac());
    }
    ALOGI("stopped");
}

/*
 * Stock open() turns VOW off through the HAL while the usecase is open and closeInternal() turns it
 * back on (setForceDisableVoiceWakeUpForUsnd), since the capture shares the PMIC mic path and pads
 * with VOW. Do the same, and only while a keyword model is loaded: with no model the HAL keeps VOW
 * off anyway, and turning it on at close would start it with nothing to listen for.
 */
static bool g_vow_paused;

/* Set while VOW is paused, so an instance that was killed meanwhile gets turned back on at the next start */
#define VOW_PAUSED_PROP "vendor.ultrasound_ctl.vow_paused"

static bool vow_model_loaded(void) {
    char buf[16] = {0};
    int fd = open("/sys/class/misc/vow/vow_ModelLoaded", O_RDONLY | O_CLOEXEC);
    ssize_t n;

    if (fd < 0)
        return false;
    n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    return n > 0 && strtol(buf, NULL, 10) > 0;
}

static void vow_pause(void) {
    if (g_vow_paused || !vow_model_loaded())
        return;
    property_set(VOW_PAUSED_PROP, "1");
    if (vow_hal_set(false) == 0)
        g_vow_paused = true;
    else
        property_set(VOW_PAUSED_PROP, "0");
}

static void vow_resume(void) {
    if (!g_vow_paused)
        return;
    g_vow_paused = false;
    /* keep the property when the HAL does not answer, so the next start tries again */
    if (vow_model_loaded() && vow_hal_set(true) != 0)
        return;
    property_set(VOW_PAUSED_PROP, "0");
}

/* open (0x248d8c); g_lock held, state CLOSED */
static int usnd_open(void) {
    long v[9], on;
    uint32_t pc[9];
    struct mixer_ctl *ctl;
    static const char *const keys[9] = {"rate_in", "rate_out", "channels_in", "channels_out", "format_in",
                                        "format_out", "period_ms", "pcm_playback_period_size",
                                        "target_out_channel"};

    for (int i = 0; i < 9; i++)
        if (!cfg_long(keys[i], &v[i]))
            return -EINVAL;
    apply_path(cfg("usecase"), true);
    set_ctl_int(cfg("ctl_rx_port"), 1);
    /* struct ultra_param_config (mtk-base-scp-ultra.h): rate_in, rate_out, channel_in, channel_out,
     * format_in, format_out, period_in_size = period_ms * rate_in / 1000, period_out_size, target_out_channel */
    pc[0] = (uint32_t)v[0];
    pc[1] = (uint32_t)v[1];
    pc[2] = (uint32_t)v[2];
    pc[3] = (uint32_t)v[3];
    pc[4] = (uint32_t)v[4];
    pc[5] = (uint32_t)v[5];
    pc[6] = (uint32_t)(v[6] * v[0] / 1000);
    pc[7] = (uint32_t)v[7];
    pc[8] = (uint32_t)v[8];
    ctl = mixer_get_ctl_by_name(g_mixer, cfg("ctl_param_config"));
    if (!ctl || mixer_ctl_set_array(ctl, pc, sizeof(pc)) != 0) {
        ALOGE("mtk_scp_ultra_param_config not support");
        set_ctl_int(cfg("ctl_rx_port"), 0);
        apply_path(cfg("usecase"), false);
        return -EIO;
    }
    if (!cfg_long("engine_on", &on) || set_ctl_int(cfg("ctl_engine_state"), on) != 0) {
        ALOGE("set usnd on fail");
        set_ctl_int(cfg("ctl_rx_port"), 0);
        apply_path(cfg("usecase"), false);
        return -EIO;
    }
    vow_pause();
    g_state = USND_OPENED;
    return 0;
}

/* closeInternal (0x24afbc); g_lock held */
static void usnd_close(void) {
    long off;

    if (g_state == USND_CLOSED)
        return;
    if (g_state == USND_STARTED)
        usnd_stop(true, false);
    g_state = USND_CLOSED;
    set_ctl_int(cfg("ctl_rx_port"), 0);
    apply_path(cfg("usecase"), false);
    apply_path(cfg("usecase_speaker"), false);
    if (cfg_long("engine_off", &off))
        set_ctl_int(cfg("ctl_engine_state"), off);
    vow_resume();
}

/*
 * Stock doRecovery (0x24b418) on startup and stop: suspend and rampdown off, Rx Port 0 (hub sensor
 * off), engine_recovery (the kernel stops a started engine, then sends OFF), the ultrasound paths off.
 * Leaves nothing running behind a previous instance that died. g_lock held or single-threaded.
 */
static void usnd_force_off(void) {
    long v;

    set_ctl_int(cfg("ctl_suspend"), 0);
    set_ctl_str(g_mixer, cfg("ctl_rampdown"), "0");
    set_ctl_int(cfg("ctl_rx_port"), 0);
    if (cfg_long("engine_recovery", &v))
        set_ctl_int(cfg("ctl_engine_state"), v);
    apply_path(playback_path(), false);
    apply_path(cfg("path_capture"), false);
    apply_path(cfg("usecase"), false);
    apply_path(cfg("usecase_speaker"), false);
}

/*
 * SCP reset: the kernel stops the memifs, then refuses every engine state but ON until the engine
 * is opened again, and reports engine_recovery as its state. Close and open it again, as the stock
 * HAL does after doRecovery. g_lock held.
 */
static void usnd_recover(void) {
    g_recover = false;
    if (g_state == USND_CLOSED || !g_enabled)
        return;
    ALOGW("engine lost (SCP reset), reopening");
    usnd_close();
    if (usnd_open() != 0) {
        g_recover = true;
        deadline_in(&g_recover_at, RECOVER_RETRY_MS);
        return;
    }
    g_recover_at.tv_sec = 0;
}

static bool engine_lost(void) {
    struct mixer_ctl *ctl = mixer_get_ctl_by_name(g_mixer, cfg("ctl_engine_state"));
    long rec;

    return ctl && cfg_long("engine_recovery", &rec) && mixer_ctl_get_value(ctl, 0) == rec;
}

/* updateUltrasoundStateInternal (0x248abc) with the route rule of route_ok(); g_lock held */
static void usnd_update(bool from_route_change) {
    int busy = hal_busy();
    bool want;

    if (g_own_route_applied && busy) {
        if (hal_uses_dac()) {
            ALOGI("HAL took the earpiece route");
            own_release(busy, true);
        } else if (g_state == USND_STARTED) {
            ALOGI("HAL stream started, giving the route back");
            usnd_stop(true, true);
        } else {
            own_release(busy, false);
        }
    }
    if (!g_own_route_applied && !busy && own_held())
        own_release(0, false);
    want = g_state != USND_CLOSED && route_ok(busy);

    if (want && g_state != USND_STARTED) {
        if (!from_route_change || g_delay_start_ms <= 0) {
            usnd_start();
        } else if (g_start_at.tv_sec == 0) {
            deadline_in(&g_start_at, g_delay_start_ms);   /* delayStartUsndThread */
        }
    } else if (!want) {
        g_start_at.tv_sec = 0;
        if (g_state == USND_STARTED)
            usnd_stop(true, true);                       /* routing stop: rampdown + suspend */
    }
}

/* ------------------------------------------------------------------ requests */

/* AudioALSAHardware::setParameters subset (0x2b98e0): only "ultrasound-proximity" is acted on (GetUsecaseInfo
 * 0x245674: value 1 enable, 0 disable, other values ignored); HandleUsecaseRequest (0x2451ec) refcount. Every
 * other key (ultrasound_enable, -calibration, -presence, ...) was ignored by the stock HAL: status OK. */
static int handle(char *msg) {
    char *eq = strchr(msg, '=');
    const char *usecase = cfg("usecase");
    char *end;
    long val;
    int ret = ULTRASOUND_CTL_OK;

    if (!eq || eq == msg)
        return ULTRASOUND_CTL_FAIL;
    *eq = '\0';
    if (!usecase || strcmp(msg, usecase)) {
        ALOGD("ignored key %s", msg);
        return ULTRASOUND_CTL_OK;
    }
    errno = 0;
    val = strtol(eq + 1, &end, 10);
    if (errno || *end || (val != 0 && val != 1))
        return ULTRASOUND_CTL_OK;
    pthread_mutex_lock(&g_lock);
    if (val == 1 && g_enabled == 0) {
        if (usnd_open() == 0) {
            g_enabled = 1;
            wake_lock(true);
            usnd_update(false);
        } else {
            ret = ULTRASOUND_CTL_FAIL;               /* "open ultrasound failed" */
        }
    } else if (val == 0 && g_enabled == 1) {
        usnd_close();
        g_enabled = 0;
        wake_lock(false);
    } else {
        ALOGW("%s=%ld denied (enabled=%d)", msg, val, g_enabled);
    }
    pthread_mutex_unlock(&g_lock);
    return ret;
}

/* route watcher + mute / delayed-start timers (muteDlForRoutingThread, delayStartUsndThread) */
static void *watch_thread(void *arg) {
    (void)arg;
    if (mixer_subscribe_events(g_evmixer, 1) < 0)
        ALOGW("mixer_subscribe_events failed: route changes are polled every %d ms", WAIT_EVENT_MS);
    for (;;) {
        int timeout, r;

        pthread_mutex_lock(&g_lock);
        timeout = ms_until(&g_mute_at, WAIT_EVENT_MS);
        timeout = ms_until(&g_start_at, timeout);
        pthread_mutex_unlock(&g_lock);
        r = timeout > 0 ? mixer_wait_event(g_evmixer, timeout) : 0;

        if (r > 0)
            while (mixer_consume_event(g_evmixer) > 0)
                ;
        pthread_mutex_lock(&g_lock);
        if (g_state == USND_STARTED && deadline_passed(&g_mute_at)) {
            g_mute_at.tv_sec = 0;
            set_ctl_str(g_mixer, cfg("ctl_rampdown"), "0");
            set_ctl_int(cfg("ctl_suspend"), 0);
        }
        if (g_state != USND_CLOSED && !g_recover && engine_lost())
            g_recover = true;
        if (g_recover && (g_recover_at.tv_sec == 0 || deadline_passed(&g_recover_at)))
            usnd_recover();
        if (g_start_at.tv_sec && deadline_passed(&g_start_at)) {
            g_start_at.tv_sec = 0;
            if (g_state != USND_CLOSED && g_state != USND_STARTED && route_ok(hal_busy()))
                usnd_start();
        }
        if (g_state != USND_CLOSED)
            usnd_update(true);
        else if (own_held() && !hal_busy())
            own_release(0, false);
        pthread_mutex_unlock(&g_lock);
    }
    return NULL;
}

/* SIGTERM from init's shutdown sequence: give everything back first (ctl.stop is a SIGKILL, see main) */
static void *signal_thread(void *arg) {
    sigset_t *set = arg;
    int sig = 0;

    sigwait(set, &sig);
    pthread_mutex_lock(&g_lock);
    ALOGI("signal %d, shutting down", sig);
    usnd_close();
    if (own_held())
        own_release(hal_busy(), hal_uses_dac());
    usnd_force_off();
    if (g_enabled)
        wake_lock(false);
    _exit(0);
    return NULL;
}

static bool load_config(const char *path) {
    unsigned long f;
    long fi, fo;

    if (!parse_file(path, cfg_start, no_end))
        return false;
    if (!cfg("audio_device_xml") || !parse_file(cfg("audio_device_xml"), ad_start, ad_end))
        return false;
    if (cfg("audio_param_xml"))
        parse_file(cfg("audio_param_xml"), ap_start, ap_end);
    g_two_in_one = aparam("2in1_speaker");
    g_rampdown_ms = aparam("ultrasound_rampdown_delay");
    g_delay_start_ms = aparam("delay_start_duration");
    g_mute_ms = aparam("mute_duration");
    ALOGI("speaker_2in1=%ld, usnd_rampdown_delay=%ld, delay_start_duration=%ld, mute_duration=%ld",
          g_two_in_one, g_rampdown_ms, g_delay_start_ms, g_mute_ms);
    /* the PCMs are opened as S16_LE; refuse a config that asks for another format */
    if (!cfg_long("format_in", &fi) || !cfg_long("format_out", &fo) || fi != 0 || fo != 0 ||
        !cfg_ulong("pcm_capture_flags", &f)) {
        ALOGE("%s: unsupported format or missing pcm flags", path);
        return false;
    }
    return true;
}

int main(int argc, char **argv) {
    const char *conf = argc > 1 ? argv[1] : DEFAULT_CONFIG;
    static sigset_t sigs;
    char dev[32];
    pthread_t th, sth;
    int lfd;

    if (!load_config(conf))
        return 1;
    g_card = find_card(g_card_name);
    if (g_card < 0) {
        ALOGE("card %s not found", g_card_name);
        return 1;
    }
    g_mixer = mixer_open((unsigned int)g_card);
    g_evmixer = mixer_open((unsigned int)g_card);
    if (!g_mixer || !g_evmixer) {
        ALOGE("mixer_open(%d) failed", g_card);
        return 1;
    }
    snprintf(dev, sizeof(dev), "/dev/snd/controlC%d", g_card);
    g_ctl_fd = open(dev, O_RDONLY | O_CLOEXEC);
    if (g_ctl_fd < 0)
        ALOGW("%s: %s, HAL streams are not tracked", dev, strerror(errno));
    find_own_pcms();
    find_dac_ctls();

    /*
     * A previous instance may have been killed with the engine running or the own route applied:
     * with no HAL stream open, an earpiece or mic route that is still up is its leftover.
     */
    usnd_force_off();
    wake_lock(false);
    if (property_get_bool(VOW_PAUSED_PROP, false)) {
        ALOGI("VOW left paused by a previous instance, turning it back on");
        g_vow_paused = true;
        vow_resume();
    }
    if (route_policy_own() && !hal_busy()) {
        const char *keys[2] = {"route_output", "own_input"};

        for (int i = 0; i < 2; i++) {
            if (!path_is_up(g_mixer, cfg(keys[i])))
                continue;
            ALOGI("%s up with no HAL stream, turning it off", cfg(keys[i]));
            apply_path(cfg(keys[i]), false);
        }
    }

    sigemptyset(&sigs);
    sigaddset(&sigs, SIGTERM);
    sigaddset(&sigs, SIGINT);
    pthread_sigmask(SIG_BLOCK, &sigs, NULL);
    if (pthread_create(&sth, NULL, signal_thread, &sigs) != 0) {
        ALOGE("signal thread: %s", strerror(errno));
        return 1;
    }
    lfd = android_get_control_socket(ULTRASOUND_CTL_SOCKET);
    if (lfd < 0 || listen(lfd, 4) < 0) {
        ALOGE("control socket %s: %s", ULTRASOUND_CTL_SOCKET, strerror(errno));
        return 1;
    }
    if (pthread_create(&th, NULL, watch_thread, NULL) != 0) {
        ALOGE("watch thread: %s", strerror(errno));
        return 1;
    }
    ALOGI("ready on card %d (%s), route policy %s", g_card, g_card_name, cfg("route_policy"));
    for (;;) {
        char buf[ULTRASOUND_CTL_MAX_MSG + 1];
        int32_t status;
        ssize_t n;
        int fd = TEMP_FAILURE_RETRY(accept4(lfd, NULL, NULL, SOCK_CLOEXEC));

        if (fd < 0) {
            ALOGE("accept: %s", strerror(errno));
            continue;
        }
        n = TEMP_FAILURE_RETRY(recv(fd, buf, ULTRASOUND_CTL_MAX_MSG, 0));
        if (n > 0) {
            buf[n] = '\0';
            ALOGD("request %s", buf);
            status = handle(buf);
        } else {
            status = ULTRASOUND_CTL_FAIL;
        }
        if (TEMP_FAILURE_RETRY(send(fd, &status, sizeof(status), 0)) < 0)
            ALOGW("reply: %s", strerror(errno));
        close(fd);
    }
    return 0;
}
