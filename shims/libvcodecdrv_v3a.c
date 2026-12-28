// SPDX-License-Identifier: Apache-2.0
/*
 * libvcodecdrv_v3a.so for the v3a vpud (libvpudv3a_vcodec.so).
 *
 * The v3a driver the vpud shipped with is installed as
 * libvcodecdrv_lyriq.so. It keeps every encoder and every clear decoder,
 * and sees exactly the calls the vpud makes, untranslated.
 *
 * Secure decoders go to the stock 32-bit libvcodecdrv.so of this platform,
 * installed as libvcodecdrv_stock.so: its secure decoders lay out the
 * instance and frame data the way the secure decoder TAs in this firmware
 * expect. Each decoder handle is owned by the driver that created it, and
 * every call on a handle goes to its owner; handles this library does not
 * know belong to the v3a driver.
 *
 * The stock driver predates the v3a interface in two places, translated
 * for the decoders it owns only:
 *  - VDEC_DRV_FRAMEBUF_T is 0x1d0 bytes instead of 0x1e0. The secure memory
 *    handle is a u32 at +0x84 instead of a u64 at +0x88, the u32 at +0x98
 *    moves to +0x8c, and everything from the plane array on (0x140 bytes)
 *    starts at +0x90 instead of +0xa0. Frame buffers are handed to the stock
 *    driver as per instance shadow copies, and mapped back to the caller's
 *    own buffer whenever the driver returns one.
 *  - eVDecDrvQueryCapability returns VDEC_DRV_QUERY_VIDEO_FORMAT_T without
 *    u4MaxBitDepth at +0x20.
 *
 * Both drivers are opened RTLD_LOCAL, and both are marked DF_SYMBOLIC by
 * extract-files so that their own calls to eVDecDrvQueryCapability and
 * eVEncDrvQueryCapability bind inside themselves rather than to this
 * library. The query wrappers also pass a call that comes from inside one
 * of the drivers straight to that driver, untranslated.
 *
 * eVDecDrvQueryCapability takes no handle. The vpud asks for the video
 * format (1) and the frame layout (4) of a decoder while it initialises
 * it, right after calls on that decoder's handle from the same thread, so
 * those two go to the driver that owns the handle last used on the calling
 * thread. Every other query goes to the v3a driver.
 *
 * Secure (SVP) decoding is gated by vendor.vcodecdrv_v3a.sec, read when a
 * decoder is created. An instance is secure when it is created with one of
 * the formats the drivers themselves count as SVP in eVDecDrvCreate
 * (H.264, HEVC, VP9 and AV1 secure: 29, 30, 33 and 35):
 *  0 (default) - refuse to create secure decoders,
 *  1 - create and initialise them, but fail every decode call,
 *  2 - decode, up to vendor.vcodecdrv_v3a.sec_frames calls per instance
 *      (default 1), then fail every further decode call.
 * Refused calls never reach the stock driver. Clear decoders never reach it.
 *
 * Based on the rosemary shim by Firmank (Firmank123/device_xiaomi_rosemary
 * 996ab41, 4412dd8, a69be12).
 */

#define _GNU_SOURCE
#include <android/log.h>
#include <dlfcn.h>
#include <link.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/system_properties.h>

#define LOG_TAG "vcodecdrv_v3a"
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)

#define EXPORT __attribute__((visibility("default")))

typedef uint32_t u32;
typedef uintptr_t uptr;

#define DRV_OK 0
#define DRV_FAIL 1

#define STOCK_LIB "libvcodecdrv_stock.so"
#define V3A_LIB "libvcodecdrv_lyriq.so"

/* VDEC_DRV_FRAMEBUF_T */
#define V3A_FB_SIZE 0x1e0
#define STOCK_FB_SIZE 0x1d0
#define FB_COMMON_SIZE 0x84
#define V3A_FB_SEC_HANDLE 0x88
#define STOCK_FB_SEC_HANDLE 0x84
#define V3A_FB_SEC_DATA 0x98
#define STOCK_FB_SEC_DATA 0x8c
#define V3A_FB_PLANES 0xa0
#define STOCK_FB_PLANES 0x90
#define FB_PLANES_SIZE (V3A_FB_SIZE - V3A_FB_PLANES)

