/*
 * SPDX-FileCopyrightText: 2026 Firenza
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * gpuaux_skip.c - GpuAux re-conversion skip for chopin (MT6893, Mali-G77 r49p1).
 *
 * In-ROM variant of the gpuaux_skip KernelSU module v2 (2026-11-20). The code below
 * this comment is byte-identical to the reviewed and live-tested module source
 * (review rev, R1-R5):
 *   R1 ctx_del() no longer spins forever when the ctx table is full (SF RE-thread hang).
 *   R2 ctx table is bounded at NCTX-1 live entries and idle entries are swept, so leaked
 *      contexts cannot fill it (it only ever drops cache state = one extra real blit).
 *   R3 sf_info SECURE bit (0x80) also excludes a source from skipping.
 *   R4 kill switch: debug.gpuaux.skip (runtime) overrides persist.debug.gpuaux.skip (survives reboot).
 *   R5 blob pin at runtime: if the loaded real libgpu_aux or libGLES_mali build-id differs from
 *      the one this logic was reverse-engineered on, the wrapper is pure pass-through.
 *
 * What it does
 *   SurfaceFlinger (SF) redraws the same decoded video frame many times when the
 *   video layer is client-composited (e.g. under blur). Mali calls
 *   GpuAuxDoConversionIfNeedV2() on every glEGLImageTargetTexture2DOES and the
 *   vendor libgpu_aux re-runs a 3-4 ms MDP blit (0x7F000001 -> YV12) every time,
 *   because its own "not dirty -> skip" rule only covers GPU RGBA buffers.
 *   This wrapper skips the blit only when it can prove the source frame has not
 *   changed since this context last converted it; otherwise it calls the real one.
 *   Every process other than /system/bin/surfaceflinger is pure pass-through.
 *
 * How it is wired in the ROM (no binary patch, no rename of the vendor blob)
 *   - Built into libgpud_shim.so (arm64 only), built with REAL_LIB="libgpu_aux.so".
 *     libgpud_shim.so is already the FIRST DT_NEEDED of libGLES_mali.so (blob_fixup
 *     add_needed in extract-files.py), so in libGLES_mali's local group (bionic BFS:
 *     Mali, libgpud_shim, ..., libgpu_aux) the two exported symbols below are found
 *     here before the stock /vendor/lib64/libgpu_aux.so; every other GpuAux and
 *     GuiExtAux symbol still comes from the untouched stock library.
 *   - The real functions are looked up with dlopen(REAL_LIB, RTLD_NOLOAD) + dlsym(handle),
 *     which searches libgpu_aux's own dependency tree, so it always lands on the vendor
 *     implementation (plus a never-call-ourselves guard).
 *   - Exported: GpuAuxDoConversionIfNeedV2, GpuAuxDestoryContext. Nothing else.
 *   (KSU module variant: same source built as libgpu_aux.so with REAL_LIB="libgpuauxv.so".)
 *
 * RE facts (REA, blobs md5: libgpu_aux 58e7ee96, libGLES_mali 35cb4024,
 * libgralloc_extra bd71cae6, libcodec2_mtk_vdec 4998e466; all = phone):
 *   Mali 0xa86914..0xa86920:  x0 = image->ctx(+104), w1 = path; bl GpuAuxDoConversionIfNeedV2;
 *                             tbnz w0,#31 -> fallback to the source image. >=0 -> use aux.
 *   Mali 0xad7894..0xad78a0:  x0 = ctx; bl GpuAuxDestoryContext; result ignored.
 *   libgpu_aux V2 0xa33c:     forwards (ctx->bq, ctx->aux, ctx->src, crop) to GuiExtAux...V2.
 *   Get{CurrentIdx,CurrentAuxBuffer,CurrentSourceBuffer} 0xa294/0xa29c/0xa2a4:
 *                             ctx+8 / ctx+24 / ctx+16 accessors (we only call them).
 *   GuiExtAuxGetStatus(anwb,1) 0xa7a4: 0 if ion fd == -1 or query fails, else
 *                             sf_info.status (gralloc_extra_query 100, +0x24).
 *   GuiExtAuxDoConversionIfNeedV2 0xdfbc..0xe02c: returns 3 ("skipped") only for
 *                             GPU type (status&3==1), fmt 1..4, 0x800 clear, in SF;
 *                             otherwise clears 0x800 and converts.
 *   vdec C2MtkVdecExt::handleGrallocExtra 0x80aa8..0x80ad8: every output frame
 *                             sets status = (status & ~0xe0000c03) | 0xc02 | cs
 *                             (type VIDEO + 0x400 + 0x800); no early return before it.
 *                             No per-frame counter/timestamp exists in sf_info.
 */
