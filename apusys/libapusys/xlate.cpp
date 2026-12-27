// xlate.cpp -- apusys 1.1 command buffer -> APU midware 3.0 CMD translator.
//
// Input : the 1.1 command buffer stock libapusys/libneuron_runtime build (apu_cmd.h layout,
//         magic 0x3d2070ece309c231) in a core-registered KMem.
// Output: one 240-byte APU_MDW_IOCTL_CMD (op RUN) with subcmd_infos[], cmdbuf descriptors,
//         a zeroed+filled n*n adj matrix and an exec_info buffer; DEL right after RUN;
//         wait = poll(sync_file) then 1.1 results are written back into the 1.1 buffer.
//
// Per-device payload (from the stock 4.19 drivers and the 6.12 kernel_device_modules drivers):
//   VPU  : 1.1 cb info == struct vpu_request (0xb70 B). Layout identical in vpu/4.0 and vpu/4.5.
//          3.0 cmdbuf[0] = copy of it (size must be exactly 0xb70). Copied back after completion.
//   MDLA : 1.1 cb info == struct mdla_run_cmd_sync; code at APU address mva+offset (4.19 old_arch 2.1
//          used apusys_mem_query_kva(mva+offset)). 6.12 v1_x runs cmdbufs[1].kva + cd->offset and
//          ignores mva -> cmdbuf[0] = copy of run_cmd_sync with offset/mva patched, cmdbuf[1] = the
//          code buffer (whole KALLOC buffer, offset kept) or a scratch copy of count*0x1C0 bytes.
//          Dual-core 1.1 subcmds (apu_mdla_hdr dual0/dual1) -> two 3.0 subcmds with one pack id.
//   EDMA : 1.1 cb info == struct edma_ext (21 B packed, identical in 4.19/6.12); descriptors at
//          reg_addr. 6.12 driver rewrites reg_addr = iova(cmdbufs[1]) -> cmdbuf[1] = descriptor
//          block (whole buffer if reg_addr is its start, else scratch copy).
//   other: single cmdbuf = copy of the cb info.
//
// Kernel hazard guards (midware 3.0 and the ap plat):
//   adj_matrix always non-NULL; 1 <= n <= 63; type < 32 and registered; pack_id / vlm_ctx_id < 64;
//   priority < 32; boost <= 100; exec_info buffer exactly 32 + 44*n (kernel writes n entries
//   unchecked); every cmdbuf a KALLOC buffer of this session with exact size; DAG only (no
//   self/back-edge cycles: the ap plat would never schedule them).

#include <errno.h>
#include <inttypes.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include <condition_variable>
#include <mutex>
#include <vector>

#include "mdw30_uapi.h"
#include "xlate.h"

#ifndef XLATE_HOST_TEST
#include <android/log.h>
#include <cutils/properties.h>
#endif

#define XLATE_HIDDEN __attribute__((visibility("hidden")))