/* eVDecDrvQueryCapability types */
#define VDEC_QUERY_VIDEO_FORMAT 1
#define VDEC_QUERY_FRAME_LAYOUT 4
#define VDEC_MAX_BIT_DEPTH 10

/* eVDecDrvGetParam / eVDecDrvSetParam types */
#define VDEC_GET_DISP_FRAME_BUFFER 2
#define VDEC_GET_FREE_FRAME_BUFFER 3
#define VDEC_SET_CALLBACK 20

/* VDEC_DRV_VIDEO_FORMAT_T values eVDecDrvCreate treats as SVP */
#define VDEC_FORMAT_H264_SEC 29
#define VDEC_FORMAT_HEVC_SEC 30
#define VDEC_FORMAT_VP9_SEC 33
#define VDEC_FORMAT_AV1_SEC 35

/* vendor.vcodecdrv_v3a.sec */
#define SEC_PROP "vendor.vcodecdrv_v3a.sec"
#define SEC_FRAMES_PROP "vendor.vcodecdrv_v3a.sec_frames"
#define SEC_REFUSE 0
#define SEC_NO_DECODE 1
#define SEC_DECODE 2
#define SEC_FRAMES_DEFAULT 1

#define MAX_INSTANCES 64
#define MAX_FB_SLOTS 64

/*
 * The output buffer callback set with VDEC_SET_CALLBACK. The vpud passes
 * six u64 slots: its instance, a second argument, get, put, lock, unlock.
 * Both drivers call get(arg0, arg1, &fb, flag); the v3a driver passes flag 0
 * and the vpud only maps the planes for the CPU when it is set.
 */
typedef u32 (*get_fb_fn)(uptr arg0, uptr arg1, void **fb, u32 flag);
#define CB_SLOTS 6
#define CB_ARG0 0
#define CB_ARG1 1
#define CB_GET_FB 2

struct fb_slot {
    uint8_t *v3a_fb;
    uint8_t stock_fb[STOCK_FB_SIZE] __attribute__((aligned(8)));
};

struct vdec_inst {
    uptr handle;
    u32 format;
    int sec_mode;
    unsigned long sec_frames;
    unsigned long sec_decoded;
    int sec_warned;
    uptr cb_arg0;
    uptr cb_arg1;
    get_fb_fn get_fb;
    struct fb_slot slots[MAX_FB_SLOTS];
};

/* Decoders owned by the stock driver. Any other handle is the v3a driver's. */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static struct vdec_inst *g_inst[MAX_INSTANCES];

/* The decoder handle last used on this thread, for eVDecDrvQueryCapability. */
static __thread uptr t_handle;

struct drv_range {
    const char *name;
    uptr lo, hi;
};

static struct drv_range g_range[2] = {{STOCK_LIB, 0, 0}, {V3A_LIB, 0, 0}};
#define RANGE_STOCK 0
#define RANGE_V3A 1

struct vdec_ops {
    u32 (*query)(u32, void *, void *);
    u32 (*create)(uptr *, u32);
    u32 (*release)(uptr, u32);
    u32 (*init)(uptr, uptr, uptr, uptr);
    u32 (*deinit)(uptr, uptr, uptr, uptr);
    u32 (*decode)(uptr, void *, void *, uptr);
    u32 (*decode_ex)(uptr, uptr, uptr, uptr);
    u32 (*get_param)(uptr, u32, void *, void *);
    u32 (*set_param)(uptr, u32, void *, void *);
};

static struct {
    struct vdec_ops vdec_stock;
    struct vdec_ops vdec_v3a;
    u32 (*venc_query_stock)(u32, void *, void *);
    u32 (*venc_query)(u32, void *, void *);
    u32 (*venc_create)(uptr, uptr, uptr, uptr);
    u32 (*venc_release)(uptr, uptr, uptr, uptr);
    u32 (*venc_init)(uptr, uptr, uptr, uptr);
    u32 (*venc_deinit)(uptr, uptr, uptr, uptr);
    u32 (*venc_encode)(uptr, uptr, uptr, uptr, uptr);
    u32 (*venc_get_param)(uptr, uptr, uptr, uptr);
    u32 (*venc_set_param)(uptr, uptr, uptr, uptr);
} drv;

