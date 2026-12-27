// apusys_engine.cpp -- apusysEngine / IApusysEngine of the libapusys compat library.
// Same class layout and virtual order as stock (apusys_abi.h); the kernel side is midware 3.0
// through CoreBackend + the xlate translator (xlate.h) instead of the midware 1.1 ioctls.
#include <errno.h>
#include <poll.h>
#include <string.h>
#include <unistd.h>

#include <cutils/properties.h>

#include "apusys_abi.h"
#include "compat_core.h"

using apucompat::CoreBackend;
using apucompat::KMem;

namespace {

constexpr uint64_t kApuMagic = 0x3d2070ece309c231ULL;

int wait_timeout_ms() {
    // -1 = wait forever (stock WAIT_CMD / poll(-1) semantics); the 3.0 kernel signals the fence
    // with an error when a device times out.
    return property_get_int32("vendor.debug.apusys_compat.timeout_ms", -1);
}

// The KMem for a 1.1 command buffer: by its dma-buf fd, else by CPU address.
KMem *cmd_kmem(IApusysMem *m) {
    CoreBackend *be = CoreBackend::get();
    KMem *k = be->lookup_fd(m->getMemFd());
    if (!k && m->va) k = be->lookup_va((const void *)(uintptr_t)m->va);
    return k;
}

const char *dev_name(int t) {
    switch (t) {
        case 1: return "SAMPLE";
        case 2: return "MDLA";
        case 3: return "VPU";
        case 4: return "EDMA";
        case 5: return "EDMA_LITE";
        default: return "?";
    }
}

}  // namespace

// =============================================================================================
// factory
// =============================================================================================
IApusysEngine *IApusysEngine::createInstance(const char *userName) {
    IApusysEngine *e = new apusysEngine(userName);
    APC_V("user=%s -> engine=%p", userName ? userName : "(null)", e);
    return e;
}

bool IApusysEngine::deleteInstance(IApusysEngine *engine) {
    APC_V("engine=%p", engine);
    if (!engine) return false;
    delete engine;
    return true;
}

// =============================================================================================
// ctor / dtor
// =============================================================================================
apusysEngine::apusysEngine() : apusysEngine("defaultUser") {}

apusysEngine::apusysEngine(const char *userName)
    : mFd(-1), mPid(0), mMemAllocator(nullptr), mVlmAllocator(nullptr) {
    gLogLevel = property_get_int32("debug.apusys.loglevel", 0);
    gPrintTime = property_get_int32("debug.apusys.printtime", 0);
    mUserName = userName ? userName : "defaultUser";
    mPid = getpid();
    memset(&mHsInfo, 0, sizeof(mHsInfo));

    CoreBackend *be = CoreBackend::get();
    if (!be->ok()) {
        // stock abort()s here; we stay alive and fail every call instead (camera must not die)
        APC_E("user %s: /dev/apusys unavailable, engine is inert", mUserName.c_str());
        return;
    }
    mFd = be->dev_fd();  // shared process session: buffers of every engine live in one 3.0 session
    const apucompat::HsCache &hs = be->hs();

    // What a DMA-capable midware 1.1 kernel would have answered (mdw_drv.c mdw_handshake):
    mHsInfo.magic = kApuMagic;
    mHsInfo.cmdVersion = 1;
    mHsInfo.devSupport = hs.dev_bitmask;
    mHsInfo.memSupport = 1u << 1;  // APUSYS_MEM_DRAM_DMA
    if (hs.vlm_size && hs.vlm_start && !(hs.vlm_start >> 32)) {
        mHsInfo.memSupport |= 1u << 2;  // APUSYS_MEM_VLM
        mHsInfo.vlmStart = (unsigned)hs.vlm_start;
        mHsInfo.vlmSize = hs.vlm_size;
    }
    for (int t = 0; t < APUSYS_DEVICE_MAX; t++) {  // [D] stock only queries types 0..5
        if (!(hs.dev_bitmask & (1ULL << t)) || !hs.dev_num[t]) continue;
        mDevNumMap[t] = (int)hs.dev_num[t];
    }
    mMemAllocator = new dmaAllocator(mFd);
    if (mHsInfo.memSupport & (1u << 2)) mVlmAllocator = new vlmAllocator(mHsInfo.vlmStart, mHsInfo.vlmSize);

    APC_I("engine %p user=%s pid=%d fd=%d dev=0x%llx mem=0x%x vlm=0x%x/0x%x mdla=%d vpu=%d edma=%d",
          this, mUserName.c_str(), mPid, mFd, (unsigned long long)mHsInfo.devSupport, mHsInfo.memSupport,
          mHsInfo.vlmStart, mHsInfo.vlmSize, mDevNumMap.count(2) ? mDevNumMap[2] : 0,
          mDevNumMap.count(3) ? mDevNumMap[3] : 0, mDevNumMap.count(4) ? mDevNumMap[4] : 0);
}

