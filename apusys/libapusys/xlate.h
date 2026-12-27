// xlate.h -- interface between the core (libapusys engine/mem, owns /dev/apusys) and the
// apusys 1.1 command buffer -> midware 3.0 CMD translator.
#pragma once
#include <stdint.h>

namespace apucompat {

enum : uint32_t {
    KMEM_F_KALLOC = 1u << 0,  // from 3.0 MEM ALLOC on dev_fd(); fd = ALLOC's dma-buf fd; size = exact ALLOC size
    KMEM_F_CACHED = 1u << 1,  // allocated with F_MDW_MEM_CACHEABLE (informational)
};

struct KMem {
    int fd;           // dma-buf fd (3.0 cmdbuf handle when KMEM_F_KALLOC)
    uint64_t handle;  // core-private (not used by xlate)
    uint32_t iova;    // 32-bit APU address from MEM MAP(F_32BIT)
    uint32_t size;    // byte size (== ALLOC size for KMEM_F_KALLOC)
    void *va;         // CPU mapping or NULL
    uint32_t flags = 0;  // KMEM_F_*
};

struct Backend {  // implemented by core
    virtual int dev_fd() = 0;                       // /dev/apusys fd (one 3.0 session)
    virtual KMem *lookup_fd(int fd) = 0;            // 1.1 refs cb-info buffers by fd (bit31 cleared)
    virtual KMem *lookup_va(const void *va) = 0;    // any address inside a CPU-mapped buffer
    virtual int alloc_kmem(uint32_t size, uint32_t align, bool cached, KMem *out) = 0;  // MEM ALLOC + mmap + MAP
    virtual void free_kmem(KMem *m) = 0;
    // buffer (allocated or imported) whose [iova, iova+size) contains iova; needed for MDLA/EDMA
    virtual KMem *lookup_iova(uint32_t iova) { (void)iova; return nullptr; }
    // HS BASIC dev_bitmask (bit n = device type n registered)
    virtual uint64_t dev_mask() { return ~0ULL; }
    // HS VLM (TCM) size in bytes, 0 if none
    virtual uint32_t vlm_size() { return 0; }
    virtual ~Backend() {}
};

struct Job;  // opaque, owned by xlate

// Submit a 1.1 command buffer (cmd = KMem holding it, offset 0, length cmd->size).
//  async=true : returns after the 3.0 RUN (+DEL); *out = Job, caller must call wait() once.
//  async=false: submits and waits (default timeout); *out (if non-NULL) = nullptr; returns wait()'s result.
// Returns 0 or -errno.
int submit(Backend &be, KMem *cmd, bool async, Job **out);

// Polls the 3.0 fence, writes 1.1 results back into the cmd buffer (sc hdr times/bw/boost, cb infos
// incl. VPU request / MDLA wait results, fence hdr total_time, hdr.flags exec status), frees the Job.
// timeout_ms < 0: 1.1 default (hdr.hard_limit ms, else 30000). Returns 0, -ETIME, -EINVAL (or -EIO if strict).
int wait(Backend &be, Job *job, int timeout_ms);

// 1 = wait() returns -EIO when the device reported a subcmd failure (1.1 returned 0 + status bits).
extern int g_xlate_strict;

}  // namespace apucompat