static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static int g_ready;

static int find_range(struct dl_phdr_info *info, size_t size, void *data) {
    (void)size;
    struct drv_range *r = data;
    const char *base = info->dlpi_name ? strrchr(info->dlpi_name, '/') : NULL;
    base = base ? base + 1 : info->dlpi_name;
    if (!base || strcmp(base, r->name)) return 0;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
        if (ph->p_type != PT_LOAD || !(ph->p_flags & PF_X)) continue;
        uptr lo = info->dlpi_addr + ph->p_vaddr;
        if (!r->lo || lo < r->lo) r->lo = lo;
        if (lo + ph->p_memsz > r->hi) r->hi = lo + ph->p_memsz;
    }
    return 1;
}

static void *open_lib(const char *name) {
    void *h = dlopen(name, RTLD_NOW | RTLD_LOCAL);
    if (!h) LOGE("dlopen %s: %s", name, dlerror());
    return h;
}

static int resolve(void *h, const char *name, void *out) {
    void *sym = h ? dlsym(h, name) : NULL;
    if (!sym) LOGE("dlsym %s: %s", name, dlerror());
    memcpy(out, &sym, sizeof(sym));
    return sym != NULL;
}

static int resolve_vdec(void *h, struct vdec_ops *ops) {
    int ok = 1;
    ok &= resolve(h, "eVDecDrvQueryCapability", &ops->query);
    ok &= resolve(h, "eVDecDrvCreate", &ops->create);
    ok &= resolve(h, "eVDecDrvRelease", &ops->release);
    ok &= resolve(h, "eVDecDrvInit", &ops->init);
    ok &= resolve(h, "eVDecDrvDeInit", &ops->deinit);
    ok &= resolve(h, "eVDecDrvDecode", &ops->decode);
    ok &= resolve(h, "eVDecDrvDecodeEx", &ops->decode_ex);
    ok &= resolve(h, "eVDecDrvGetParam", &ops->get_param);
    ok &= resolve(h, "eVDecDrvSetParam", &ops->set_param);
    return ok;
}

static void load_drivers(void) {
    void *stock = open_lib(STOCK_LIB);
    void *v3a = open_lib(V3A_LIB);
    int ok = 1;

    ok &= resolve_vdec(stock, &drv.vdec_stock);
    ok &= resolve(stock, "eVEncDrvQueryCapability", &drv.venc_query_stock);

    ok &= resolve_vdec(v3a, &drv.vdec_v3a);
    ok &= resolve(v3a, "eVEncDrvQueryCapability", &drv.venc_query);
    ok &= resolve(v3a, "eVEncDrvCreate", &drv.venc_create);
    ok &= resolve(v3a, "eVEncDrvRelease", &drv.venc_release);
    ok &= resolve(v3a, "eVEncDrvInit", &drv.venc_init);
    ok &= resolve(v3a, "eVEncDrvDeInit", &drv.venc_deinit);
    ok &= resolve(v3a, "eVEncDrvEncode", &drv.venc_encode);
    ok &= resolve(v3a, "eVEncDrvGetParam", &drv.venc_get_param);
    ok &= resolve(v3a, "eVEncDrvSetParam", &drv.venc_set_param);

    for (int i = 0; i < 2; i++) dl_iterate_phdr(find_range, &g_range[i]);

    g_ready = ok;
}

static int ready(void) {
    pthread_once(&g_once, load_drivers);
    return g_ready;
}

static int called_from(int range, const void *ret_addr) {
    uptr a = (uptr)ret_addr;
    return a >= g_range[range].lo && a < g_range[range].hi;
}

/* --- frame buffer translation --- */

static void fb_to_stock(uint8_t *stock, const uint8_t *v3a) {
    memcpy(stock, v3a, FB_COMMON_SIZE);
    memcpy(stock + STOCK_FB_SEC_HANDLE, v3a + V3A_FB_SEC_HANDLE, sizeof(u32));
    memset(stock + STOCK_FB_SEC_HANDLE + 4, 0, STOCK_FB_SEC_DATA - STOCK_FB_SEC_HANDLE - 4);
    memcpy(stock + STOCK_FB_SEC_DATA, v3a + V3A_FB_SEC_DATA, sizeof(u32));
    memcpy(stock + STOCK_FB_PLANES, v3a + V3A_FB_PLANES, FB_PLANES_SIZE);
}