namespace apucompat {

XLATE_HIDDEN int g_xlate_strict = 0;

namespace {

// ------------------------------------------------------------------------------------------
// logging
// ------------------------------------------------------------------------------------------
int log_level() {
    static int lvl = -1;
    if (lvl < 0) {
#ifdef XLATE_HOST_TEST
        const char *e = getenv("XLATE_LOG");
        lvl = e ? atoi(e) : 1;
#else
        lvl = property_get_int32("vendor.debug.apusys_compat.log", 1);
#endif
    }
    return lvl;
}

enum { L_ERR = 0, L_WARN = 1, L_INFO = 1, L_DBG = 2 };

__attribute__((format(printf, 2, 3))) void xlog(int lvl, const char *fmt, ...) {
    if (lvl > L_ERR && log_level() < lvl) return;
    va_list ap;
    va_start(ap, fmt);
#ifdef XLATE_HOST_TEST
    fprintf(stderr, "[xlate%c] ", lvl == L_ERR ? 'E' : lvl == L_DBG ? 'D' : 'I');
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
#else
    __android_log_vprint(lvl == L_ERR ? ANDROID_LOG_ERROR : lvl == L_DBG ? ANDROID_LOG_DEBUG
                                                                         : ANDROID_LOG_INFO,
                         "apusys_compat", fmt, ap);
#endif
    va_end(ap);
}
#define XE(fmt, ...) xlog(L_ERR, "xlate %s: " fmt, __func__, ##__VA_ARGS__)
#define XI(fmt, ...) xlog(L_INFO, "xlate %s: " fmt, __func__, ##__VA_ARGS__)
#define XD(fmt, ...) xlog(L_DBG, "xlate %s: " fmt, __func__, ##__VA_ARGS__)

void hexdump(const char *what, const void *p, uint32_t len) {
    if (log_level() < L_DBG || !p) return;
    const uint8_t *b = (const uint8_t *)p;
    if (len > 1024) len = 1024;
    char line[128];
    for (uint32_t i = 0; i < len; i += 16) {
        int n = snprintf(line, sizeof(line), "%s +%04x:", what, i);
        for (uint32_t j = i; j < i + 16 && j < len && n < (int)sizeof(line) - 4; j++)
            n += snprintf(line + n, sizeof(line) - n, " %02x", b[j]);
        xlog(L_DBG, "%s", line);
    }
}


// ------------------------------------------------------------------------------------------
// 1.1 command buffer layout (apu_cmd.h, packed, little endian)
// ------------------------------------------------------------------------------------------
constexpr uint64_t kMagic = 0x3d2070ece309c231ULL;
constexpr uint32_t kFdMap = 1u << 31;
constexpr uint32_t kHdrSize = 0x30;   // apu_cmd_hdr incl. scofs[0]
constexpr uint32_t kScHdrSize = 0x28; // apu_sc_hdr_cmn
constexpr uint32_t kVpuReqSize = 0xb70;
constexpr uint32_t kMdlaCmdSize = 0x1c0;
constexpr uint32_t kMaxSc = 63;

enum { DEV_SAMPLE = 1, DEV_MDLA = 2, DEV_VPU = 3, DEV_EDMA = 4 };

#pragma pack(push, 1)
struct CmdHdr {
    uint64_t magic, uid;
    uint8_t version, priority;
    uint16_t hard_limit, soft_limit, pid;
    uint64_t flags;
    uint32_t num_sc, ofs_scr_list, ofs_pdr_cnt_list, scofs0;
};
struct ScHdr {
    uint32_t type, driver_time, ip_time, suggest_time, bandwidth, tcm_usage;
    uint8_t tcm_force, boost_val, pack_id, reserved;
    uint32_t mem_ctx, cb_info_size, ofs_cb_info;
};
struct FenceHdr {
    uint64_t fd;
    uint32_t total_time, status;
};
#pragma pack(pop)
static_assert(sizeof(CmdHdr) == kHdrSize, "hdr");
static_assert(sizeof(ScHdr) == kScHdrSize, "sc hdr");
static_assert(sizeof(FenceHdr) == 16, "fence");

// mdla_run_cmd_sync (4.19 old_arch 2.1 == 6.12 v1_x)
constexpr uint32_t kMdlaMvaOfs = 12, kMdlaOffsetOfs = 16, kMdlaCountOfs = 20, kMdlaInfoMin = 28;
// edma_ext (packed)
constexpr uint32_t kEdmaCountOfs = 8, kEdmaRegOfs = 12, kEdmaInfoMin = 21;

inline uint32_t rd32(const void *p) { uint32_t v; memcpy(&v, p, 4); return v; }
inline void wr32(void *p, uint32_t v) { memcpy(p, &v, 4); }

// One translated subcmd: scratch cmdbufs plus where results go back.
struct ScJob {
    uint32_t type = 0;
    uint32_t hdr_ofs = 0;          // sc hdr offset in the 1.1 buffer
    uint8_t *cb_dst = nullptr;     // original cb info location (CPU)
    uint32_t cb_size = 0;
    KMem info{};                   // scratch copy of the cb info (cmdbuf[0])
    bool info_owned = false;
    KMem code{};                   // cmdbuf[1] (MDLA code / EDMA descriptors) if scratch
    bool code_owned = false;
    uint32_t mdla_orig_offset = 0, mdla_orig_mva = 0;
    uint32_t edma_orig_reg = 0;
    mdw_subcmd_cmdbuf cbs[2]{};
    uint32_t ncb = 0;
};

}  // namespace

struct Job {
    KMem *cmd = nullptr;
    int fence = -1;
    uint32_t n = 0;
    uint32_t fence_ofs = 0;
    uint32_t timeout_ms = 30000;
    KMem exec{};
    bool exec_owned = false;
    std::vector<ScJob> sc;
    struct timespec t0{};
    bool gated = false;
};

namespace {


// Concurrent 1.1 commands from different threads (AISA + AIGA) hang the MDLA cores when both run
// at once; serialize submit..wait across the process. Owned by a Job, released in release().
std::mutex g_gate_mu;
std::condition_variable g_gate_cv;
bool g_gate_busy = false;
void gate_take() {
    std::unique_lock<std::mutex> l(g_gate_mu);
    g_gate_cv.wait(l, [] { return !g_gate_busy; });
    g_gate_busy = true;
}
void gate_give() {
    { std::lock_guard<std::mutex> l(g_gate_mu); g_gate_busy = false; }
    g_gate_cv.notify_one();
}

void release(Backend &be, Job *j) {
    for (auto &s : j->sc) {
        if (s.info_owned) be.free_kmem(&s.info);
        if (s.code_owned) be.free_kmem(&s.code);
    }
    if (j->exec_owned) be.free_kmem(&j->exec);
    if (j->fence >= 0) close(j->fence);
    if (j->gated) gate_give();
    delete j;
}

// cmdbuf[1] for MDLA/EDMA: a whole KALLOC buffer of this session containing iova, else a scratch copy.
int attach_by_iova(Backend &be, uint32_t iova, uint32_t want_len, KMem *out, bool *owned,
                   uint32_t *new_ofs) {
    KMem *k = be.lookup_iova(iova);
    if (!k) {
        XE("no registered buffer holds iova 0x%x", iova);
        return -EINVAL;
    }
    uint32_t rel = iova - k->iova;
    if (k->flags & KMEM_F_KALLOC) {
        *out = *k;
        *owned = false;
        *new_ofs = rel;
        return 0;
    }
    if (!k->va) {
        XE("iova 0x%x in imported buffer fd=%d without CPU mapping", iova, k->fd);
        return -EINVAL;
    }
    uint32_t len = k->size - rel;
    if (want_len && want_len < len) len = want_len;
    int ret = be.alloc_kmem(len, 0, false, out);
    if (ret) return ret;
    memcpy(out->va, (uint8_t *)k->va + rel, len);
    *owned = true;
    *new_ofs = 0;
    XD("iova 0x%x copied %u B from fd=%d into scratch fd=%d", iova, len, k->fd, out->fd);
    return 0;
}

int build_sc(Backend &be, Job *j, uint8_t *base, uint32_t total, uint32_t idx, ScJob &s) {
    uint32_t scofs = rd32(base + 0x2c + 4 * idx);
    if (scofs + kScHdrSize > total) return -EINVAL;
    ScHdr h;
    memcpy(&h, base + scofs, sizeof(h));
    s.type = h.type;
    s.hdr_ofs = scofs;
    s.cb_size = h.cb_info_size;
    if (h.type == 0 || h.type >= 32 || !(be.dev_mask() & (1ULL << h.type))) {
        XE("sc%u: device type %u not available (mask 0x%llx)", idx, h.type,
           (unsigned long long)be.dev_mask());
        return -ENODEV;
    }
    if (!h.cb_info_size) return -EINVAL;
    if (h.ofs_cb_info & kFdMap) {
        KMem *k = be.lookup_fd((int)(h.ofs_cb_info & ~kFdMap));
        if (!k || !k->va || k->size < h.cb_info_size) {
            XE("sc%u: cb fd %u unknown/unmapped/short", idx, h.ofs_cb_info & ~kFdMap);
            return -EINVAL;
        }
        s.cb_dst = (uint8_t *)k->va;
    } else {
        if ((uint64_t)h.ofs_cb_info + h.cb_info_size > total) return -EINVAL;
        s.cb_dst = base + h.ofs_cb_info;
    }
    if (h.type == DEV_VPU && h.cb_info_size != kVpuReqSize)
        XE("sc%u: VPU cb size 0x%x != vpu_request 0x%x", idx, h.cb_info_size, kVpuReqSize);

    int ret = be.alloc_kmem(h.cb_info_size, 0, false, &s.info);
    if (ret) return ret;
    s.info_owned = true;
    memcpy(s.info.va, s.cb_dst, h.cb_info_size);
    s.cbs[0].handle = (uint64_t)s.info.fd;
    s.cbs[0].size = s.info.size;
    s.cbs[0].direction = MDW_CB_BIDIRECTIONAL;
    s.ncb = 1;

    uint8_t *ci = (uint8_t *)s.info.va;
    if (h.type == DEV_MDLA) {
        if (h.cb_info_size < kMdlaInfoMin) return -EINVAL;
        s.mdla_orig_mva = rd32(ci + kMdlaMvaOfs);
        s.mdla_orig_offset = rd32(ci + kMdlaOffsetOfs);
        uint32_t count = rd32(ci + kMdlaCountOfs);
        uint32_t code_iova = s.mdla_orig_mva + s.mdla_orig_offset;
        uint32_t new_ofs = 0;
        ret = attach_by_iova(be, code_iova, count * kMdlaCmdSize, &s.code, &s.code_owned, &new_ofs);
        if (ret) return ret;
        wr32(ci + kMdlaOffsetOfs, new_ofs);
        wr32(ci + kMdlaMvaOfs, s.code.iova);
        s.cbs[1].handle = (uint64_t)s.code.fd;
        s.cbs[1].size = s.code.size;
        s.cbs[1].direction = MDW_CB_IN;
        s.ncb = 2;
        XI("sc%u MDLA mva 0x%x+0x%x cnt %u -> cb1 fd=%d size=%u ofs=0x%x%s", idx, s.mdla_orig_mva,
           s.mdla_orig_offset, count, s.code.fd, s.code.size, new_ofs, s.code_owned ? " (copy)" : "");
    } else if (h.type == DEV_EDMA) {
        if (h.cb_info_size < kEdmaInfoMin) return -EINVAL;
        s.edma_orig_reg = rd32(ci + kEdmaRegOfs);
        uint32_t new_ofs = 0;
        ret = attach_by_iova(be, s.edma_orig_reg, 0, &s.code, &s.code_owned, &new_ofs);
        if (ret) return ret;
        if (new_ofs && !s.code_owned) {
            // kernel rewrites reg_addr to cmdbuf[1] start: need the block at offset 0
            KMem src = s.code;
            ret = be.alloc_kmem(src.size - new_ofs, 0, false, &s.code);
            if (ret) return ret;
            memcpy(s.code.va, (uint8_t *)src.va + new_ofs, src.size - new_ofs);
            s.code_owned = true;
        }
        s.cbs[1].handle = (uint64_t)s.code.fd;
        s.cbs[1].size = s.code.size;
        s.cbs[1].direction = MDW_CB_BIDIRECTIONAL;
        s.ncb = 2;
        XI("sc%u EDMA reg 0x%x cnt %u -> cb1 fd=%d size=%u", idx, s.edma_orig_reg,
           rd32(ci + kEdmaCountOfs), s.code.fd, s.code.size);
    } else {
        XI("sc%u type %u cb %u B", idx, h.type, h.cb_info_size);
    }
    return 0;
}

void write_back(Job *j, int status) {
    uint8_t *base = (uint8_t *)j->cmd->va;
    const mdw_cmd_exec_info *ce = (const mdw_cmd_exec_info *)j->exec.va;
    const mdw_subcmd_exec_info *se = (const mdw_subcmd_exec_info *)(ce + 1);
    uint64_t sc_rets = ce ? ce->sc_rets : 0;
    for (uint32_t i = 0; i < j->n; i++) {
        ScJob &s = j->sc[i];
        uint8_t *ci = (uint8_t *)s.info.va;
        if (s.type == DEV_MDLA) {  // restore the caller's addressing
            wr32(ci + kMdlaOffsetOfs, s.mdla_orig_offset);
            wr32(ci + kMdlaMvaOfs, s.mdla_orig_mva);
        } else if (s.type == DEV_EDMA) {
            wr32(ci + kEdmaRegOfs, s.edma_orig_reg);
            if (s.code_owned) {  // descriptors may carry status
                KMem *k = nullptr;
                (void)k;
            }
        }
        memcpy(s.cb_dst, ci, s.cb_size);
        if (ce) {
            ScHdr *h = (ScHdr *)(base + s.hdr_ofs);
            h->driver_time = se[i].driver_time;
            h->ip_time = se[i].ip_time;
            h->bandwidth = se[i].bw;
            h->tcm_usage = se[i].tcm_usage;
            if (se[i].ret) XE("sc%u type %u ret %d", i, s.type, se[i].ret);
        }
    }
    CmdHdr *hdr = (CmdHdr *)base;
    uint64_t st = status;
    if (!st && (sc_rets || (ce && ce->ret))) st = 2;  // HWERROR
    hdr->flags = (hdr->flags & ~(0xFULL << 2)) | (st << 2);
    FenceHdr *f = (FenceHdr *)(base + j->fence_ofs);
    struct timespec t1;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    uint64_t us = ce && ce->total_us ? ce->total_us
                                     : (uint64_t)(t1.tv_sec - j->t0.tv_sec) * 1000000ULL +
                                           (t1.tv_nsec - j->t0.tv_nsec) / 1000;
    f->total_time = (uint32_t)us;
    f->status = (uint32_t)st;
}

}  // namespace

int submit(Backend &be, KMem *cmd, bool async, Job **out) {
    if (out) *out = nullptr;
    if (!cmd || !cmd->va || cmd->size < kHdrSize) return -EINVAL;
    uint8_t *base = (uint8_t *)cmd->va;
    CmdHdr hdr;
    memcpy(&hdr, base, sizeof(hdr));
    if (hdr.magic != kMagic || hdr.version != 1 || !hdr.num_sc || hdr.num_sc > kMaxSc ||
        hdr.priority >= 32) {
        XE("bad 1.1 cmd: magic 0x%llx ver %u n %u prio %u", (unsigned long long)hdr.magic,
           hdr.version, hdr.num_sc, hdr.priority);
        return -EINVAL;
    }
    const uint32_t n = hdr.num_sc;
    const uint32_t fence_ofs = 0x2c + 4 * n;
    if (fence_ofs + 16 > cmd->size || hdr.ofs_scr_list >= cmd->size) return -EINVAL;
    hexdump("cmd", base, cmd->size);

    Job *j = new Job();
    j->cmd = cmd;
    j->n = n;
    j->fence_ofs = fence_ofs;
    j->timeout_ms = hdr.hard_limit ? hdr.hard_limit : 30000;
    j->sc.resize(n);
    gate_take();
    j->gated = true;
    clock_gettime(CLOCK_MONOTONIC, &j->t0);

    int ret = 0;
    std::vector<uint8_t> adj(n * n, 0);
    std::vector<uint8_t> infos(n * MDW_SUBCMD_INFO_V2_SIZE, 0);
    for (uint32_t i = 0; i < n && !ret; i++) ret = build_sc(be, j, base, cmd->size, i, j->sc[i]);
    if (ret) goto fail;

    {  // successors -> adj[pred*n + succ]
        uint32_t p = hdr.ofs_scr_list;
        for (uint32_t i = 0; i < n; i++) {
            if (p + 4 > cmd->size) { ret = -EINVAL; goto fail; }
            uint32_t cnt = rd32(base + p);
            p += 4;
            if (cnt > n || p + 4 * cnt > cmd->size) { ret = -EINVAL; goto fail; }
            for (uint32_t k = 0; k < cnt; k++) {
                uint32_t s = rd32(base + p + 4 * k);
                if (s < n && s != i) adj[i * n + s] = 1;
            }
            p += 4 * cnt;
        }
    }

    for (uint32_t i = 0; i < n; i++) {
        ScJob &s = j->sc[i];
        ScHdr h;
        memcpy(&h, base + s.hdr_ofs, sizeof(h));
        mdw_subcmd_info si;
        memset(&si, 0, sizeof(si));
        si.type = h.type;
        si.suggest_time = h.suggest_time;
        // 1.1 handed every subcmd of a command the TCM it asked for (tcm_usage, or the whole VLM
        // when tcm_force). 3.0 only sets up a reviser context when vlm_ctx_id != 0, and
        // subcmds with the same id share it, so give the whole command one context.
        {
            uint32_t usage = h.tcm_usage;
            if (!usage && h.tcm_force) usage = be.vlm_size();
            si.vlm_usage = usage;
            si.vlm_force = h.tcm_force;
            si.vlm_ctx_id = usage ? ((h.mem_ctx && h.mem_ctx < 64) ? h.mem_ctx : 1) : 0;
            XI("sc%u type %u tcm_usage %u force %u mem_ctx %u -> vlm %u ctx %u", i, h.type,
               h.tcm_usage, h.tcm_force, h.mem_ctx, si.vlm_usage, si.vlm_ctx_id);
        }
        si.boost = h.boost_val == 0xff ? 100 : (h.boost_val > 100 ? 100 : h.boost_val);
        si.max_boost = 100;
        si.pack_id = h.pack_id < 64 ? h.pack_id : 0;
        si.driver_time = h.driver_time;
        si.ip_time = h.ip_time;
        si.bw = h.bandwidth;
        si.num_cmdbufs = s.ncb;
        si.cmdbufs = (uint64_t)(uintptr_t)s.cbs;
        memcpy(&infos[i * MDW_SUBCMD_INFO_V2_SIZE], &si, MDW_SUBCMD_INFO_V2_SIZE);
    }

    ret = be.alloc_kmem(sizeof(mdw_cmd_exec_info) + n * sizeof(mdw_subcmd_exec_info), 0, false,
                        &j->exec);
    if (ret) goto fail;
    j->exec_owned = true;
    memset(j->exec.va, 0, j->exec.size);

    {
        union mdw_cmd_args a;
        memset(&a, 0, sizeof(a));
        a.in.op = MDW_CMD_IOCTL_RUN;
        a.in.exec.uid = hdr.uid;
        a.in.exec.priority = hdr.priority;
        a.in.exec.hardlimit = hdr.hard_limit;
        // softlimit != 0 routes MDLA work to the mdla_rt queue, which times out on this platform
        a.in.exec.softlimit = 0;
        a.in.exec.power_save = (uint32_t)(hdr.flags & 1);
        a.in.exec.num_subcmds = n;
        a.in.exec.subcmd_infos = (uint64_t)(uintptr_t)infos.data();
        a.in.exec.adj_matrix = (uint64_t)(uintptr_t)adj.data();
        a.in.exec.fence = (uint64_t)-1;
        a.in.exec.exec_infos = (uint64_t)j->exec.fd;
        a.in.exec.u_pid = (uint32_t)getpid();
        if (ioctl(be.dev_fd(), APU_MDW_IOCTL_CMD_V2, &a) < 0) {
            ret = -errno;
            XE("CMD RUN fail: %s (n=%u)", strerror(-ret), n);
            goto fail;
        }
        j->fence = (int)a.out.exec.fence;
        XI("submitted n=%u id=%llu fence=%d async=%d", n, (unsigned long long)a.out.exec.id,
           j->fence, async);
    }

    if (hdr.flags & 2) {  // FENCE_EXEC: hand the caller its own sync_file
        FenceHdr *f = (FenceHdr *)(base + fence_ofs);
        f->fd = (uint64_t)dup(j->fence);
    }
    if (async) {
        if (out) *out = j;
        else return wait(be, j, -1);
        return 0;
    }
    return wait(be, j, -1);

fail:
    release(be, j);
    return ret;
}

int wait(Backend &be, Job *j, int timeout_ms) {
    if (!j) return -EINVAL;
    int to = timeout_ms < 0 ? (int)j->timeout_ms : timeout_ms;
    struct pollfd p = {j->fence, POLLIN, 0};
    int r;
    do {
        r = poll(&p, 1, to);
    } while (r < 0 && (errno == EINTR || errno == EAGAIN));
    int ret = 0, st = 0;
    if (r == 0) {
        ret = -ETIME;
        st = 1;
        XE("timeout after %d ms", to);
    } else if (r < 0 || (p.revents & (POLLERR | POLLNVAL))) {
        ret = -EINVAL;
        st = 2;
        XE("fence poll error r=%d revents=0x%x", r, p.revents);
    }
    if (!ret) {
        write_back(j, 0);
        const mdw_cmd_exec_info *ce = (const mdw_cmd_exec_info *)j->exec.va;
        XI("done ret=%lld sc_rets=0x%llx total_us=%llu", (long long)ce->ret,
           (unsigned long long)ce->sc_rets, (unsigned long long)ce->total_us);
        if (g_xlate_strict && (ce->ret || ce->sc_rets)) ret = -EIO;
    } else {
        CmdHdr *hdr = (CmdHdr *)j->cmd->va;
        hdr->flags = (hdr->flags & ~(0xFULL << 2)) | ((uint64_t)st << 2);
    }
    release(be, j);
    return ret;
}

}  // namespace apucompat