#define LOG_TAG "GpuAuxSkip"
#include <android/log.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <link.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <time.h>
#include <unistd.h>

#include <nativebase/nativebase.h>

#define EXPORT __attribute__((visibility("default")))
#define ALOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define ALOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)

#ifndef REAL_LIB
#define REAL_LIB "libgpuauxv.so"
#endif
#define PROP_NAME "debug.gpuaux.skip"
#define PROP_PERSIST "persist.debug.gpuaux.skip"

#define FMT_MTK_PRIVATE 0x7F000001
#define ST_TYPE_MASK 0x3u
#define ST_TYPE_VIDEO 0x2u
#define ST_DIRTY 0x800u
#define ST_SECURE 0x80u                        /* GRALLOC_EXTRA_BIT_SECURE (HWC sets it) */
#define USAGE_NO_SKIP (0x4000ull /*PROTECTED*/ | 0x10000000ull /*MTK secure, as Mali tests*/)
#define AUX_SKIPPED 3                          /* vendor's own "skipped" return value */
#define MAX_SKIP_AGE_NS (200ull * 1000000ull)  /* force a real blit at least every 200 ms */
#define STATS_PERIOD_S 10

/* R5: build-ids (NT_GNU_BUILD_ID) of the blobs the RE was done on (readelf -n):
 *   libgpu_aux.so  md5 58e7ee96 -> 0c5ac51191ef5862f1fb96d4c03665ae (SONAME patch keeps it)
 *   libGLES_mali   md5 35cb4024 -> b863b21dc024fe68 (patchelf add_needed keeps it) */
#ifndef GPUAUX_PIN_BUILDID
#define GPUAUX_PIN_BUILDID 1
#endif
#ifndef PIN_AUX_ID
#define PIN_AUX_ID "0c5ac51191ef5862f1fb96d4c03665ae"
#endif
#ifndef PIN_MALI_ID
#define PIN_MALI_ID "b863b21dc024fe68"
#endif
#ifndef PIN_MALI_NAME
#define PIN_MALI_NAME "libGLES_mali.so"
#endif

typedef int (*conv_fn)(void*, int);
typedef int (*destroy_fn)(void*);
typedef ANativeWindowBuffer* (*getbuf_fn)(void*);
typedef int (*getidx_fn)(void*);
typedef int (*getstatus_fn)(ANativeWindowBuffer*, int);

EXPORT int GpuAuxDoConversionIfNeedV2(void* ctx, int path);
EXPORT int GpuAuxDestoryContext(void* ctx);

static conv_fn real_conv;
static destroy_fn real_destroy;
static getbuf_fn get_src, get_aux;
static getidx_fn get_idx;
static getstatus_fn get_status;

static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_is_sf;
static bool g_ok;

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* ---------------- source identity ---------------- */
struct ident {
    ANativeWindowBuffer* src;
    const native_handle_t* handle;
    uint64_t dev, ino;      /* dmabuf/ion identity of handle->data[0] */
    int w, h, stride, fmt;
    uint64_t usage;
};

static bool ident_get(ANativeWindowBuffer* src, struct ident* id) {
    memset(id, 0, sizeof(*id));
    id->src = src;
    if (!src) return false;
    id->handle = src->handle;
    id->w = src->width; id->h = src->height; id->stride = src->stride;
    id->fmt = src->format; id->usage = src->usage;
    const native_handle_t* h = src->handle;
    if (!h || h->numFds < 1 || h->data[0] < 0) return false;
    struct stat st;
    if (fstat(h->data[0], &st) != 0) return false;
    id->dev = (uint64_t)st.st_dev; id->ino = (uint64_t)st.st_ino;
    return true;
}

static bool ident_eq(const struct ident* a, const struct ident* b) {
    return a->src == b->src && a->handle == b->handle && a->dev == b->dev && a->ino == b->ino &&
           a->w == b->w && a->h == b->h && a->stride == b->stride && a->fmt == b->fmt &&
           a->usage == b->usage;
}