/* The secure handle fields stay as the vpud set them. */
static void fb_to_v3a(uint8_t *v3a, const uint8_t *stock) {
    memcpy(v3a, stock, FB_COMMON_SIZE);
    memcpy(v3a + V3A_FB_PLANES, stock + STOCK_FB_PLANES, FB_PLANES_SIZE);
}

/* Callers hold g_lock. */
static struct vdec_inst *find_inst(uptr handle) {
    if (!handle) return NULL;
    for (int i = 0; i < MAX_INSTANCES; i++)
        if (g_inst[i] && g_inst[i]->handle == handle) return g_inst[i];
    return NULL;
}

static struct vdec_inst *find_inst_by_cb(uptr arg0, uptr arg1) {
    for (int i = 0; i < MAX_INSTANCES; i++)
        if (g_inst[i] && g_inst[i]->get_fb && g_inst[i]->cb_arg0 == arg0 &&
            g_inst[i]->cb_arg1 == arg1)
            return g_inst[i];
    return NULL;
}

/* Returns the shadow of v3a_fb, refreshed from it, or NULL. */
static uint8_t *map_in(struct vdec_inst *inst, uint8_t *v3a_fb) {
    struct fb_slot *slot = NULL, *free_slot = NULL;
    for (int i = 0; i < MAX_FB_SLOTS; i++) {
        struct fb_slot *s = &inst->slots[i];
        if (s->v3a_fb == v3a_fb) {
            slot = s;
            break;
        }
        if (!s->v3a_fb && !free_slot) free_slot = s;
    }
    if (!slot) slot = free_slot;
    if (!slot) {
        LOGE("no free frame buffer slot for %p", v3a_fb);
        return NULL;
    }
    slot->v3a_fb = v3a_fb;
    fb_to_stock(slot->stock_fb, v3a_fb);
    return slot->stock_fb;
}

/* Returns the caller's buffer behind a shadow, updated from it, or NULL. */
static uint8_t *map_out(struct vdec_inst *inst, uint8_t *stock_fb, int release) {
    for (int i = 0; i < MAX_FB_SLOTS; i++) {
        struct fb_slot *s = &inst->slots[i];
        if (s->v3a_fb && s->stock_fb == stock_fb) {
            uint8_t *v3a_fb = s->v3a_fb;
            fb_to_v3a(v3a_fb, stock_fb);
            if (release) s->v3a_fb = NULL;
            return v3a_fb;
        }
    }
    LOGE("frame buffer %p is not one of ours", stock_fb);
    return NULL;
}

static u32 get_fb_cb(uptr arg0, uptr arg1, void **fb, u32 flag) {
    (void)flag;
    pthread_mutex_lock(&g_lock);
    struct vdec_inst *inst = find_inst_by_cb(arg0, arg1);
    get_fb_fn get_fb = inst ? inst->get_fb : NULL;
    pthread_mutex_unlock(&g_lock);
    if (!get_fb || !fb) return DRV_FAIL;

    void *v3a_fb = NULL;
    u32 ret = get_fb(arg0, arg1, &v3a_fb, 0);
    if (ret != DRV_OK || !v3a_fb) {
        *fb = v3a_fb;
        return ret;
    }

    pthread_mutex_lock(&g_lock);
    inst = find_inst_by_cb(arg0, arg1);
    uint8_t *stock_fb = inst ? map_in(inst, v3a_fb) : NULL;
    pthread_mutex_unlock(&g_lock);
    *fb = stock_fb;
    return stock_fb ? DRV_OK : DRV_FAIL;
}

/* --- secure decoding gate --- */

static int is_secure_format(u32 format) {
    switch (format) {
        case VDEC_FORMAT_H264_SEC:
        case VDEC_FORMAT_HEVC_SEC:
        case VDEC_FORMAT_VP9_SEC:
        case VDEC_FORMAT_AV1_SEC:
            return 1;
    }
    return 0;
}