apusysEngine::~apusysEngine() {
    APC_V("engine %p user=%s", this, mUserName.c_str());
    {
        std::lock_guard<std::mutex> l(mAsyncCmdMtx);
        if (!mAsyncCmdMap.empty()) {
            APC_W("%zu async cmd(s) never waited; waiting now", mAsyncCmdMap.size());
            for (auto &it : mAsyncCmdMap)
                apucompat::wait(*CoreBackend::get(), (apucompat::Job *)(uintptr_t)it.second, wait_timeout_ms());
            mAsyncCmdMap.clear();
        }
    }
    delete mVlmAllocator;
    mVlmAllocator = nullptr;
    delete mMemAllocator;
    mMemAllocator = nullptr;
    for (apusysDev *d : mDevList) delete d;  // emulated reservations only, nothing in the kernel
    mDevList.clear();
    // the /dev/apusys session is process-wide and stays open (mFd is not ours to close)
    mFd = -1;
}

// =============================================================================================
// IApusysCmd path
// =============================================================================================
IApusysCmd *apusysEngine::initCmd() {
    IApusysCmd *c = new apusysCmd(this);
    APC_V("-> cmd=%p", c);
    return c;
}

bool apusysEngine::destroyCmd(IApusysCmd *cmd) {
    APC_V("cmd=%p", cmd);
    delete cmd;
    return true;
}

bool apusysEngine::runCmd(IApusysCmd *icmd) {
    APC_V("cmd=%p", icmd);
    if (!icmd) { APC_E("invalid argument"); return false; }
    apusysCmd *cmd = static_cast<apusysCmd *>(icmd);
    cmd->setFence(false);
    if (!cmd->constructCmd()) { APC_E("construct cmd buffer fail"); return false; }
    IApusysMem *buf = cmd->getCmdBuf();
    if (!buf) { APC_E("extract cmd buffer fail"); return false; }
    if (!cmd->markExecute()) return false;
    bool ok = this->runCmd(buf);  // [D] vtable +0x38
    cmd->unMarkExecute();
    APC_V("cmd=%p -> %d", icmd, ok);
    return ok;
}

bool apusysEngine::runCmdAsync(IApusysCmd *icmd) {
    APC_V("cmd=%p", icmd);
    if (!icmd) { APC_E("invalid argument"); return false; }
    apusysCmd *cmd = static_cast<apusysCmd *>(icmd);
    cmd->setFence(true);
    if (!cmd->constructCmd()) { APC_E("construct cmd buffer fail"); return false; }
    IApusysMem *buf = cmd->getCmdBuf();
    if (!buf) { APC_E("extract cmd buffer async fail"); return false; }
    if (!cmd->markExecute()) return false;
    if (!this->runCmdAsync(buf)) {  // [D] vtable +0x40
        cmd->unMarkExecute();
        return false;
    }
    APC_V("cmd=%p -> submitted", icmd);
    return true;
}

// Stock polled the sync_file the 1.1 kernel wrote into the fence header. Here the job handle is
// kept by runCmdAsync(IApusysMem*), so wait through waitCmd(IApusysMem*) (xlate writes the 1.1
// results back, incl. the fence block).
bool apusysEngine::waitCmd(IApusysCmd *icmd) {
    APC_V("cmd=%p", icmd);
    if (!icmd) { errno = EINVAL; return false; }
    apusysCmd *cmd = static_cast<apusysCmd *>(icmd);
    IApusysMem *buf = cmd->getCmdBuf();
    if (!buf) {
        APC_E("wait cmd fail, can't find key");
        return false;
    }
    bool ok = this->waitCmd(buf);  // vtable +0x48
    if (!ok && !errno) errno = EINVAL;
    cmd->unMarkExecute();
    APC_V("cmd=%p -> %d", icmd, ok);
    return ok;
}