/* ---------------- tables ---------------- */
#define NCTX 512
#define NSRC 512
struct ctx_ent {
    void* ctx;
    struct ident id;
    ANativeWindowBuffer* aux;
    int idx, path;
    uint64_t gen;
    uint64_t conv_ns;       /* time of the last real conversion that made this entry valid */
    uint32_t epoch;         /* g_epoch at that conversion; a mode change invalidates everything */
    uint32_t calls;
    uint64_t last_ns;       /* last call on this ctx (sweep of leaked/idle entries) */
    bool valid;
};
struct src_ent { ANativeWindowBuffer* src; uint64_t gen; uint64_t last_use; };
static struct ctx_ent g_ctx[NCTX];
static struct ctx_ent g_ctx_tmp[NCTX];  /* sweep scratch (static: no allocation under the lock) */
static size_t g_nctx;                   /* live entries; kept <= NCTX-1 so every probe chain ends at a NULL */
#define NCTX_SWEEP_AT (NCTX * 3 / 4)
#define CTX_IDLE_NS (2000ull * 1000000ull)  /* an entry idle this long may be dropped (costs one real blit) */
static uint64_t g_last_sweep_ns, st_swept, st_full;
static struct src_ent g_src[NSRC];
static uint64_t g_gen_counter, g_tick;

static size_t hptr(const void* p, size_t n) {
    uintptr_t v = (uintptr_t)p;
    v ^= v >> 17;
    v *= (uintptr_t)0x9E3779B97F4A7C15ull;
    return (size_t)(v >> 7) % n;
}

static struct ctx_ent* ctx_get(void* ctx, bool create) {
    size_t h = hptr(ctx, NCTX);
    for (size_t i = 0; i < NCTX; i++) {
        struct ctx_ent* e = &g_ctx[(h + i) % NCTX];
        if (e->ctx == ctx) return e;
        if (e->ctx == NULL) {
            if (!create) return NULL;
            if (g_nctx >= NCTX - 1) { st_full++; return NULL; } /* R2: never fill the last slot */
            memset(e, 0, sizeof(*e));
            e->ctx = ctx;
            g_nctx++;
            return e;
        }
    }
    return NULL; /* not reachable while g_nctx <= NCTX-1; caller never skips */
}

static void ctx_del(void* ctx) { /* backward-shift delete keeps linear-probe chains intact */
    size_t h = hptr(ctx, NCTX), i;
    for (i = 0; i < NCTX; i++) {
        if (g_ctx[(h + i) % NCTX].ctx == ctx) break;
        if (!g_ctx[(h + i) % NCTX].ctx) return;
    }
    if (i == NCTX) return;
    size_t hole = (h + i) % NCTX;
    /* R1: bounded. The original loop only stopped at a NULL slot, so with all NCTX slots in use
     * it never terminated (while holding g_lock on the SF RenderEngine thread). */
    size_t j = (hole + 1) % NCTX;
    for (size_t n = 0; n < NCTX - 1 && g_ctx[j].ctx; n++, j = (j + 1) % NCTX) {
        size_t home = hptr(g_ctx[j].ctx, NCTX);
        bool move = (hole <= j) ? (home <= hole || home > j) : (home <= hole && home > j);
        if (move) { g_ctx[hole] = g_ctx[j]; hole = j; }
    }
    memset(&g_ctx[hole], 0, sizeof(g_ctx[hole]));
    if (g_nctx) g_nctx--;
}

/* R2: drop entries not used for CTX_IDLE_NS (e.g. a ctx whose destroy we never saw). Dropping
 * state is always safe: a ctx without an entry is never skipped until it has converted again. */
static void ctx_sweep(uint64_t t) {
    if (g_nctx < NCTX_SWEEP_AT || t - g_last_sweep_ns < 1000000000ull) return;
    g_last_sweep_ns = t;
    size_t keep = 0;
    for (size_t i = 0; i < NCTX; i++)
        if (g_ctx[i].ctx && t - g_ctx[i].last_ns < CTX_IDLE_NS) g_ctx_tmp[keep++] = g_ctx[i];
    st_swept += g_nctx - keep;
    memset(g_ctx, 0, sizeof(g_ctx));
    g_nctx = 0;
    for (size_t k = 0; k < keep; k++) {
        struct ctx_ent* e = ctx_get(g_ctx_tmp[k].ctx, true);
        if (e) *e = g_ctx_tmp[k];
    }
}

