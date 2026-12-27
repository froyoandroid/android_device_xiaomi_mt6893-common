// compat_core.h -- core backend of the libapusys compat library.
// Direct midware 3.0 ioctls on one process-wide /dev/apusys session.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <map>
#include <mutex>

#include <android/log.h>

// mdw30_uapi.h must come before xlate.h (same include guard as backend/apu_mdw30_uapi.h, so a
// later include of that header by xlate.h is a no-op and its device enum cannot clash with
// APUSYS_DEVICE_E from apusys_abi.h).
#include "mdw30_uapi.h"
#include "xlate.h"

class IApusysMem;
bool apc_check_cmd_valid(IApusysMem *cmdBuf);  // shared by apusysCmd/apusysEngine::checkCmdValid

#define APC_TAG "apusys_compat"

namespace apucompat {

extern int g_verbose;  // vendor.debug.apusys_compat.log (default 1)
void init_log_props();

}  // namespace apucompat

#define APC_E(fmt, ...) __android_log_print(ANDROID_LOG_ERROR, APC_TAG, "%s: " fmt, __func__, ##__VA_ARGS__)
#define APC_W(fmt, ...) __android_log_print(ANDROID_LOG_WARN, APC_TAG, "%s: " fmt, __func__, ##__VA_ARGS__)
#define APC_I(fmt, ...) __android_log_print(ANDROID_LOG_INFO, APC_TAG, "%s: " fmt, __func__, ##__VA_ARGS__)
#define APC_V(fmt, ...)                                                                          \
    do {                                                                                         \
        if (apucompat::g_verbose)                                                                \
            __android_log_print(ANDROID_LOG_DEBUG, APC_TAG, "%s: " fmt, __func__, ##__VA_ARGS__); \
    } while (0)

namespace apucompat {

// What the 3.0 handshake told us (cached once per process).
struct HsCache {
    bool     ok = false;
    uint64_t version = 0;
    uint64_t dev_bitmask = 0;
    uint64_t mem_bitmask = 0;
    uint32_t dev_num[64] = {};
    uint64_t vlm_start = 0;
    uint32_t vlm_size = 0;
};

// One registered kernel buffer. KMem first so a KMem* handed to xlate can be mapped back.
struct MemRec {
    KMem     k;
    bool     imported = false;  // dup'd foreign dma-buf (no MEM_ALLOC, never usable as cmdbuf)
    bool     cached = false;
    uint32_t map_len = 0;       // CPU mmap length (0 = not mapped)
    uint64_t dva = 0;           // full device VA from MAP (bank bits above 4 GiB kept for UNMAP)
};

class CoreBackend : public Backend {
public:
    static CoreBackend *get();  // process singleton; opens /dev/apusys + handshakes on first use

    // apucompat::Backend (xlate contract)
    int dev_fd() override { return fd_; }
    KMem *lookup_fd(int fd) override;
    KMem *lookup_va(const void *va) override;  // any address inside a CPU-mapped buffer
    int alloc_kmem(uint32_t size, uint32_t align, bool cached, KMem *out) override;
    void free_kmem(KMem *m) override;
    KMem *lookup_iova(uint32_t iova) override;
    uint64_t dev_mask() override { return hs_.ok ? hs_.dev_bitmask : ~0ULL; }
    uint32_t vlm_size() override { return hs_.ok ? hs_.vlm_size : 0; }

    // core-only helpers
    int import_kmem(int share_fd, uint32_t size, KMem *out);  // dup + MAP(32bit) + mmap
    int unimport_kmem(KMem *m);                               // munmap + UNMAP + close
    int sync_kmem(int fd, bool invalidate);                   // DMA_BUF_IOCTL_SYNC
    int set_power(uint32_t type, uint32_t idx, uint32_t boost);
    int ucmd(uint32_t type, void *va, uint32_t size);
    void set_name(int fd, const char *name);

    const HsCache &hs() const { return hs_; }
    bool ok() const { return fd_ >= 0; }

private:
    CoreBackend();
    void handshake();
    int mem_ioctl(union mdw_mem_args *a, const char *what);
    void reg(MemRec *r);
    MemRec *unreg_fd(int fd);

    int fd_ = -1;
    HsCache hs_;
    std::mutex mu_;
    std::map<int, MemRec *> by_fd_;
    std::map<uintptr_t, MemRec *> by_va_;  // key = va start
};

}  // namespace apucompat