// =============================================================================================
// IApusysMem (raw 1.1 command buffer) path -- what stock libneuron_runtime uses
// =============================================================================================
bool apusysEngine::runCmd(IApusysMem *cmdBuf) {
    APC_V("mem=%p fd=%d size=%u", cmdBuf, cmdBuf ? cmdBuf->getMemFd() : -1, cmdBuf ? cmdBuf->size : 0);
    if (!cmdBuf) { APC_E("invalid argument"); return false; }
    if (!setCmdIdToBuf(cmdBuf, (unsigned long long)(uintptr_t)cmdBuf)) return false;
    KMem *k = cmd_kmem(cmdBuf);
    if (!k) { APC_E("cmd buffer %p is not an engine buffer", cmdBuf); return false; }
    CoreBackend *be = CoreBackend::get();
    apucompat::Job *job = nullptr;
    int r = apucompat::submit(*be, k, false, &job);
    if (r == 0 && job) r = apucompat::wait(*be, job, wait_timeout_ms());
    if (r) {
        APC_E("run cmd(%p) fail: %d", cmdBuf, r);
        errno = r < 0 ? -r : EIO;
    }
    APC_V("mem=%p -> %d", cmdBuf, r);
    return r == 0;
}

bool apusysEngine::runCmdAsync(IApusysMem *cmdBuf) {
    APC_V("mem=%p fd=%d size=%u", cmdBuf, cmdBuf ? cmdBuf->getMemFd() : -1, cmdBuf ? cmdBuf->size : 0);
    if (!cmdBuf) { APC_E("invalid argument"); return false; }
    if (!setCmdIdToBuf(cmdBuf, (unsigned long long)(uintptr_t)cmdBuf)) return false;
    KMem *k = cmd_kmem(cmdBuf);
    if (!k) { APC_E("cmd buffer %p is not an engine buffer", cmdBuf); return false; }
    CoreBackend *be = CoreBackend::get();
    uint64_t key = (uint64_t)(uintptr_t)cmdBuf;
    apucompat::Job *old = nullptr;
    {
        std::lock_guard<std::mutex> l(mAsyncCmdMtx);
        auto it = mAsyncCmdMap.find(key);
        if (it != mAsyncCmdMap.end()) {
            old = (apucompat::Job *)(uintptr_t)it->second;
            mAsyncCmdMap.erase(it);
        }
    }
    if (old) {  // previous async run of the same buffer was never waited: finish it first
        APC_W("cmd(%p) resubmitted before wait; waiting previous run", cmdBuf);
        apucompat::wait(*be, old, wait_timeout_ms());
    }
    apucompat::Job *job = nullptr;
    int r = apucompat::submit(*be, k, true, &job);
    if (r || !job) {
        APC_E("run cmd async(%p) fail: %d", cmdBuf, r);
        errno = r < 0 ? -r : EIO;
        return false;
    }
    {
        std::lock_guard<std::mutex> l(mAsyncCmdMtx);
        mAsyncCmdMap[key] = (uint64_t)(uintptr_t)job;
    }
    APC_V("mem=%p -> job=%p", cmdBuf, job);
    return true;
}

bool apusysEngine::waitCmd(IApusysMem *cmdBuf) {
    APC_V("mem=%p", cmdBuf);
    if (!cmdBuf) { APC_E("invalid argument"); return false; }
    apucompat::Job *job = nullptr;
    {
        std::lock_guard<std::mutex> l(mAsyncCmdMtx);
        auto it = mAsyncCmdMap.find((uint64_t)(uintptr_t)cmdBuf);
        if (it == mAsyncCmdMap.end()) {
            APC_E("wait cmd fail, can't find key(%p)", cmdBuf);
            return false;
        }
        job = (apucompat::Job *)(uintptr_t)it->second;
        mAsyncCmdMap.erase(it);
    }
    int r = apucompat::wait(*CoreBackend::get(), job, wait_timeout_ms());
    if (r) {
        APC_E("wait cmd(%p) fail: %d", cmdBuf, r);
        errno = r < 0 ? -r : EIO;
    }
    APC_V("mem=%p -> %d", cmdBuf, r);
    return r == 0;
}

bool apusysEngine::checkCmdValid(IApusysMem *cmdBuf) {
    // [D] stock tail-calls apusysCmd::checkCmdValid with this=cmdBuf; the method never uses this
    return apc_check_cmd_valid(cmdBuf);
}

