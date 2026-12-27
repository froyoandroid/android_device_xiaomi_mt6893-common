// libvpu.so compatibility layer for MT6893 camera blobs.
//
// The stock 4.19-era camera libraries (AI AWB, AF assist, PD on VPU) talk to
// libvpu.so, which sits on libapusys and the midware 1.1 ioctl ABI with ION
// buffers. The 6.12 kernel runs midware 3.0, which libvpu5.so already speaks
// through libapu_mdw. This library keeps the old VpuStream/VpuRequest/VpuAlgo
// vtable layout that the blobs were built against and forwards each call to
// the libvpu5 objects.

#define LOG_TAG "vpu_compat"

#include <dlfcn.h>
#include <log/log.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <deque>
#include <mutex>
#include <condition_variable>
#include <unordered_map>
#include <vector>

// ---------------------------------------------------------------------------
// Shared types. Only the layouts that differ between the two libraries are
// spelled out; everything else is passed through as an opaque pointer.

struct VpuPort;
struct VpuProperty;
struct VpuPower;
struct VpuStatus;
struct VpuInferenceInfo;
struct ApusysMem;
enum VpuModuleType : int {};
enum enVpuExtraParam : int {};
enum enVpuInfInfo : int {};
enum apusys_mem_type : int {};

// Same layout in both libraries (setExtraParam reads 0x0, 0x1, 0x4, 0x8, 0xc,
// 0x10, 0x18, 0x19 identically).
struct VpuExtraParam {
    uint8_t bytes[0x1c];
};

// libvpu (old): plane count at 0x0, three 16-byte planes from 0x4, then four
// u32 fields at 0x34..0x40.
struct OldPlane {
    uint32_t f0;
    uint32_t f1;
    uint32_t f2;
    uint32_t f3;
};
struct OldVpuBuffer {
    uint32_t plane_count;
    OldPlane planes[3];
    uint32_t tail[4];
};
static_assert(sizeof(OldVpuBuffer) == 0x44, "old VpuBuffer layout");

// libvpu5 (new): plane count at 0x0, three 40-byte planes from 0x8 (the four
// u32 fields first, then 16 bytes and a u64 the old format does not carry),
// then the same four u32 fields at 0x80..0x8c.
struct NewPlane {
    uint32_t f0;
    uint32_t f1;
    uint32_t f2;
    uint32_t f3;
    uint8_t extra[16];
    uint64_t extra64;
};
struct NewVpuBuffer {
    uint32_t plane_count;
    uint32_t pad;
    NewPlane planes[3];
    uint32_t tail[4];
};
static_assert(sizeof(NewPlane) == 0x28, "new plane layout");
static_assert(offsetof(NewVpuBuffer, tail) == 0x80, "new VpuBuffer layout");

static void convertBuffer(const OldVpuBuffer& in, NewVpuBuffer& out) {
    memset(&out, 0, sizeof(out));
    out.plane_count = in.plane_count;
    uint32_t n = in.plane_count > 3 ? 3 : in.plane_count;
    for (uint32_t i = 0; i < n; i++) {
        out.planes[i].f0 = in.planes[i].f0;
        out.planes[i].f1 = in.planes[i].f1;
        out.planes[i].f2 = in.planes[i].f2;
        out.planes[i].f3 = in.planes[i].f3;
    }
    memcpy(out.tail, in.tail, sizeof(out.tail));
}

// ---------------------------------------------------------------------------
// libvpu5 interfaces, in libvpu5 vtable order.

class NewAlgo {
  public:
    virtual ~NewAlgo() {}
};

class NewRequest {
  public:
    virtual bool addBuffer(NewVpuBuffer& buf) = 0;
    virtual bool setProperty(void* sett, int size) = 0;
    virtual bool setExtraParam(VpuExtraParam p) = 0;
    virtual bool getInferenceInfo(VpuInferenceInfo& info) = 0;
    virtual bool getProperty(void* sett, int size) = 0;
    virtual uint64_t getResult() = 0;
    virtual uint64_t getResult(unsigned int& r) = 0;
    virtual bool setExtraParamSingle(enVpuExtraParam t, unsigned long v) = 0;
    virtual bool getInferenceInfoSingle(enVpuInfInfo t, unsigned long* v) = 0;
    virtual ~NewRequest() {}
    virtual bool prepareSettBuf(int size) = 0;
    virtual void releaseSettBuf() = 0;
};