/* Per-source "content generation". Bumped whenever ANY call in this process sees the
 * dirty bit on that source (seen here before the real conversion clears it, because
 * every Mali call goes through this wrapper). An unknown/evicted source gets a fresh,
 * never-seen generation, so stale per-ctx state can never match it. */
static uint64_t src_gen(ANativeWindowBuffer* src, bool bump) {
    size_t h = hptr(src, NSRC);
    struct src_ent* victim = NULL;
    g_tick++;
    for (size_t i = 0; i < 8; i++) { /* 8-way bucket, LRU eviction */
        struct src_ent* e = &g_src[(h + i) % NSRC];
        if (e->src == src) {
            if (bump) e->gen = ++g_gen_counter;
            e->last_use = g_tick;
            return e->gen;
        }
        if (!victim || e->last_use < victim->last_use) victim = e;
    }
    victim->src = src;
    victim->gen = ++g_gen_counter;
    victim->last_use = g_tick;
    return victim->gen;
}

/* ---------------- kill switch: debug.gpuaux.skip (unset = 1, "0" = pass-through) ---------------- */
static const prop_info* g_pi;   /* debug.gpuaux.skip (runtime) */
static const prop_info* g_pp;   /* persist.debug.gpuaux.skip (R4: survives reboot) */
static uint32_t g_pi_serial = UINT32_MAX, g_pp_serial = UINT32_MAX;
static uint32_t g_area_serial = UINT32_MAX;
static int g_mode = 1;
static int g_dbg = -1, g_per = -1;   /* -1 = unset/empty */
/* Bumped on every mode change. While the switch is 0 we do not watch the dirty bit (the
 * real call still clears it), so state recorded before must never be trusted afterwards. */
static uint32_t g_epoch = 1;

static void mode_cb(void* cookie, const char* name, const char* value, uint32_t serial) {
    (void)name; (void)serial;
    int* out = (int*)cookie;
    if (!value[0]) *out = -1;                                  /* empty = not set */
    else if (!strcmp(value, "0") || !strcmp(value, "false") || !strcmp(value, "off")) *out = 0;
    else *out = 1;
}
static void read_one(const prop_info* pi, uint32_t* ser, int* val) {
    if (!pi) return;
    uint32_t s = __system_property_serial(pi);                 /* cheap: one load */
    if (s == *ser) return;
    int v = -1;
    __system_property_read_callback(pi, mode_cb, &v);
    *ser = s; *val = v;
}

static int read_mode(void) { /* called under g_lock */
    if (!g_pi || !g_pp) {
        uint32_t as = __system_property_area_serial();         /* cheap: one load */
        if (as != g_area_serial) {
            g_area_serial = as;
            if (!g_pi) g_pi = __system_property_find(PROP_NAME);
            if (!g_pp) g_pp = __system_property_find(PROP_PERSIST);
        }
    }
    read_one(g_pi, &g_pi_serial, &g_dbg);
    read_one(g_pp, &g_pp_serial, &g_per);
    int m = g_dbg >= 0 ? g_dbg : (g_per >= 0 ? g_per : 1);    /* debug > persist > default on */
    if (m != g_mode) {
        ALOGI("%s=%d %s=%d -> mode %d (%s)", PROP_NAME, g_dbg, PROP_PERSIST, g_per, m,
              m ? "skip" : "pass-through");
        g_epoch++;
        g_mode = m;
    }
    return g_mode;
}