// =============================================================================================
// user cmd / power
// =============================================================================================
bool apusysEngine::sendUserCmdBuf(IApusysMem *buf, APUSYS_DEVICE_E type) {
    return sendUserCmdBuf(buf, type, 0);  // [D] virtual, idx 0
}

bool apusysEngine::sendUserCmdBuf(IApusysMem *buf, APUSYS_DEVICE_E type, int idx) {
    APC_V("mem=%p type=%d(%s) idx=%d size=%u", buf, type, dev_name(type), idx, buf ? buf->size : 0);
    int num = getDeviceNum(type);
    if (num < 1 || idx >= num || idx < 0) {
        APC_E("invalid device(%d/%d/%d)", type, idx, num);
        return false;
    }
    if (!buf || !buf->va) { APC_E("invalid buffer"); return false; }
    if (idx != 0) APC_W("midware 3.0 UCMD always runs on core 0 (asked idx %d)", idx);
    int r = CoreBackend::get()->ucmd((uint32_t)type, (void *)(uintptr_t)buf->va, buf->size);
    APC_V("-> %d", r);
    return r == 0;
}

bool apusysEngine::setPower(APUSYS_DEVICE_E type, unsigned int idx, unsigned int boost) {
    APC_V("type=%d(%s) idx=%u boost=%u", type, dev_name(type), idx, boost);
    int num = getDeviceNum(type);
    if (num < 1 || (int)idx >= num) {
        APC_E("invalid device(%d/%u/%d)", type, idx, num);
        return false;
    }
    int r = CoreBackend::get()->set_power((uint32_t)type, idx, boost);
    APC_V("-> %d", r);
    return r == 0;
}

// =============================================================================================
// memory
// =============================================================================================
IApusysMem *apusysEngine::memAlloc(size_t size) {
    return memAlloc(size, 0x1000, 0);
}

IApusysMem *apusysEngine::memAlloc(size_t size, unsigned int align) {
    return memAlloc(size, align, 0);
}

IApusysMem *apusysEngine::memAlloc(size_t size, unsigned int align, unsigned int cache) {
    APC_V("size=%zu align=%u cache=%u", size, align, cache);
    if (!mMemAllocator) { APC_E("no allocator"); return nullptr; }
    if (size > 0xffffffffULL) { APC_E("size %zu too large", size); return nullptr; }
    IApusysMem *m = mMemAllocator->alloc((unsigned)size, align, cache);
    APC_V("-> mem=%p", m);
    return m;
}

IApusysMem *apusysEngine::memAlloc(size_t size, unsigned int align, unsigned int cache, APUSYS_USER_MEM_E type) {
    APC_V("size=%zu align=%u cache=%u type=%d", size, align, cache, type);
    IApusysMem *m = nullptr;
    if (type == APUSYS_USER_MEM_VLM) {
        m = mVlmAllocator ? mVlmAllocator->alloc((unsigned)size, align, cache) : nullptr;
    } else if (type == APUSYS_USER_MEM_DRAM) {
        if (!mMemAllocator) { APC_E("no allocator"); return nullptr; }
        if (size > 0xffffffffULL) { APC_E("size %zu too large", size); return nullptr; }
        m = mMemAllocator->alloc((unsigned)size, align, cache);
        if (m && !this->memSync(m)) APC_E("sync memory at allocation fail");  // [D] still returns m
    }
    APC_V("-> mem=%p", m);
    return m;
}

bool apusysEngine::memFree(IApusysMem *mem) {
    APC_V("mem=%p", mem);
    if (!mem) return false;
    bool ok = false;
    if (mem->mem_type == APUSYS_USER_MEM_DRAM)
        ok = mMemAllocator && mMemAllocator->free(mem);
    else if (mem->mem_type == APUSYS_USER_MEM_VLM)
        ok = mVlmAllocator && mVlmAllocator->free(mem);
    APC_V("-> %d", ok);
    return ok;
}

bool apusysEngine::memSync(IApusysMem *mem) {
    if (!mMemAllocator) return false;
    bool ok = mMemAllocator->flush(mem);
    APC_V("mem=%p -> %d", mem, ok);
    return ok;
}

bool apusysEngine::memInvalidate(IApusysMem *mem) {
    if (!mMemAllocator) return false;
    bool ok = mMemAllocator->invalidate(mem);
    APC_V("mem=%p -> %d", mem, ok);
    return ok;
}