class NewStream {
  public:
    virtual NewAlgo* getAlgo(const char* name) = 0;
    virtual NewRequest* acquire(NewAlgo* algo, VpuModuleType type) = 0;
    virtual void release(NewRequest* req) = 0;
    virtual bool setPower(VpuPower& power, unsigned int core) = 0;
    virtual bool getVpuStatus(std::vector<VpuStatus>& status) = 0;
    virtual unsigned long createAlgo(const char* name, char* buf, unsigned int len, unsigned int core) = 0;
    virtual bool freeAlgo(unsigned long id) = 0;
    virtual bool runReq(NewRequest* req, bool async) = 0;
    virtual bool waitReq(NewRequest* req) = 0;
    virtual bool runPack(std::vector<NewRequest*>& reqs, bool async) = 0;
    virtual bool waitPack(std::vector<NewRequest*>& reqs) = 0;
    virtual bool packRequest(std::vector<NewRequest*>& reqs) = 0;
    virtual bool unpackRequest(std::vector<NewRequest*>& reqs) = 0;
    virtual ~NewStream() {}
};

// ---------------------------------------------------------------------------
// Old interfaces, in libvpu vtable order. These are what the blobs call.

class VpuAlgo {
  public:
    virtual bool getProperty(const char* name, VpuProperty& prop) = 0;
    virtual VpuPort* getPort(const char* name) = 0;
    virtual ~VpuAlgo() {}
};

class VpuRequest {
  public:
    virtual bool addBuffer(VpuPort* port, OldVpuBuffer& buf) = 0;
    virtual bool getProperty(const char* name, VpuProperty& prop) = 0;
    virtual bool setProperty(const char* name, const VpuProperty& prop) = 0;
    virtual bool addBuffer(OldVpuBuffer& buf) = 0;
    virtual bool setProperty(void* sett, int size) = 0;
    virtual bool setExtraParam(VpuExtraParam p) = 0;
    virtual bool getInferenceInfo(VpuInferenceInfo& info) = 0;
    virtual bool getProperty(void* sett, int size) = 0;
    virtual uint64_t getResult() = 0;
    virtual uint64_t getResult(unsigned int& r) = 0;
    virtual ~VpuRequest() {}
    virtual bool prepareSettBuf(int size) = 0;
    virtual void releaseSettBuf() = 0;
};

class VpuStream {
  public:
    virtual VpuAlgo* getAlgo(const char* name) = 0;
    virtual VpuRequest* acquire(VpuAlgo* algo, VpuModuleType type) = 0;
    virtual void release(VpuRequest* req) = 0;
    virtual bool enque(VpuRequest* req, unsigned int core) = 0;
    virtual bool tryEnque(VpuRequest* req) = 0;
    virtual VpuRequest* deque() = 0;
    virtual void flush() = 0;
    virtual bool setPower(VpuPower& power, unsigned int core) = 0;
    virtual bool getVpuStatus(std::vector<VpuStatus>& status) = 0;
    virtual unsigned long createAlgo(const char* name, char* buf, unsigned int len, unsigned int core) = 0;
    virtual bool freeAlgo(unsigned long id) = 0;
    virtual bool runReq(VpuRequest* req, bool async) = 0;
    virtual bool waitReq(VpuRequest* req) = 0;
    virtual bool runPack(std::vector<VpuRequest*>& reqs, bool async) = 0;
    virtual bool waitPack(std::vector<VpuRequest*>& reqs) = 0;
    virtual bool packRequest(std::vector<VpuRequest*>& reqs) = 0;
    virtual bool unpackRequest(std::vector<VpuRequest*>& reqs) = 0;
    virtual ~VpuStream() {}

    static VpuStream* createInstance();
    static VpuStream* createInstance(const char* name);
};

// ---------------------------------------------------------------------------

class CompatAlgo : public VpuAlgo {
  public:
    explicit CompatAlgo(NewAlgo* a) : mAlgo(a) {}
    bool getProperty(const char* name, VpuProperty&) override {
        ALOGW("VpuAlgo::getProperty(%s) has no libvpu5 counterpart", name ? name : "");
        return false;
    }
    VpuPort* getPort(const char* name) override {
        ALOGW("VpuAlgo::getPort(%s) has no libvpu5 counterpart", name ? name : "");
        return nullptr;
    }
    NewAlgo* mAlgo;
};