/* ---------------- counters ---------------- */
static uint64_t st_calls, st_skip, st_conv, st_inelig, st_dirty, st_aged, st_off;
static uint64_t lp_calls, lp_skip, lp_conv;
static uint64_t st_ts_ns;
static void stats_tick(uint64_t t) { /* called under g_lock */
    if (!st_ts_ns) st_ts_ns = t;
    if (t - st_ts_ns < (uint64_t)STATS_PERIOD_S * 1000000000ull) return;
    if (st_calls != lp_calls)
        ALOGI("mode %d | last %ds: calls %llu skipped %llu converted %llu | total: calls %llu "
              "skipped %llu converted %llu ineligible %llu dirty-seen %llu aged %llu off %llu "
              "ctx %zu swept %llu full %llu",
              g_mode, STATS_PERIOD_S, (unsigned long long)(st_calls - lp_calls),
              (unsigned long long)(st_skip - lp_skip), (unsigned long long)(st_conv - lp_conv),
              (unsigned long long)st_calls, (unsigned long long)st_skip,
              (unsigned long long)st_conv, (unsigned long long)st_inelig,
              (unsigned long long)st_dirty, (unsigned long long)st_aged,
              (unsigned long long)st_off, g_nctx, (unsigned long long)st_swept,
              (unsigned long long)st_full);
    lp_calls = st_calls; lp_skip = st_skip; lp_conv = st_conv;
    st_ts_ns = t;
}

/* ---------------- R5: blob pin (build-id) ---------------- */
struct pin_q { const char* name; const char* want; int found; int match; };
static int hexeq(const uint8_t* id, size_t n, const char* want) {
    static const char hx[] = "0123456789abcdef";
    if (strlen(want) != 2 * n) return 0;
    for (size_t i = 0; i < n; i++)
        if (want[2 * i] != hx[id[i] >> 4] || want[2 * i + 1] != hx[id[i] & 15]) return 0;
    return 1;
}
static int pin_cb(struct dl_phdr_info* info, size_t size, void* data) {
    (void)size;
    struct pin_q* q = data;
    const char* nm = info->dlpi_name ? info->dlpi_name : "";
    const char* base = strrchr(nm, '/');
    base = base ? base + 1 : nm;
    if (strcmp(base, q->name) != 0) return 0;
    q->found = 1;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr)* ph = &info->dlpi_phdr[i];
        if (ph->p_type != PT_NOTE) continue;
        const uint8_t* p = (const uint8_t*)(info->dlpi_addr + ph->p_vaddr);
        const uint8_t* end = p + ph->p_memsz;
        while (p + sizeof(ElfW(Nhdr)) <= end) {
            const ElfW(Nhdr)* nh = (const ElfW(Nhdr)*)p;
            const uint8_t* nm2 = p + sizeof(*nh);
            const uint8_t* desc = nm2 + ((nh->n_namesz + 3) & ~3u);
            if (desc + nh->n_descsz > end) break;
            if (nh->n_type == NT_GNU_BUILD_ID && nh->n_namesz == 4 && !memcmp(nm2, "GNU", 4))
                q->match = hexeq(desc, nh->n_descsz, q->want);
            p = desc + ((nh->n_descsz + 3) & ~3u);
        }
    }
    return 1;
}
static bool pins_ok(void) {
#if GPUAUX_PIN_BUILDID
    struct pin_q a = {REAL_LIB, PIN_AUX_ID, 0, 0}, m = {PIN_MALI_NAME, PIN_MALI_ID, 0, 0};
    dl_iterate_phdr(pin_cb, &a);
    dl_iterate_phdr(pin_cb, &m);
    if (!(a.found && a.match && m.found && m.match)) {
        ALOGW("init: blob pin mismatch (%s found %d match %d, %s found %d match %d): pass-through",
              REAL_LIB, a.found, a.match, PIN_MALI_NAME, m.found, m.match);
        return false;
    }
#endif
    return true;
}