/* Returns the property as a number, or def when unset or not a number. */
static unsigned long prop_ulong(const char *name, unsigned long def) {
    char buf[PROP_VALUE_MAX] = "";
    char *end;
    if (__system_property_get(name, buf) <= 0) return def;
    unsigned long v = strtoul(buf, &end, 10);
    return (end == buf || *end || buf[0] == '-') ? def : v;
}

/* Anything other than 1 or 2 refuses secure decoders. */
static int sec_mode(void) {
    unsigned long v = prop_ulong(SEC_PROP, SEC_REFUSE);
    return (v == SEC_NO_DECODE || v == SEC_DECODE) ? (int)v : SEC_REFUSE;
}

/*
 * Returns 1 when a decode call on handle may go to the driver, counting it
 * against the instance's secure budget.
 */
static int sec_decode_allowed(uptr handle) {
    int allowed = 1, warn = 0, mode = 0;
    unsigned long frames = 0;
    u32 format = 0;

    pthread_mutex_lock(&g_lock);
    struct vdec_inst *inst = find_inst(handle);
    if (inst) {
        mode = inst->sec_mode;
        frames = inst->sec_frames;
        format = inst->format;
        if (mode == SEC_DECODE && inst->sec_decoded < inst->sec_frames)
            inst->sec_decoded++;
        else
            allowed = 0;
        if (!allowed && !inst->sec_warned) {
            inst->sec_warned = 1;
            warn = 1;
        }
    }
    pthread_mutex_unlock(&g_lock);

    if (warn) {
        if (mode == SEC_DECODE)
            LOGW("secure decoder %#lx (format %u) used up %s=%lu, refusing to decode",
                 (unsigned long)handle, format, SEC_FRAMES_PROP, frames);
        else
            LOGW("secure decoder %#lx (format %u): %s=%d, refusing to decode",
                 (unsigned long)handle, format, SEC_PROP, mode);
    }
    return allowed;
}

/* --- VDEC --- */

/*
 * Returns 1 when the stock driver owns handle, and makes handle the decoder
 * last used on this thread.
 */
static int stock_owns(uptr handle) {
    t_handle = handle;
    pthread_mutex_lock(&g_lock);
    int owned = find_inst(handle) != NULL;
    pthread_mutex_unlock(&g_lock);
    return owned;
}

/* Returns 1 when the decoder last used on this thread is the stock driver's. */
static int stock_owns_current(void) {
    pthread_mutex_lock(&g_lock);
    int owned = find_inst(t_handle) != NULL;
    pthread_mutex_unlock(&g_lock);
    return owned;
}

/*
 * Drops the entry of a decoder the stock driver has already released whose
 * handle a driver just returned again. Callers hold g_lock.
 */
static void forget_stale(uptr handle) {
    for (int i = 0; i < MAX_INSTANCES; i++)
        if (g_inst[i] && g_inst[i]->handle == handle) g_inst[i] = NULL;
}

EXPORT __attribute__((noinline)) u32 eVDecDrvQueryCapability(u32 type, void *in, void *out) {
    const void *ret_addr = __builtin_return_address(0);
    if (!ready()) return DRV_FAIL;
    if (called_from(RANGE_STOCK, ret_addr)) return drv.vdec_stock.query(type, in, out);
    if (called_from(RANGE_V3A, ret_addr)) return drv.vdec_v3a.query(type, in, out);

    if ((type != VDEC_QUERY_VIDEO_FORMAT && type != VDEC_QUERY_FRAME_LAYOUT) ||
        !stock_owns_current())
        return drv.vdec_v3a.query(type, in, out);

    u32 ret = drv.vdec_stock.query(type, in, out);
    if (ret == DRV_OK && out && type == VDEC_QUERY_VIDEO_FORMAT) {
        /* The vpud zeroes the struct before asking. */
        u32 *w = out;
        w[10] = w[9];
        w[9] = w[8];
        w[8] = VDEC_MAX_BIT_DEPTH;
    }
    return ret;
}