IApusysMem *apusysEngine::memImport(int shareFd, unsigned int size) {
    APC_V("fd=%d size=%u", shareFd, size);
    if (!mMemAllocator) return nullptr;
    IApusysMem *m = mMemAllocator->import(shareFd, size);
    APC_V("-> mem=%p", m);
    return m;
}

bool apusysEngine::memUnImport(IApusysMem *mem) {
    if (!mMemAllocator) return false;
    bool ok = mMemAllocator->unimport(mem);
    APC_V("mem=%p -> %d", mem, ok);
    return ok;
}

// =============================================================================================
// devices
// =============================================================================================
int apusysEngine::getDeviceNum(APUSYS_DEVICE_E type) {
    auto it = mDevNumMap.find((int)type);
    if (it == mDevNumMap.end()) {
        APC_V("type=%d(%s) not supported -> -1", type, dev_name(type));
        return -1;
    }
    APC_V("type=%d(%s) -> %d", type, dev_name(type), it->second);
    return it->second;
}

// 1.1 DEVICE_ALLOC reserved one core; midware 3.0 has no reservation. Emulated as bookkeeping:
// hands out free core indices so the caller sees the same success/exhaustion pattern.
IApusysDev *apusysEngine::devAlloc(APUSYS_DEVICE_E type) {
    APC_V("type=%d(%s)", type, dev_name(type));
    int num = getDeviceNum(type);
    if (num < 1) return nullptr;
    std::lock_guard<std::mutex> l(mDevMtx);
    for (int i = 0; i < num; i++) {
        bool used = false;
        for (apusysDev *d : mDevList)
            if (d->mDevType == (int)type && d->mIdx == i) used = true;
        if (used) continue;
        apusysDev *d = new apusysDev();
        d->mDevType = type;
        d->mIdx = i;
        d->mHandle = (unsigned long long)(uintptr_t)d;
        mDevList.push_back(d);
        APC_W("DEVICE_ALLOC emulated (no 3.0 equivalent): type=%d idx=%d", type, i);
        return d;
    }
    APC_E("no free device of type %d", type);
    return nullptr;
}

bool apusysEngine::devFree(IApusysDev *idev) {
    APC_V("dev=%p", idev);
    if (!idev) return false;
    std::lock_guard<std::mutex> l(mDevMtx);
    for (auto it = mDevList.begin(); it != mDevList.end(); ++it) {
        if (*it == idev) {
            mDevList.erase(it);
            delete static_cast<apusysDev *>(idev);
            return true;
        }
    }
    APC_E("dev %p not found", idev);
    return false;
}

// 1.1 FW_LOAD/FW_UNLOAD have no midware 3.0 equivalent (VPU 4.5 loads its algos from the
// cam_vpu images itself [I]). Emulated as bookkeeping so callers continue.
IApusysFirmware *apusysEngine::loadFirmware(APUSYS_DEVICE_E type, unsigned int magic, unsigned int idx,
                                            std::string name, IApusysMem *fwBuf) {
    APC_V("type=%d(%s) magic=0x%x idx=%u name=%s buf=%p", type, dev_name(type), magic, idx, name.c_str(), fwBuf);
    int num = getDeviceNum(type);
    if (num < 1 || (int)idx >= num) { APC_E("invalid device(%d/%u/%d)", type, idx, num); return nullptr; }
    if (!fwBuf) { APC_E("invalid fw buffer"); return nullptr; }
    apusysFirmware *fw = new apusysFirmware();
    fw->mName = name;
    fw->mDevType = type;
    fw->mIdx = (int)idx;
    fw->mMagic = magic;
    fw->mFwBuf = fwBuf;
    {
        std::lock_guard<std::mutex> l(mFwMtx);
        mFwMap[(unsigned long long)(uintptr_t)fw] = (unsigned long long)(uintptr_t)fwBuf;
    }
    APC_W("FW_LOAD emulated (no 3.0 equivalent): %s type=%d idx=%u size=%u", name.c_str(), type, idx, fwBuf->size);
    return fw;
}

bool apusysEngine::unloadFirmware(IApusysFirmware *ifw) {
    APC_V("fw=%p", ifw);
    if (!ifw) return false;
    {
        std::lock_guard<std::mutex> l(mFwMtx);
        auto it = mFwMap.find((unsigned long long)(uintptr_t)ifw);
        if (it == mFwMap.end()) { APC_E("fw %p not loaded", ifw); return false; }
        mFwMap.erase(it);
    }
    delete static_cast<apusysFirmware *>(ifw);
    return true;
}
