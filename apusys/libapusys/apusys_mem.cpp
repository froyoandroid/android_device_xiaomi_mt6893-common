// apusys_mem.cpp -- memory objects and allocators of the libapusys compat library.
// Layouts come from apusys_abi.h (stock RE). Backend: CoreBackend (midware 3.0 MEM ioctls).
// No ION anywhere: ionAllocator / ionAospAllocator are kept only because their symbols are part of
// the stock export set; they allocate through the same 3.0 backend as dmaAllocator.
#include <errno.h>
#include <string.h>
#include <unistd.h>

#include <algorithm>

#include "apusys_abi.h"
#include "compat_core.h"

using apucompat::CoreBackend;
using apucompat::KMem;

int gLogLevel = 0;
int gPrintTime = 0;

int ionAllocator::mIonFd = -1;
int ionAllocator::mIonFdRefCnt = 0;
std::mutex ionAllocator::mIonFdMutex;

namespace {

std::mutex g_list_mu;  // dmaAllocator has no mutex member (0x28 bytes); one lock for its list

uint32_t page_align(uint32_t v) {
    long ps = sysconf(_SC_PAGESIZE);
    if (ps <= 0) ps = 4096;
    return (uint32_t)(((uint64_t)v + ps - 1) & ~((uint64_t)ps - 1));
}

void fill_mem(IApusysMem *m, const KMem &k) {
    m->va = (uint64_t)(uintptr_t)k.va;
    m->iova = k.iova;
    m->iova_size = page_align(k.size);  // [I] 1.1 iova_size was the page-granular mapped size
    m->offset = 0;
    m->size = k.size;
    m->align = 0;                        // [D] stock alloc stores 0 here
    m->cache = 0;
    m->khandle = k.handle;               // our handle == dma-buf fd
    m->mem_type = APUSYS_USER_MEM_DRAM;
}

KMem kmem_of(IApusysMem *m, int fd) {
    KMem k;
    k.fd = fd;
    k.handle = m->khandle;
    k.iova = m->iova;
    k.size = m->size;
    k.va = (void *)(uintptr_t)m->va;
    return k;
}

bool list_remove(std::vector<IApusysMem *> &l, IApusysMem *m) {
    auto it = std::find(l.begin(), l.end(), m);
    if (it == l.end()) return false;
    l.erase(it);
    return true;
}

bool list_has(std::vector<IApusysMem *> &l, IApusysMem *m) {
    return std::find(l.begin(), l.end(), m) != l.end();
}

// Shared implementation for the three DRAM allocators. M = concrete mem class, FD = its fd member.
template <class M, int M::*FD>
IApusysMem *be_alloc(std::vector<IApusysMem *> &list, std::mutex &mu, unsigned size, unsigned align,
                     unsigned cache) {
    // [D] stock ion/aosp alloc rejects align > 4096 or not dividing 4096; dma alloc ignores it.
    if (align > 0x1000 || (align && (0x1000 % align))) {
        APC_E("invalid align %u", align);
        return nullptr;
    }
    CoreBackend *be = CoreBackend::get();
    KMem k;
    int r = be->alloc_kmem(size, align, cache != 0, &k);
    if (r) {
        APC_E("alloc(size=%u align=%u cache=%u) fail %d", size, align, cache, r);
        return nullptr;
    }
    be->set_name(k.fd, "APU_Buffer");
    M *m = new M();
    fill_mem(m, k);
    m->*FD = k.fd;
    {
        std::lock_guard<std::mutex> l(mu);
        list.push_back(m);
    }
    APC_V("mem=%p va=0x%llx iova=0x%x size=%u fd=%d cache=%u", m, (unsigned long long)m->va, m->iova,
          m->size, k.fd, cache);
    return m;
}

template <class M, int M::*FD>
bool be_free(std::vector<IApusysMem *> &list, std::mutex &mu, IApusysMem *mem) {
    if (!mem) return false;
    {
        std::lock_guard<std::mutex> l(mu);
        if (!list_remove(list, mem)) {
            APC_E("mem %p not owned by this allocator", mem);
            return false;
        }
    }
    M *m = static_cast<M *>(mem);
    KMem k = kmem_of(mem, m->*FD);
    CoreBackend::get()->free_kmem(&k);  // dispatches to unimport for imported buffers
    delete m;
    return true;
}

template <class M, int M::*FD>
IApusysMem *be_import(std::vector<IApusysMem *> &list, std::mutex &mu, int share_fd, unsigned size) {
    KMem k;
    int r = CoreBackend::get()->import_kmem(share_fd, size, &k);
    if (r) {
        APC_E("import(fd=%d size=%u) fail %d", share_fd, size, r);
        return nullptr;
    }
    M *m = new M();
    fill_mem(m, k);
    m->*FD = k.fd;  // our dup of share_fd (stock ion stored the caller's fd)
    {
        std::lock_guard<std::mutex> l(mu);
        list.push_back(m);
    }
    APC_V("share_fd=%d -> mem=%p va=0x%llx iova=0x%x size=%u fd=%d", share_fd, m,
          (unsigned long long)m->va, m->iova, m->size, k.fd);
    return m;
}

template <class M, int M::*FD>
bool be_unimport(std::vector<IApusysMem *> &list, std::mutex &mu, IApusysMem *mem) {
    if (!mem) return false;
    {
        std::lock_guard<std::mutex> l(mu);
        if (!list_remove(list, mem)) {
            APC_E("mem %p not owned by this allocator", mem);
            return false;
        }
    }
    M *m = static_cast<M *>(mem);
    KMem k = kmem_of(mem, m->*FD);
    int r = CoreBackend::get()->unimport_kmem(&k);
    delete m;
    return r == 0;
}

template <class M, int M::*FD>
bool be_sync(std::vector<IApusysMem *> &list, std::mutex &mu, IApusysMem *mem, bool inval) {
    if (!mem) return false;
    {
        std::lock_guard<std::mutex> l(mu);
        if (!list_has(list, mem)) {
            APC_E("mem %p not owned by this allocator", mem);
            return false;
        }
    }
    int r = CoreBackend::get()->sync_kmem(static_cast<M *>(mem)->*FD, inval);
    APC_V("mem=%p %s ret=%d", mem, inval ? "invalidate" : "flush", r);
    return r == 0;
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// mem objects
// ---------------------------------------------------------------------------------------------
static void zero_mem(IApusysMem *m) {
    m->va = 0;
    m->iova = 0;
    m->iova_size = 0;
    m->offset = 0;
    m->size = 0;
    m->align = 0;
    m->cache = 0;
    m->khandle = 0;
    m->mem_type = 0;
}

apusysIonMem::apusysIonMem() : mShareFd(-1), mIonHandle(0), mRsv3c(0), mRsv40(0) { zero_mem(this); }
apusysIonMem::~apusysIonMem() {}
int apusysIonMem::getMemFd() { return mShareFd; }

apusysIonAospMem::apusysIonAospMem() : mFd(-1), mRsv38(0), mRsv3c(0), mRsv40(0) { zero_mem(this); }
apusysIonAospMem::~apusysIonAospMem() {}
int apusysIonAospMem::getMemFd() { return mFd; }

apusysDmaMem::apusysDmaMem() : mFd(-1) { zero_mem(this); }
apusysDmaMem::~apusysDmaMem() {}
int apusysDmaMem::getMemFd() { return mFd; }  // dma-buf fd (stock left 0: unusable for 1.1 fd refs)

apusysVlmMem::apusysVlmMem() : mRsv34(0) { zero_mem(this); }
apusysVlmMem::~apusysVlmMem() {}
int apusysVlmMem::getMemFd() { return 0; }  // [D] stock

// ---------------------------------------------------------------------------------------------
// dmaAllocator: the engine's DRAM allocator (handshake advertises DMA, like a DMA-capable 1.1 kernel)
// ---------------------------------------------------------------------------------------------
dmaAllocator::dmaAllocator(int apusysFd) : mApusysFd(apusysFd) {}
dmaAllocator::~dmaAllocator() {
    if (!mMemList.empty())
        APC_W("%zu buffer(s) still allocated at allocator destruction (stock leaks them too)",
              mMemList.size());
}
IApusysMem *dmaAllocator::alloc(unsigned int size) { return alloc(size, 0x1000, 0); }
IApusysMem *dmaAllocator::alloc(unsigned int size, unsigned int align, unsigned int cache) {
    return be_alloc<apusysDmaMem, &apusysDmaMem::mFd>(mMemList, g_list_mu, size, align, cache);
}
bool dmaAllocator::free(IApusysMem *mem) {
    return be_free<apusysDmaMem, &apusysDmaMem::mFd>(mMemList, g_list_mu, mem);
}
bool dmaAllocator::flush(IApusysMem *mem) {
    return be_sync<apusysDmaMem, &apusysDmaMem::mFd>(mMemList, g_list_mu, mem, false);
}
bool dmaAllocator::invalidate(IApusysMem *mem) {
    return be_sync<apusysDmaMem, &apusysDmaMem::mFd>(mMemList, g_list_mu, mem, true);
}
// Stock dmaAllocator could not import; we can (MEM MAP works on any dma-buf), and the stock
// runtime calls memImport, which on stock went to the ION allocator.
IApusysMem *dmaAllocator::import(int shareFd, unsigned int size) {
    return be_import<apusysDmaMem, &apusysDmaMem::mFd>(mMemList, g_list_mu, shareFd, size);
}
bool dmaAllocator::unimport(IApusysMem *mem) {
    return be_unimport<apusysDmaMem, &apusysDmaMem::mFd>(mMemList, g_list_mu, mem);
}

// ---------------------------------------------------------------------------------------------
// ionAllocator (export compatibility only; same backend, no ION)
// ---------------------------------------------------------------------------------------------
ionAllocator::ionAllocator(int apusysFd) : mApusysFd(apusysFd), mLogEnable(0) {
    std::lock_guard<std::mutex> l(mIonFdMutex);
    mIonFdRefCnt++;
    mDbgName = "apusysMemAllocator";
    const char *pn = getprogname();
    mProgName = pn ? pn : "";
}
ionAllocator::~ionAllocator() {
    std::lock_guard<std::mutex> l(mIonFdMutex);
    if (mIonFdRefCnt > 0) mIonFdRefCnt--;
}
IApusysMem *ionAllocator::alloc(unsigned int size, unsigned int align, unsigned int cache) {
    return be_alloc<apusysIonMem, &apusysIonMem::mShareFd>(mMemList, mMtx, size, align, cache);
}
bool ionAllocator::free(IApusysMem *mem) {
    return be_free<apusysIonMem, &apusysIonMem::mShareFd>(mMemList, mMtx, mem);
}
bool ionAllocator::flush(IApusysMem *mem) {
    return be_sync<apusysIonMem, &apusysIonMem::mShareFd>(mMemList, mMtx, mem, false);
}
bool ionAllocator::invalidate(IApusysMem *mem) {
    return be_sync<apusysIonMem, &apusysIonMem::mShareFd>(mMemList, mMtx, mem, true);
}
IApusysMem *ionAllocator::import(int shareFd, unsigned int size) {
    return be_import<apusysIonMem, &apusysIonMem::mShareFd>(mMemList, mMtx, shareFd, size);
}
bool ionAllocator::unimport(IApusysMem *mem) {
    return be_unimport<apusysIonMem, &apusysIonMem::mShareFd>(mMemList, mMtx, mem);
}
void ionAllocator::setBufDbgName(apusysIonMem *mem) {
    if (mem) CoreBackend::get()->set_name(mem->mShareFd, "APU_Buffer");
}
void ionAllocator::print(IApusysMem *mem) {
    if (mem)
        APC_I("mem(%p) va=0x%llx iova=0x%x size=%u fd=%d", mem, (unsigned long long)mem->va, mem->iova,
              mem->size, mem->getMemFd());
}

// ---------------------------------------------------------------------------------------------
// ionAospAllocator (export compatibility only)
// ---------------------------------------------------------------------------------------------
ionAospAllocator::ionAospAllocator(int apusysFd) : mApusysFd(apusysFd), mIonFd(-1) {}
ionAospAllocator::~ionAospAllocator() {}
IApusysMem *ionAospAllocator::alloc(unsigned int size, unsigned int align, unsigned int cache) {
    return be_alloc<apusysIonAospMem, &apusysIonAospMem::mFd>(mMemList, mMtx, size, align, cache);
}
bool ionAospAllocator::free(IApusysMem *mem) {
    return be_free<apusysIonAospMem, &apusysIonAospMem::mFd>(mMemList, mMtx, mem);
}
bool ionAospAllocator::flush(IApusysMem *mem) {
    return be_sync<apusysIonAospMem, &apusysIonAospMem::mFd>(mMemList, mMtx, mem, false);
}
bool ionAospAllocator::invalidate(IApusysMem *mem) {
    return be_sync<apusysIonAospMem, &apusysIonAospMem::mFd>(mMemList, mMtx, mem, true);
}
IApusysMem *ionAospAllocator::import(int shareFd, unsigned int size) {
    return be_import<apusysIonAospMem, &apusysIonAospMem::mFd>(mMemList, mMtx, shareFd, size);
}
bool ionAospAllocator::unimport(IApusysMem *mem) {
    return be_unimport<apusysIonAospMem, &apusysIonAospMem::mFd>(mMemList, mMtx, mem);
}
void ionAospAllocator::print(IApusysMem *mem) {
    if (mem)
        APC_I("mem(%p) va=0x%llx iova=0x%x size=%u fd=%d", mem, (unsigned long long)mem->va, mem->iova,
              mem->size, mem->getMemFd());
}

// ---------------------------------------------------------------------------------------------
// vlmAllocator [D]: alloc hands out the whole VLM window (va 0), no backing memory.
// ---------------------------------------------------------------------------------------------
vlmAllocator::vlmAllocator(unsigned int vlmStart, unsigned int vlmSize)
    : mVlmStart(vlmStart), mVlmSize(vlmSize) {}
vlmAllocator::~vlmAllocator() {
    for (IApusysMem *m : mMemList) delete m;
    mMemList.clear();
}
IApusysMem *vlmAllocator::alloc(unsigned int size, unsigned int align, unsigned int cache) {
    (void)size;
    (void)align;
    (void)cache;
    if (!mVlmStart || !mVlmSize) {
        APC_V("no vlm support");
        return nullptr;
    }
    apusysVlmMem *m = new apusysVlmMem();
    m->iova = mVlmStart;
    m->iova_size = mVlmSize;
    m->size = mVlmSize;
    m->mem_type = APUSYS_USER_MEM_VLM;
    {
        std::lock_guard<std::mutex> l(mMtx);
        mMemList.push_back(m);
    }
    APC_V("vlm mem=%p iova=0x%x size=0x%x", m, m->iova, m->size);
    return m;
}
bool vlmAllocator::free(IApusysMem *mem) {
    if (!mem) {
        APC_E("invalid argument");
        return false;
    }
    {
        std::lock_guard<std::mutex> l(mMtx);
        if (!list_remove(mMemList, mem)) {
            APC_E("find vlm mem from mem list fail(%p)", mem);
            return false;
        }
    }
    delete mem;
    return true;
}
bool vlmAllocator::flush(IApusysMem *) { APC_V("not support"); return false; }
bool vlmAllocator::invalidate(IApusysMem *) { APC_V("not support"); return false; }
IApusysMem *vlmAllocator::import(int, unsigned int) { APC_V("not support"); return nullptr; }
bool vlmAllocator::unimport(IApusysMem *) { APC_V("not support"); return false; }
