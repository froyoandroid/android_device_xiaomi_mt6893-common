// compat_core.cpp -- midware 3.0 backend.
// Every ioctl number / struct below comes from mdw30_uapi.h (midware/3.0/mdw_ioctl.h,
// sizes static_asserted). Behaviour notes reference the midware 3.0 kernel sources
// (mdw_mem.c, mdw_hs.c, mdw_util.c).
#include "compat_core.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <linux/dma-buf.h>
#include <cutils/properties.h>

namespace apucompat {

int g_verbose = 1;

void init_log_props() {
    g_verbose = property_get_int32("vendor.debug.apusys_compat.log", 1);
}

CoreBackend *CoreBackend::get() {
    static CoreBackend *inst = new CoreBackend();  // never destroyed (process-lifetime session)
    return inst;
}

CoreBackend::CoreBackend() {
    init_log_props();
    fd_ = open("/dev/apusys", O_RDWR | O_SYNC | O_CLOEXEC);
    if (fd_ < 0) {
        APC_E("open /dev/apusys fail: %s", strerror(errno));
        return;
    }
    handshake();
}

void CoreBackend::handshake() {
    union mdw_hs_args a;
    memset(&a, 0, sizeof(a));
    a.in.op = MDW_HS_IOCTL_OP_BASIC;
    if (ioctl(fd_, APU_MDW_IOCTL_HANDSHAKE, &a)) {
        APC_E("HS BASIC fail: %s", strerror(errno));
        return;
    }
    hs_.version = a.out.basic.version;
    hs_.dev_bitmask = a.out.basic.dev_bitmask;
    hs_.mem_bitmask = a.out.basic.mem_bitmask;
    for (int t = 0; t < 64; t++) {
        if (!(hs_.dev_bitmask & (1ULL << t))) continue;
        memset(&a, 0, sizeof(a));
        a.in.op = MDW_HS_IOCTL_OP_DEV;
        a.in.dev.type = (uint32_t)t;
        if (ioctl(fd_, APU_MDW_IOCTL_HANDSHAKE, &a)) {
            APC_W("HS DEV(%d) fail: %s", t, strerror(errno));
            continue;
        }
        hs_.dev_num[t] = a.out.dev.num;
    }
    if (hs_.mem_bitmask & (1ULL << MDW_MEM_TYPE_VLM)) {
        memset(&a, 0, sizeof(a));
        a.in.op = MDW_HS_IOCTL_OP_MEM;
        a.in.mem.type = MDW_MEM_TYPE_VLM;
        if (ioctl(fd_, APU_MDW_IOCTL_HANDSHAKE, &a) == 0) {
            hs_.vlm_start = a.out.mem.start;
            hs_.vlm_size = a.out.mem.size;
        } else {
            APC_W("HS MEM(VLM) fail: %s", strerror(errno));
        }
    }
    hs_.ok = true;
    APC_I("midware ver=%llu dev_mask=0x%llx mem_mask=0x%llx mdla=%u vpu=%u edma=%u vlm=0x%llx/0x%x",
          (unsigned long long)hs_.version, (unsigned long long)hs_.dev_bitmask,
          (unsigned long long)hs_.mem_bitmask, hs_.dev_num[2], hs_.dev_num[3], hs_.dev_num[4],
          (unsigned long long)hs_.vlm_start, hs_.vlm_size);
}

int CoreBackend::mem_ioctl(union mdw_mem_args *a, const char *what) {
    if (fd_ < 0) return -ENODEV;
    if (ioctl(fd_, APU_MDW_IOCTL_MEM, a)) {
        int e = errno;
        APC_E("MEM %s fail: %s", what, strerror(e));
        return -e;
    }
    return 0;
}

void CoreBackend::reg(MemRec *r) {
    std::lock_guard<std::mutex> l(mu_);
    by_fd_[r->k.fd] = r;
    if (r->k.va) by_va_[(uintptr_t)r->k.va] = r;
}

MemRec *CoreBackend::unreg_fd(int fd) {
    std::lock_guard<std::mutex> l(mu_);
    auto it = by_fd_.find(fd);
    if (it == by_fd_.end()) return nullptr;
    MemRec *r = it->second;
    by_fd_.erase(it);
    if (r->k.va) {
        auto v = by_va_.find((uintptr_t)r->k.va);
        if (v != by_va_.end() && v->second == r) by_va_.erase(v);
    }
    return r;
}

KMem *CoreBackend::lookup_fd(int fd) {
    std::lock_guard<std::mutex> l(mu_);
    auto it = by_fd_.find(fd);
    return it == by_fd_.end() ? nullptr : &it->second->k;
}

KMem *CoreBackend::lookup_iova(uint32_t iova) {
    std::lock_guard<std::mutex> l(mu_);
    for (auto &e : by_fd_) {
        MemRec *r = e.second;
        if (r->k.iova && iova >= r->k.iova && (uint64_t)iova < (uint64_t)r->k.iova + r->k.size)
            return &r->k;
    }
    return nullptr;
}

KMem *CoreBackend::lookup_va(const void *va) {
    std::lock_guard<std::mutex> l(mu_);
    uintptr_t p = (uintptr_t)va;
    auto it = by_va_.upper_bound(p);
    if (it == by_va_.begin()) return nullptr;
    --it;
    MemRec *r = it->second;
    uint32_t len = r->map_len ? r->map_len : r->k.size;
    if (p >= it->first && p < it->first + len) return &r->k;
    return nullptr;
}

// MEM ALLOC(MAIN) -> dma-buf fd (kernel heap mtk_mm if cacheable else mtk_mm-uncached, with kernel
// vmap so it can be a cmdbuf/exec_info), mmap(fd), MEM MAP(F_32BIT) -> 32-bit APU iova.
int CoreBackend::alloc_kmem(uint32_t size, uint32_t align, bool cached, KMem *out) {
    if (!out || !size) return -EINVAL;
    union mdw_mem_args a;
    memset(&a, 0, sizeof(a));
    a.in.op = MDW_MEM_IOCTL_ALLOC;
    a.in.alloc.type = MDW_MEM_TYPE_MAIN;
    a.in.alloc.size = size;
    a.in.alloc.align = align;
    a.in.alloc.flags = cached ? F_MDW_MEM_CACHEABLE : 0;
    int ret = mem_ioctl(&a, "ALLOC");
    if (ret) return ret;
    int fd = (int)a.out.alloc.handle;

    void *va = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (va == MAP_FAILED) {
        ret = -errno;
        APC_E("mmap(fd=%d size=%u) fail: %s", fd, size, strerror(-ret));
        goto free_mem;
    }

    memset(&a, 0, sizeof(a));
    a.in.op = MDW_MEM_IOCTL_MAP;
    a.in.map.handle = (uint64_t)fd;
    a.in.map.size = size;
    a.in.map.flags = F_MDW_MEM_32BIT;
    ret = mem_ioctl(&a, "MAP");
    if (ret) goto unmap_cpu;
    if (a.out.map.device_va >> 32)
        APC_V("fd=%d device va 0x%llx (APU bank above 4 GiB, low 32 bits used)", fd,
              (unsigned long long)a.out.map.device_va);
    {
        MemRec *r = new MemRec();
        r->k.fd = fd;
        r->k.handle = (uint64_t)fd;
        r->k.iova = (uint32_t)a.out.map.device_va;
        r->dva = a.out.map.device_va;
        r->k.size = size;
        r->k.va = va;
        r->k.flags = KMEM_F_KALLOC | (cached ? KMEM_F_CACHED : 0);
        r->cached = cached;
        r->map_len = size;
        reg(r);
        *out = r->k;
    }
    APC_V("fd=%d va=%p iova=0x%x size=%u align=%u cached=%d", fd, va, out->iova, size, align, cached);
    return 0;

unmap_cpu:
    munmap(va, size);
free_mem:
    memset(&a, 0, sizeof(a));
    a.in.op = MDW_MEM_IOCTL_FREE;
    a.in.free.handle = (uint64_t)fd;
    mem_ioctl(&a, "FREE");
    close(fd);
    return ret;
}

// MEM UNMAP -> munmap -> MEM FREE (fd must still be open) -> close.
void CoreBackend::free_kmem(KMem *m) {
    if (!m) return;
    int fd = m->fd;
    MemRec *r = unreg_fd(fd);
    if (!r) {
        APC_E("unknown fd %d", fd);
        return;
    }
    if (r->imported) {  // wrong entry point, still release correctly
        reg(r);
        unimport_kmem(&r->k);
        return;
    }
    union mdw_mem_args a;
    memset(&a, 0, sizeof(a));
    a.in.op = MDW_MEM_IOCTL_UNMAP;
    a.in.unmap.handle = (uint64_t)fd;
    a.in.unmap.device_va = r->dva;
    mem_ioctl(&a, "UNMAP");
    if (r->k.va && r->map_len) munmap(r->k.va, r->map_len);
    memset(&a, 0, sizeof(a));
    a.in.op = MDW_MEM_IOCTL_FREE;
    a.in.free.handle = (uint64_t)fd;
    mem_ioctl(&a, "FREE");
    close(fd);
    APC_V("fd=%d iova=0x%x size=%u freed", fd, r->k.iova, r->k.size);
    delete r;
}

// 1.1 MEM_IMPORT/MEM_MAP equivalent: dup(fd) so the caller can close theirs, MEM MAP(F_32BIT),
// then a CPU mapping (best effort: va stays NULL if the buffer cannot be mmapped).
int CoreBackend::import_kmem(int share_fd, uint32_t size, KMem *out) {
    if (!out || share_fd < 0) return -EINVAL;
    int fd = fcntl(share_fd, F_DUPFD_CLOEXEC, 0);
    if (fd < 0) {
        int e = errno;
        APC_E("dup(%d) fail: %s", share_fd, strerror(e));
        return -e;
    }
    off_t buf_len = lseek(fd, 0, SEEK_END);
    if (buf_len > 0) lseek(fd, 0, SEEK_SET);
    if (!size && buf_len > 0) size = (uint32_t)buf_len;

    union mdw_mem_args a;
    memset(&a, 0, sizeof(a));
    a.in.op = MDW_MEM_IOCTL_MAP;
    a.in.map.handle = (uint64_t)fd;
    a.in.map.size = size;
    a.in.map.flags = F_MDW_MEM_32BIT;
    int ret = mem_ioctl(&a, "MAP(import)");
    if (ret) {
        close(fd);
        return ret;
    }
    uint64_t dva = a.out.map.device_va;
    void *va = nullptr;
    uint32_t map_len = size;
    if (map_len) {
        va = mmap(nullptr, map_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (va == MAP_FAILED) {
            APC_W("import fd=%d: mmap(%u) fail (%s), no CPU va", share_fd, map_len, strerror(errno));
            va = nullptr;
            map_len = 0;
        }
    }
    MemRec *r = new MemRec();
    r->k.fd = fd;
    r->k.handle = (uint64_t)fd;
    r->k.iova = (uint32_t)dva;
    r->dva = dva;
    r->k.size = size;
    r->k.va = va;
    r->imported = true;
    r->map_len = map_len;
    reg(r);
    *out = r->k;
    APC_V("share_fd=%d -> fd=%d va=%p iova=0x%x size=%u (buf_len=%lld)", share_fd, fd, va, out->iova,
          size, (long long)buf_len);
    return 0;
}

int CoreBackend::unimport_kmem(KMem *m) {
    if (!m) return -EINVAL;
    int fd = m->fd;
    MemRec *r = unreg_fd(fd);
    MemRec tmp;
    bool own = r != nullptr;
    if (!r) {  // called from free_kmem after unreg
        tmp.k = *m;
        tmp.imported = true;
        tmp.map_len = m->va ? m->size : 0;
        r = &tmp;
    }
    if (r->k.va && r->map_len) munmap(r->k.va, r->map_len);
    union mdw_mem_args a;
    memset(&a, 0, sizeof(a));
    a.in.op = MDW_MEM_IOCTL_UNMAP;
    a.in.unmap.handle = (uint64_t)fd;
    a.in.unmap.device_va = r->dva;
    int ret = mem_ioctl(&a, "UNMAP(import)");
    close(fd);
    APC_V("fd=%d iova=0x%x unimported ret=%d", fd, r->k.iova, ret);
    if (own) delete r;
    return ret;
}

// 3.0 MEM FLUSH/INVALIDATE return -EINVAL (mdw_mem.c), so cache maintenance goes through the
// dma-buf: flush = SYNC_END|RW (end_cpu_access, clean for device), invalidate = SYNC_START|RW
// (begin_cpu_access). Same flags lyriq libapu_mdw uses (7 / 3).
int CoreBackend::sync_kmem(int fd, bool invalidate) {
    struct dma_buf_sync s;
    s.flags = (invalidate ? DMA_BUF_SYNC_START : DMA_BUF_SYNC_END) | DMA_BUF_SYNC_RW;
    if (ioctl(fd, DMA_BUF_IOCTL_SYNC, &s)) {
        int e = errno;
        APC_E("DMA_BUF_IOCTL_SYNC(fd=%d, %s) fail: %s", fd, invalidate ? "invalidate" : "flush", strerror(e));
        return -e;
    }
    return 0;
}

int CoreBackend::set_power(uint32_t type, uint32_t idx, uint32_t boost) {
    if (fd_ < 0) return -ENODEV;
    union mdw_util_args a;
    memset(&a, 0, sizeof(a));
    a.in.op = MDW_UTIL_IOCTL_SETPOWER;
    a.in.power.dev_type = type;
    a.in.power.core_idx = idx;
    a.in.power.boost = boost;
    if (ioctl(fd_, APU_MDW_IOCTL_UTIL, &a)) {
        int e = errno;
        APC_E("UTIL SETPOWER(%u,%u,%u) fail: %s", type, idx, boost, strerror(e));
        return -e;
    }
    return 0;
}

// UTIL UCMD: handle is a plain user pointer, kernel copies in and back out, runs on core 0 only.
int CoreBackend::ucmd(uint32_t type, void *va, uint32_t size) {
    if (fd_ < 0) return -ENODEV;
    if (!va || !size) return -EINVAL;
    union mdw_util_args a;
    memset(&a, 0, sizeof(a));
    a.in.op = MDW_UTIL_IOCTL_UCMD;
    a.in.ucmd.dev_type = type;
    a.in.ucmd.size = size;
    a.in.ucmd.handle = (uint64_t)(uintptr_t)va;
    if (ioctl(fd_, APU_MDW_IOCTL_UTIL, &a)) {
        int e = errno;
        APC_E("UTIL UCMD(type=%u size=%u) fail: %s", type, size, strerror(e));
        return -e;
    }
    return 0;
}

void CoreBackend::set_name(int fd, const char *name) {
#ifdef DMA_BUF_SET_NAME_B
    ioctl(fd, DMA_BUF_SET_NAME_B, name);
#else
    (void)fd;
    (void)name;
#endif
}

}  // namespace apucompat