class CompatRequest : public VpuRequest {
  public:
    explicit CompatRequest(NewRequest* r) : mReq(r) {}
    bool addBuffer(VpuPort*, OldVpuBuffer&) override {
        ALOGW("VpuRequest::addBuffer(port) has no libvpu5 counterpart");
        return false;
    }
    bool getProperty(const char* name, VpuProperty&) override {
        ALOGW("VpuRequest::getProperty(%s) has no libvpu5 counterpart", name ? name : "");
        return false;
    }
    bool setProperty(const char* name, const VpuProperty&) override {
        ALOGW("VpuRequest::setProperty(%s) has no libvpu5 counterpart", name ? name : "");
        return false;
    }
    bool addBuffer(OldVpuBuffer& buf) override {
        NewVpuBuffer nb;
        convertBuffer(buf, nb);
        return mReq->addBuffer(nb);
    }
    bool setProperty(void* sett, int size) override { return mReq->setProperty(sett, size); }
    bool setExtraParam(VpuExtraParam p) override { return mReq->setExtraParam(p); }
    bool getInferenceInfo(VpuInferenceInfo& info) override { return mReq->getInferenceInfo(info); }
    bool getProperty(void* sett, int size) override { return mReq->getProperty(sett, size); }
    uint64_t getResult() override { return mReq->getResult(); }
    uint64_t getResult(unsigned int& r) override { return mReq->getResult(r); }
    bool prepareSettBuf(int size) override { return mReq->prepareSettBuf(size); }
    void releaseSettBuf() override { mReq->releaseSettBuf(); }
    NewRequest* mReq;
};

class CompatStream : public VpuStream {
  public:
    CompatStream(NewStream* s) : mStream(s) {}
    ~CompatStream() override {
        flush();
        std::lock_guard<std::mutex> l(mLock);
        for (auto& it : mReqs) delete it.second;
        for (auto& it : mAlgos) delete it.second;
        delete mStream;
    }

    VpuAlgo* getAlgo(const char* name) override {
        NewAlgo* a = mStream->getAlgo(name);
        if (!a) return nullptr;
        std::lock_guard<std::mutex> l(mLock);
        auto it = mAlgos.find(a);
        if (it != mAlgos.end()) return it->second;
        CompatAlgo* ca = new CompatAlgo(a);
        mAlgos[a] = ca;
        return ca;
    }
    VpuRequest* acquire(VpuAlgo* algo, VpuModuleType type) override {
        if (!algo) return nullptr;
        NewRequest* r = mStream->acquire(static_cast<CompatAlgo*>(algo)->mAlgo, type);
        if (!r) return nullptr;
        CompatRequest* cr = new CompatRequest(r);
        std::lock_guard<std::mutex> l(mLock);
        mReqs[r] = cr;
        return cr;
    }
    void release(VpuRequest* req) override {
        if (!req) return;
        CompatRequest* cr = static_cast<CompatRequest*>(req);
        mStream->release(cr->mReq);
        std::lock_guard<std::mutex> l(mLock);
        mReqs.erase(cr->mReq);
        delete cr;
    }
    bool enque(VpuRequest* req, unsigned int) override {
        if (!req || !runReq(req, true)) return false;
        std::lock_guard<std::mutex> l(mQueueLock);
        mQueue.push_back(req);
        mQueueCond.notify_one();
        return true;
    }
    bool tryEnque(VpuRequest* req) override { return enque(req, 0); }
    VpuRequest* deque() override {
        VpuRequest* req;
        {
            std::unique_lock<std::mutex> l(mQueueLock);
            mQueueCond.wait(l, [this] { return !mQueue.empty(); });
            req = mQueue.front();
            mQueue.pop_front();
        }
        waitReq(req);
        return req;
    }
    void flush() override {
        std::deque<VpuRequest*> q;
        {
            std::lock_guard<std::mutex> l(mQueueLock);
            q.swap(mQueue);
        }
        for (VpuRequest* r : q) waitReq(r);
    }
    bool setPower(VpuPower& power, unsigned int core) override { return mStream->setPower(power, core); }
    bool getVpuStatus(std::vector<VpuStatus>& status) override { return mStream->getVpuStatus(status); }
    unsigned long createAlgo(const char* name, char* buf, unsigned int len, unsigned int core) override {
        return mStream->createAlgo(name, buf, len, core);
    }
    bool freeAlgo(unsigned long id) override { return mStream->freeAlgo(id); }
    bool runReq(VpuRequest* req, bool async) override {
        return req && mStream->runReq(static_cast<CompatRequest*>(req)->mReq, async);
    }
    bool waitReq(VpuRequest* req) override {
        return req && mStream->waitReq(static_cast<CompatRequest*>(req)->mReq);
    }
    bool runPack(std::vector<VpuRequest*>& reqs, bool async) override {
        auto v = unwrap(reqs);
        return mStream->runPack(v, async);
    }
    bool waitPack(std::vector<VpuRequest*>& reqs) override {
        auto v = unwrap(reqs);
        return mStream->waitPack(v);
    }
    bool packRequest(std::vector<VpuRequest*>& reqs) override {
        auto v = unwrap(reqs);
        return mStream->packRequest(v);
    }
    bool unpackRequest(std::vector<VpuRequest*>& reqs) override {
        auto v = unwrap(reqs);
        return mStream->unpackRequest(v);
    }