EXPORT u32 eVDecDrvCreate(uptr *handle, u32 format) {
    if (!ready()) return DRV_FAIL;

    if (!is_secure_format(format)) {
        u32 ret = drv.vdec_v3a.create(handle, format);
        if (ret == DRV_OK && handle && *handle) {
            pthread_mutex_lock(&g_lock);
            forget_stale(*handle);
            pthread_mutex_unlock(&g_lock);
            t_handle = *handle;
        }
        return ret;
    }

    int mode = sec_mode();
    if (mode == SEC_REFUSE) {
        LOGW("refusing to create a secure decoder (format %u): %s=%d", format, SEC_PROP, mode);
        if (handle) *handle = 0;
        return DRV_FAIL;
    }

    u32 ret = drv.vdec_stock.create(handle, format);
    if (ret != DRV_OK || !handle || !*handle) return ret;
    t_handle = *handle;

    struct vdec_inst *inst = calloc(1, sizeof(*inst));
    if (inst) {
        inst->handle = *handle;
        inst->format = format;
        inst->sec_mode = mode;
        if (mode == SEC_DECODE) inst->sec_frames = prop_ulong(SEC_FRAMES_PROP, SEC_FRAMES_DEFAULT);
        pthread_mutex_lock(&g_lock);
        forget_stale(*handle);
        int i;
        for (i = 0; i < MAX_INSTANCES && g_inst[i]; i++)
            ;
        if (i < MAX_INSTANCES) {
            g_inst[i] = inst;
            inst = NULL;
        }
        pthread_mutex_unlock(&g_lock);
        if (!inst) return ret;
        free(inst);
    }

    LOGE("no room for decoder instance %#lx", (unsigned long)*handle);
    drv.vdec_stock.release(*handle, format);
    *handle = 0;
    t_handle = 0;
    return DRV_FAIL;
}

EXPORT u32 eVDecDrvRelease(uptr handle, u32 format) {
    if (!ready()) return DRV_FAIL;

    struct vdec_inst *inst;
    pthread_mutex_lock(&g_lock);
    inst = find_inst(handle);
    pthread_mutex_unlock(&g_lock);
    if (t_handle == handle) t_handle = 0;
    if (!inst) return drv.vdec_v3a.release(handle, format);

    /* The entry stays until the driver is done, its callbacks may still ask. */
    u32 ret = drv.vdec_stock.release(handle, format);
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_INSTANCES; i++)
        if (g_inst[i] == inst) g_inst[i] = NULL;
    pthread_mutex_unlock(&g_lock);
    free(inst);
    return ret;
}

EXPORT u32 eVDecDrvInit(uptr handle, uptr a1, uptr a2, uptr a3) {
    if (!ready()) return DRV_FAIL;
    if (!stock_owns(handle)) return drv.vdec_v3a.init(handle, a1, a2, a3);
    return drv.vdec_stock.init(handle, a1, a2, a3);
}

EXPORT u32 eVDecDrvDeInit(uptr handle, uptr a1, uptr a2, uptr a3) {
    if (!ready()) return DRV_FAIL;
    if (!stock_owns(handle)) return drv.vdec_v3a.deinit(handle, a1, a2, a3);
    return drv.vdec_stock.deinit(handle, a1, a2, a3);
}

EXPORT u32 eVDecDrvDecode(uptr handle, void *bitstream, void *fb, uptr flag) {
    if (!ready()) return DRV_FAIL;
    if (!stock_owns(handle)) return drv.vdec_v3a.decode(handle, bitstream, fb, flag);

    if (!sec_decode_allowed(handle)) return DRV_FAIL;
    void *stock_fb = fb;
    if (fb) {
        pthread_mutex_lock(&g_lock);
        struct vdec_inst *inst = find_inst(handle);
        stock_fb = inst ? map_in(inst, fb) : NULL;
        pthread_mutex_unlock(&g_lock);
        if (!stock_fb) return DRV_FAIL;
    }
    return drv.vdec_stock.decode(handle, bitstream, stock_fb, flag);
}