/* ---------------- init ---------------- */
static bool is_surfaceflinger(void) {
#ifdef HOSTTEST
    const char* e = getenv("GPUAUX_TEST_IS_SF");
    return e && e[0] == '1';
#else
    char buf[64] = {0};
    int fd = open("/proc/self/cmdline", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    return n > 0 && strcmp(buf, "/system/bin/surfaceflinger") == 0; /* same test as libgpu_aux 0xb42c */
#endif
}

static void init_once(void) {
    void* h = dlopen(REAL_LIB, RTLD_NOW | RTLD_NOLOAD);       /* already loaded: our DT_NEEDED */
    if (!h) h = dlopen(REAL_LIB, RTLD_NOW);
    if (h) {
        real_conv = (conv_fn)dlsym(h, "GpuAuxDoConversionIfNeedV2");
        real_destroy = (destroy_fn)dlsym(h, "GpuAuxDestoryContext");
        get_src = (getbuf_fn)dlsym(h, "GpuAuxGetCurrentSourceBuffer");
        get_aux = (getbuf_fn)dlsym(h, "GpuAuxGetCurrentAuxBuffer");
        get_idx = (getidx_fn)dlsym(h, "GpuAuxGetCurrentIdx");
        get_status = (getstatus_fn)dlsym(h, "GuiExtAuxGetStatus");
    }
    /* never call ourselves */
    if ((void*)real_conv == (void*)GpuAuxDoConversionIfNeedV2) real_conv = NULL;
    if ((void*)real_destroy == (void*)GpuAuxDestoryContext) real_destroy = NULL;
    g_is_sf = is_surfaceflinger();
    g_ok = real_conv && real_destroy && get_src && get_aux && get_idx && get_status;
    if (g_ok && g_is_sf) g_ok = pins_ok();                     /* R5: unknown blob -> pass-through */
    if (g_is_sf)
        ALOGI("init: %s (real=%s, %s=%s)", g_ok ? "ok" : "missing symbols, pass-through", REAL_LIB,
              PROP_NAME, "read at each call via serial check");
    else if (!real_conv || !real_destroy)
        ALOGW("init: real %s not usable (%s)", REAL_LIB, dlerror());
}

/* ---------------- interposers ---------------- */
EXPORT int GpuAuxDoConversionIfNeedV2(void* ctx, int path) {
    pthread_once(&g_once, init_once);
    if (!real_conv) return -1;                 /* Mali falls back to the source image (0xa86920) */
    if (!g_ok || !g_is_sf || !ctx) return real_conv(ctx, path);

    pthread_mutex_lock(&g_lock);
    uint64_t t = now_ns();
    int mode = read_mode();
    st_calls++;
    stats_tick(t);
    if (mode == 0) {                           /* kill switch: exact vendor behaviour */
        st_off++;
        st_conv++;
        pthread_mutex_unlock(&g_lock);
        return real_conv(ctx, path);
    }

    ANativeWindowBuffer* src = get_src(ctx);
    ANativeWindowBuffer* aux = get_aux(ctx);
    int idx = get_idx(ctx);
    unsigned status = src ? (unsigned)get_status(src, 1) : 0u;
    bool dirty = (status & ST_DIRTY) != 0;
    struct ident id;
    bool id_ok = ident_get(src, &id);
    bool elig = src && aux && idx >= 0 && id_ok &&
                (status & ST_TYPE_MASK) == ST_TYPE_VIDEO &&
                src->format == FMT_MTK_PRIVATE &&
                !(src->usage & USAGE_NO_SKIP) && !(status & ST_SECURE);
    uint64_t gen = src ? src_gen(src, dirty) : 0;   /* see 0x800 before the real call clears it */
    if (dirty) st_dirty++;
    ctx_sweep(t);
    struct ctx_ent* e = ctx_get(ctx, true);
    if (e) e->last_ns = t;

    if (elig && e && e->valid && e->epoch == g_epoch && !dirty && ident_eq(&e->id, &id) && e->aux == aux &&
        e->idx == idx && e->path == path && e->gen == gen) {
        if (t - e->conv_ns < MAX_SKIP_AGE_NS) {
            e->calls++;
            st_skip++;
            pthread_mutex_unlock(&g_lock);
            return AUX_SKIPPED;
        }
        st_aged++;
    }
    if (!elig) st_inelig++;
    pthread_mutex_unlock(&g_lock);

    int r = real_conv(ctx, path);              /* synchronous MDP blit */

    pthread_mutex_lock(&g_lock);
    e = ctx_get(ctx, false);
    if (e) {
        bool first = (e->calls == 0);          /* map-time call (may precede the acquire fence): never trusted */
        e->valid = elig && r >= 0 && r != AUX_SKIPPED && !first;
        e->id = id; e->aux = aux; e->idx = idx; e->path = path; e->gen = gen;
        e->conv_ns = t;
        e->epoch = g_epoch;
        e->calls++;
    }
    st_conv++;
    pthread_mutex_unlock(&g_lock);
    return r;
}

EXPORT int GpuAuxDestoryContext(void* ctx) {
    pthread_once(&g_once, init_once);
    if (g_is_sf && ctx) {
        pthread_mutex_lock(&g_lock);
        ctx_del(ctx);
        pthread_mutex_unlock(&g_lock);
    }
    return real_destroy ? real_destroy(ctx) : 0;
}