  private:
    static std::vector<NewRequest*> unwrap(std::vector<VpuRequest*>& reqs) {
        std::vector<NewRequest*> v;
        v.reserve(reqs.size());
        for (VpuRequest* r : reqs) v.push_back(r ? static_cast<CompatRequest*>(r)->mReq : nullptr);
        return v;
    }

    NewStream* mStream;
    std::mutex mLock;
    std::unordered_map<NewAlgo*, CompatAlgo*> mAlgos;
    std::unordered_map<NewRequest*, CompatRequest*> mReqs;
    std::mutex mQueueLock;
    std::condition_variable mQueueCond;
    std::deque<VpuRequest*> mQueue;
};

// ---------------------------------------------------------------------------

typedef NewStream* (*NewCreateFn)();
typedef NewStream* (*NewCreateNamedFn)(const char*);

static void* vpu5Handle() {
    static void* handle = [] {
        void* h = dlopen("libvpu5.so", RTLD_NOW | RTLD_LOCAL);
        if (!h) ALOGE("dlopen libvpu5.so: %s", dlerror());
        return h;
    }();
    return handle;
}

static VpuStream* wrapNew(NewStream* s) {
    if (!s) {
        ALOGE("libvpu5 createInstance failed");
        return nullptr;
    }
    return new CompatStream(s);
}

VpuStream* VpuStream::createInstance() {
    void* h = vpu5Handle();
    if (!h) return nullptr;
    auto fn = reinterpret_cast<NewCreateFn>(dlsym(h, "_ZN9VpuStream14createInstanceEv"));
    if (!fn) {
        ALOGE("libvpu5 VpuStream::createInstance() missing");
        return nullptr;
    }
    return wrapNew(fn());
}

VpuStream* VpuStream::createInstance(const char* name) {
    void* h = vpu5Handle();
    if (!h) return nullptr;
    auto fn = reinterpret_cast<NewCreateNamedFn>(dlsym(h, "_ZN9VpuStream14createInstanceEPKc"));
    if (!fn) {
        ALOGE("libvpu5 VpuStream::createInstance(const char*) missing");
        return nullptr;
    }
    return wrapNew(fn(name));
}

// libneuron_platform links this C++ symbol directly.
__attribute__((visibility("default"))) unsigned int getVPUVersion() {
    return 0x041a92e1;
}

extern "C" {

__attribute__((visibility("default"))) VpuStream* createInstanceDLOpen(const char* name) {
    return name ? VpuStream::createInstance(name) : VpuStream::createInstance();
}

__attribute__((visibility("default"))) void destroyInstanceDLOpen(VpuStream* s) {
    delete s;
}

// The camera blobs check this against the version the stock libvpu reports.
__attribute__((visibility("default"))) unsigned int getVPUVersionDLOpen() {
    return 0x041a92e1;
}

}  // extern "C"