/* Takes no frame buffer; output buffers come through the get callback. */
EXPORT u32 eVDecDrvDecodeEx(uptr handle, uptr bitstream, uptr a2, uptr a3) {
    if (!ready()) return DRV_FAIL;
    if (!stock_owns(handle)) return drv.vdec_v3a.decode_ex(handle, bitstream, a2, a3);

    if (!sec_decode_allowed(handle)) return DRV_FAIL;
    return drv.vdec_stock.decode_ex(handle, bitstream, a2, a3);
}

EXPORT u32 eVDecDrvGetParam(uptr handle, u32 type, void *in, void *out) {
    if (!ready()) return DRV_FAIL;
    if (!stock_owns(handle)) return drv.vdec_v3a.get_param(handle, type, in, out);

    u32 ret = drv.vdec_stock.get_param(handle, type, in, out);
    if (ret != DRV_OK || !out ||
        (type != VDEC_GET_DISP_FRAME_BUFFER && type != VDEC_GET_FREE_FRAME_BUFFER))
        return ret;

    void **fb = out;
    if (!*fb) return ret;
    pthread_mutex_lock(&g_lock);
    struct vdec_inst *inst = find_inst(handle);
    *fb = inst ? map_out(inst, *fb, type == VDEC_GET_FREE_FRAME_BUFFER) : NULL;
    pthread_mutex_unlock(&g_lock);
    return ret;
}

EXPORT u32 eVDecDrvSetParam(uptr handle, u32 type, void *in, void *out) {
    if (!ready()) return DRV_FAIL;
    if (!stock_owns(handle)) return drv.vdec_v3a.set_param(handle, type, in, out);
    if (type != VDEC_SET_CALLBACK || !in) return drv.vdec_stock.set_param(handle, type, in, out);

    uint64_t cb[CB_SLOTS];
    memcpy(cb, in, sizeof(cb));

    pthread_mutex_lock(&g_lock);
    struct vdec_inst *inst = find_inst(handle);
    if (inst) {
        inst->cb_arg0 = (uptr)cb[CB_ARG0];
        inst->cb_arg1 = (uptr)cb[CB_ARG1];
        inst->get_fb = (get_fb_fn)(uptr)cb[CB_GET_FB];
        if (inst->get_fb) cb[CB_GET_FB] = (uptr)get_fb_cb;
    }
    pthread_mutex_unlock(&g_lock);
    return drv.vdec_stock.set_param(handle, type, cb, out);
}

/* --- VENC --- */

EXPORT __attribute__((noinline)) u32 eVEncDrvQueryCapability(u32 type, void *in, void *out) {
    const void *ret_addr = __builtin_return_address(0);
    if (!ready()) return DRV_FAIL;
    if (called_from(RANGE_STOCK, ret_addr)) return drv.venc_query_stock(type, in, out);
    return drv.venc_query(type, in, out);
}

EXPORT u32 eVEncDrvCreate(uptr a0, uptr a1, uptr a2, uptr a3) {
    return ready() ? drv.venc_create(a0, a1, a2, a3) : DRV_FAIL;
}

EXPORT u32 eVEncDrvRelease(uptr a0, uptr a1, uptr a2, uptr a3) {
    return ready() ? drv.venc_release(a0, a1, a2, a3) : DRV_FAIL;
}

EXPORT u32 eVEncDrvInit(uptr a0, uptr a1, uptr a2, uptr a3) {
    return ready() ? drv.venc_init(a0, a1, a2, a3) : DRV_FAIL;
}

EXPORT u32 eVEncDrvDeInit(uptr a0, uptr a1, uptr a2, uptr a3) {
    return ready() ? drv.venc_deinit(a0, a1, a2, a3) : DRV_FAIL;
}

EXPORT u32 eVEncDrvEncode(uptr a0, uptr a1, uptr a2, uptr a3, uptr a4) {
    return ready() ? drv.venc_encode(a0, a1, a2, a3, a4) : DRV_FAIL;
}

EXPORT u32 eVEncDrvGetParam(uptr a0, uptr a1, uptr a2, uptr a3) {
    return ready() ? drv.venc_get_param(a0, a1, a2, a3) : DRV_FAIL;
}

EXPORT u32 eVEncDrvSetParam(uptr a0, uptr a1, uptr a2, uptr a3) {
    return ready() ? drv.venc_set_param(a0, a1, a2, a3) : DRV_FAIL;
}
