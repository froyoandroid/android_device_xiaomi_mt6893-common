// apusys_cmd.cpp -- apusysCmd / apusysSubCmd / apusysDev / apusysFirmware.
// Re-implementation of the stock code read from disassembly; every buffer offset
// written here is the stock one ([D]), so the 1.1 command buffer is byte-compatible with what
// stock libapusys produced and what xlate parses.
#include <errno.h>
#include <string.h>
#include <unistd.h>

#include <algorithm>

#include "apusys_abi.h"
#include "compat_core.h"

namespace {
constexpr uint64_t kApuMagic = 0x3d2070ece309c231ULL;  // APUSYS_MAGIC_NUMBER
constexpr uint32_t kHdrSize = 0x2c;                     // packed apu_cmd_hdr up to scofs list
constexpr uint32_t kFenceSize = 0x10;                   // apu_fence_hdr
constexpr uint32_t kScHdrSize = 0x28;                   // apu_sc_hdr_cmn
constexpr uint32_t kMdlaHdrSize = 0x0c;                 // apu_mdla_hdr (left zero, as stock)

template <class T> inline void wr(uint8_t *p, uint32_t off, T v) { memcpy(p + off, &v, sizeof(T)); }
template <class T> inline T rd(const uint8_t *p, uint32_t off) { T v; memcpy(&v, p + off, sizeof(T)); return v; }

uint64_t flags64(const apusysCmd *c) {
    uint64_t f;
    memcpy(&f, c->mFlags, 8);
    return f;
}
void set_flags64(apusysCmd *c, uint64_t f) { memcpy(c->mFlags, &f, 8); }
}  // namespace

// =============================================================================================
// apusysSubCmd
// =============================================================================================
apusysSubCmd::apusysSubCmd(int idx, int devType, IApusysMem *subCmdBuf, apusysCmd *parent)
    : mDevType(devType), mIdx(idx), mSubCmdBuf(subCmdBuf), mCtxId(0), mPackId(0), mInfoEntry(0),
      mDirty(false), mParent(parent) {
    memset(&mTuneParam, 0, sizeof(mTuneParam));
    mTuneParam.boostVal = 0xff;  // [D] VALUE_SUBGRAPH_BOOST_NONE
}
apusysSubCmd::~apusysSubCmd() {}

int apusysSubCmd::getDeviceType() { return mDevType; }
int apusysSubCmd::getIdx() { return mIdx; }
void apusysSubCmd::setIdx(int idx) { mIdx = idx; }
bool apusysSubCmd::setCtxId(unsigned int ctxId) {
    if ((unsigned)mIdx < ctxId) APC_W("ctx id is larger than idx(%u/%d)", ctxId, mIdx);  // [D]
    mCtxId = ctxId;
    return true;
}
unsigned int apusysSubCmd::getCtxId() { return mCtxId; }
apusysCmd *apusysSubCmd::_getParentCmd() { return mParent; }
void apusysSubCmd::_setDirtyFlag() { mDirty = true; }
IApusysMem *apusysSubCmd::getSubCmdBuf() { return mSubCmdBuf; }
void apusysSubCmd::setInfoEntry(unsigned long long e) { mInfoEntry = e; }
void apusysSubCmd::setPredecessorList(std::vector<int> &l) { mPredecessorList = l; }
std::vector<int> &apusysSubCmd::getPredecessorList() { return mPredecessorList; }
void apusysSubCmd::setSuccessorList(std::vector<int> &l) { mSuccessorList = l; }
std::vector<int> &apusysSubCmd::getSuccessorList() { return mSuccessorList; }
void apusysSubCmd::setPackId(unsigned int id) { mPackId = id; }
unsigned int apusysSubCmd::getPackId() { return mPackId; }

// [D] the four _get*FromBuf: lock parent, rebuild if dirty, then read the sc header field.
static unsigned int sc_field(apusysSubCmd *sc, uint32_t off, const char *what) {
    apusysCmd *p = sc->mParent;
    if (!p) return 0;
    bool ok = true;
    {
        std::lock_guard<std::mutex> l(p->mMtx);
        if (p->mDirty) {
            p->mMtx.unlock();  // constructCmd takes the lock itself
            ok = p->constructCmd();
            p->mMtx.lock();
        }
        if (ok && !p->mCmdBuf) {
            APC_E("cmd buffer invalid(%p)", (void *)nullptr);
            ok = false;
        }
    }
    if (ok && sc->mInfoEntry) return rd<uint32_t>((const uint8_t *)(uintptr_t)sc->mInfoEntry, off);
    APC_W("get subcmd %s fail, maybe modified but no construct cmd", what);
    return 0;
}
unsigned int apusysSubCmd::_getBandwidthFromBuf() { return sc_field(this, 0x10, "bandwidth"); }
unsigned int apusysSubCmd::_getExecTimeFromBuf() { return sc_field(this, 0x04, "exec time"); }
unsigned int apusysSubCmd::_getIpTimeFromBuf() { return sc_field(this, 0x08, "ip time"); }
unsigned int apusysSubCmd::_getTcmUsageFromBuf() { return sc_field(this, 0x14, "tcm usage"); }

bool apusysSubCmd::getRunInfo(apusysSubCmdRunInfo &info) {
    info.bandwidth = _getBandwidthFromBuf();
    info.tcmUsage = _getTcmUsageFromBuf();
    info.execTime = _getExecTimeFromBuf();
    info.ipTime = _getIpTimeFromBuf();
    APC_V("sc#%d bw=%u tcm=%u exec=%u ip=%u", mIdx, info.bandwidth, info.tcmUsage, info.execTime,
          info.ipTime);
    return true;
}

apusysSubCmdTuneParam &apusysSubCmd::getTuneParam() { return mTuneParam; }

bool apusysSubCmd::setTuneParam(apusysSubCmdTuneParam &p) {
    if (p.boostVal > 100 && p.boostVal != 0xff) {  // [D] (b-101)&0xff <= 0x99 -> reject
        APC_E("wrong boost value(%d)", p.boostVal);
        return false;
    }
    mTuneParam = p;
    APC_V("sc#%d tune boost=%u est=%u suggest=%u bw=%u tcmForce=%u", mIdx, p.boostVal, p.estimateTime,
          p.suggestTime, p.bandwidth, p.tcmForce);
    if (mInfoEntry) {  // [D] write straight into the existing sc header
        uint8_t *h = (uint8_t *)(uintptr_t)mInfoEntry;
        wr<uint32_t>(h, 0x10, mTuneParam.bandwidth);
        wr<uint32_t>(h, 0x04, mTuneParam.estimateTime);
        wr<uint32_t>(h, 0x0c, mTuneParam.suggestTime);
        wr<uint8_t>(h, 0x18, mTuneParam.tcmForce);
        wr<uint8_t>(h, 0x19, mTuneParam.boostVal);
    }
    return true;
}

// [D] fills one apu_sc_hdr_cmn at mInfoEntry
bool apusysSubCmd::constructHeader() {
    if (!mInfoEntry) {
        APC_E("miss subcmd info entry");
        return false;
    }
    uint8_t *h = (uint8_t *)(uintptr_t)mInfoEntry;
    wr<uint32_t>(h, 0x00, (uint32_t)mDevType);
    wr<uint32_t>(h, 0x04, mTuneParam.estimateTime);
    wr<uint32_t>(h, 0x0c, mTuneParam.suggestTime);
    wr<uint32_t>(h, 0x10, mTuneParam.bandwidth);
    wr<uint32_t>(h, 0x14, 0);
    wr<uint8_t>(h, 0x18, mTuneParam.tcmForce);
    wr<uint8_t>(h, 0x1b, 0);
    wr<uint8_t>(h, 0x19, mTuneParam.boostVal);
    wr<uint32_t>(h, 0x1c, mCtxId);
    wr<uint32_t>(h, 0x20, mSubCmdBuf ? mSubCmdBuf->size : 0);
    wr<uint32_t>(h, 0x24, (uint32_t)(mSubCmdBuf ? mSubCmdBuf->getMemFd() : 0) | 0x80000000u);
    wr<uint8_t>(h, 0x1a, (uint8_t)mPackId);
    return true;
}

bool apusysSubCmd::setIOParam() {
    if (!mInfoEntry) return false;
    uint8_t *h = (uint8_t *)(uintptr_t)mInfoEntry;
    APC_V("write i/o param into subcmd header(%u->%u)", h[0x19], mTuneParam.boostVal);
    h[0x19] = mTuneParam.boostVal;
    return true;
}

// =============================================================================================
// apusysCmd
// =============================================================================================
apusysCmd::apusysCmd(IApusysEngine *engine)
    : mScrListSize(0), mCmdBuf(nullptr), mPackIdCnt(0), mDirty(false), mExecPid(0), mExecTid(0),
      mExecuting(false), mFence(false), mEngine(engine) {
    mDevNumList.assign(APUSYS_DEVICE_MAX, 0);
    memset(&mProp, 0, sizeof(mProp));
    mProp.priority = 20;  // [D]
    mFlags[0] = mFlags[1] = 0;
    APC_V("cmd=%p engine=%p", this, engine);
}

apusysCmd::~apusysCmd() {
    while (!mSubCmdList.empty()) {  // [D] back to front
        delete mSubCmdList.back();
        mSubCmdList.pop_back();
    }
    if (mCmdBuf) {
        if (!mEngine->memFree(mCmdBuf)) APC_E("release cmd fail, free origin cmdbuf error");
        mCmdBuf = nullptr;
    }
    APC_V("cmd=%p destroyed", this);
}

unsigned int apusysCmd::size() { return (unsigned int)mSubCmdList.size(); }
apusysCmdProp &apusysCmd::getCmdProperty() { return mProp; }
unsigned long long apusysCmd::getCmdId() { return (unsigned long long)(uintptr_t)mCmdBuf; }

// [D] 0x3c + n*(0x28 + 4 scofs + 4 pdr cnt) + 12*nMDLA + successor list bytes
unsigned int apusysCmd::_calcCmdSize() {
    unsigned n = (unsigned)mSubCmdList.size();
    if (!n) return 0;
    unsigned nMdla = mDevNumList.size() > APUSYS_DEVICE_MDLA ? (unsigned)mDevNumList[APUSYS_DEVICE_MDLA] : 0;
    return kHdrSize + kFenceSize + n * (kScHdrSize + 4 + 4) + nMdla * kMdlaHdrSize + mScrListSize;
}

bool apusysCmd::_setCmdPropertyToBuf() {
    if (!mCmdBuf) {
        APC_W("miss cmdBuf");
        return false;
    }
    uint8_t *b = (uint8_t *)(uintptr_t)mCmdBuf->va;
    if (!b) {
        APC_W("miss common header va");
        return false;
    }
    wr<uint8_t>(b, 0x11, mProp.priority);
    wr<uint16_t>(b, 0x12, mProp.hardLimit);
    wr<uint16_t>(b, 0x14, mProp.softLimit);
    wr<uint64_t>(b, 0x18, flags64(this));
    return true;
}

bool apusysCmd::setCmdProperty(const apusysCmdProp &prop) {
    std::lock_guard<std::mutex> l(mMtx);
    if (prop.priority > 32) {  // [D] >= 0x21 rejected
        APC_E("prop invalid param(%hu/%hu/%u/%d)", prop.hardLimit, prop.softLimit, prop.priority,
              prop.powerSave);
        return false;
    }
    mProp = prop;
    set_flags64(this, (flags64(this) & ~1ULL) | (uint64_t)prop.powerSave);  // [D] OR of the byte
    if (mCmdBuf) _setCmdPropertyToBuf();
    mDirty = true;
    APC_V("cmd=%p prio=%u soft=%u hard=%u powerSave=%u", this, prop.priority, prop.softLimit,
          prop.hardLimit, prop.powerSave);
    return true;
}

int apusysCmd::addSubCmd(IApusysMem *buf, APUSYS_DEVICE_E type, std::vector<int> &dep) {
    return addSubCmd(buf, type, dep, 0);  // [D] virtual call with ctx 0
}

int apusysCmd::addSubCmd(IApusysMem *buf, APUSYS_DEVICE_E type, std::vector<int> &dep, unsigned int ctxId) {
    if (mEngine->getDeviceNum(type) <= 0) {
        APC_E("not support device type(%d)", type);
        return -1;
    }
    if (!buf) {
        APC_E("allocate subCmd fail (null buffer)");
        return -1;
    }
    std::lock_guard<std::mutex> l(mMtx);
    int idx = (int)mSubCmdList.size();
    for (int d : dep) {
        if (d < 0 || d >= idx) {  // stock would throw out_of_range here; reject instead
            APC_E("invalid dependency %d (have %d subcmds)", d, idx);
            return -1;
        }
    }
    apusysSubCmd *sc = new apusysSubCmd(idx, type, buf, this);
    sc->setCtxId(ctxId);
    sc->mPredecessorList = dep;
    mSubCmdList.push_back(sc);
    if ((unsigned)type < mDevNumList.size()) mDevNumList[type]++;
    for (int d : dep) mSubCmdList[d]->mSuccessorList.push_back(sc->getIdx());
    mDirty = true;
    mScrListSize += 4 + 4 * (unsigned)dep.size();
    APC_V("cmd=%p subCmdId=%d type=%d size=%u fd=%d ctx=%u ndep=%zu", this, idx, type, buf->size,
          buf->getMemFd(), ctxId, dep.size());
    return idx;
}

IApusysSubCmd *apusysCmd::getSubCmd(int idx) {
    if (idx < 0 || (size_t)idx >= mSubCmdList.size()) {
        APC_E("invalid idx(%d/%zu)", idx, mSubCmdList.size());
        return nullptr;
    }
    return mSubCmdList[idx];
}

static void sorted_insert(std::vector<int> &v, int x) {
    v.push_back(x);
    std::sort(v.begin(), v.end());
}

int apusysCmd::packSubCmd(IApusysMem *buf, APUSYS_DEVICE_E type, int targetIdx) {
    if (mEngine->getDeviceNum(type) <= 0) {
        APC_E("not support device type(%d)", type);
        return -1;
    }
    if ((int)type >= APUSYS_DEVICE_MAX) {
        APC_E("device(%d) command not support pack function", type);
        return -1;
    }
    if (!buf) {
        APC_E("invalid sub-command buffer");
        return -1;
    }
    std::lock_guard<std::mutex> l(mMtx);
    int n = (int)mSubCmdList.size();
    if (targetIdx < 0 || targetIdx > n - 1) {
        APC_E("pack idx over list number(%d/%u)", targetIdx, (unsigned)n);
        return -1;
    }
    apusysSubCmd *t = mSubCmdList[targetIdx];
    if (t->getDeviceType() != (int)type) {
        APC_E("target subcmd(%d) type(%d) is not same support pack function", targetIdx, t->getDeviceType());
        return -1;
    }
    int idx = n;
    apusysSubCmd *sc = new apusysSubCmd(idx, type, buf, this);
    sc->mPredecessorList = t->mPredecessorList;
    sc->mSuccessorList = t->mSuccessorList;
    sc->setTuneParam(t->getTuneParam());
    sc->setCtxId(t->getCtxId());
    if (t->mPackId == 0) t->mPackId = ++mPackIdCnt;
    sc->mPackId = t->mPackId;
    mSubCmdList.push_back(sc);
    if ((unsigned)type < mDevNumList.size()) mDevNumList[type]++;
    mScrListSize += 4 + 4 * (unsigned)sc->mPredecessorList.size();
    for (int s : sc->mSuccessorList) {  // [D] successors learn the new predecessor
        if (s >= 0 && s < (int)mSubCmdList.size()) sorted_insert(mSubCmdList[s]->mPredecessorList, idx);
        mScrListSize += 4;
    }
    for (int p : sc->mPredecessorList)  // [D] predecessors get the new successor
        if (p >= 0 && p < (int)mSubCmdList.size()) sorted_insert(mSubCmdList[p]->mSuccessorList, idx);
    mDirty = true;
    APC_V("cmd=%p packed sc#%d with #%d pack_id=%u type=%d fd=%d", this, idx, targetIdx, sc->mPackId,
          type, buf->getMemFd());
    return idx;
}

// [D] layout:
//  0x00 magic | 0x08 uid=(u64)cmdBuf | 0x10 ver=1 | 0x11 prio | 0x12 hard | 0x14 soft | 0x16 pid=0
//  0x18 flags | 0x20 num_sc | 0x24 ofs_scr_list | 0x28 ofs_pdr_cnt_list | 0x2c scofs[n]
//  0x2c+4n fence (16) | 0x3c+4n sc headers (0x28, MDLA 0x34) | scr list | pdr cnt list
bool apusysCmd::constructCmd() {
    std::lock_guard<std::mutex> l(mMtx);
    if (mExecuting) {
        APC_E("cmd(0x%llx) is executed by pid(%d/%d)", (unsigned long long)(uintptr_t)mCmdBuf, mExecPid,
              mExecTid);
        return false;
    }
    if (!mDirty) {
        if (!mCmdBuf) {
            APC_E("construct cmd w/o any subcmd");
            return false;
        }
        APC_V("re-assign i/o param");
        for (size_t i = 0; i < mSubCmdList.size(); i++) mSubCmdList[i]->setIOParam();
        return true;
    }
    unsigned total = _calcCmdSize();
    if (!total) {
        APC_E("apusys no subcmd");
        return false;
    }
    if (mCmdBuf) {
        if (!mEngine->memFree(mCmdBuf)) {
            APC_E("re-construct cmd fail, free origin cmdbuf error");
            return false;
        }
        mCmdBuf = nullptr;
        APC_W("re-construct cmd w/o cmdbuf");
    }
    mCmdBuf = mEngine->memAlloc(total);  // [D] vtable +0x68 (align 0x1000, uncached, no sync)
    if (!mCmdBuf || !mCmdBuf->va) {
        APC_E("allocate cmdbuf(%d) fail", total);
        return false;
    }
    uint8_t *b = (uint8_t *)(uintptr_t)mCmdBuf->va;
    memset(b, 0, total);  // stock relied on fresh buffers being zero; make it explicit
    unsigned n = (unsigned)mSubCmdList.size();
    wr<uint64_t>(b, 0x00, kApuMagic);
    wr<uint64_t>(b, 0x08, (uint64_t)(uintptr_t)mCmdBuf);
    wr<uint8_t>(b, 0x10, 1);
    wr<uint16_t>(b, 0x16, 0);
    _setCmdPropertyToBuf();
    wr<uint32_t>(b, 0x20, n);

    uint32_t ofs = kHdrSize + 4 * n + kFenceSize;  // first sc header
    for (unsigned i = 0; i < n; i++) {
        apusysSubCmd *sc = mSubCmdList[i];
        wr<uint32_t>(b, kHdrSize + 4 * i, ofs);
        sc->mInfoEntry = (unsigned long long)(uintptr_t)(b + ofs);
        if (!sc->constructHeader()) {
            APC_E("construct #%d subcmd fail", i);
            return false;
        }
        ofs += kScHdrSize + (sc->getDeviceType() == APUSYS_DEVICE_MDLA ? kMdlaHdrSize : 0);
    }
    uint32_t scr = ofs, pdr = ofs + mScrListSize;
    wr<uint32_t>(b, 0x24, scr);
    wr<uint32_t>(b, 0x28, pdr);
    for (unsigned i = 0; i < n; i++) {
        apusysSubCmd *sc = mSubCmdList[i];
        wr<uint32_t>(b, scr, (uint32_t)sc->mSuccessorList.size());
        scr += 4;
        for (int s : sc->mSuccessorList) {
            if (s == sc->getIdx()) continue;  // [D] skipped but counted
            wr<uint32_t>(b, scr, (uint32_t)s);
            scr += 4;
        }
        wr<uint32_t>(b, pdr, (uint32_t)sc->mPredecessorList.size());
        pdr += 4;
    }
    mDirty = false;
    APC_V("cmd=%p built cmdbuf mem=%p fd=%d size=%u n=%u", this, mCmdBuf, mCmdBuf->getMemFd(), total, n);
    return true;
}

IApusysMem *apusysCmd::getCmdBuf() {
    bool dirty;
    {
        std::lock_guard<std::mutex> l(mMtx);
        dirty = mDirty;
    }
    if (dirty && !constructCmd()) return nullptr;  // [D] vtable +0x48
    std::lock_guard<std::mutex> l(mMtx);
    if (!mCmdBuf) APC_E("cmd buffer invalid(%p)", (void *)nullptr);
    return mCmdBuf;
}

bool setCmdIdToBuf(IApusysMem *cmdBuf, unsigned long long) {
    if (!cmdBuf) {
        APC_E("no cmdBuf");
        return false;
    }
    if (!cmdBuf->va) {
        APC_E("no cmdBuf va");
        return false;
    }
    wr<uint64_t>((uint8_t *)(uintptr_t)cmdBuf->va, 0x08, (uint64_t)(uintptr_t)cmdBuf);  // [D] id ignored
    return true;
}

bool apusysCmd::setCmdId(unsigned long long id) { return mCmdBuf ? setCmdIdToBuf(mCmdBuf, id) : (APC_E("no cmdBuf"), false); }

bool apc_check_cmd_valid(IApusysMem *cmdBuf) {
    if (!cmdBuf) { APC_E("invalid argument"); return false; }
    const uint8_t *b = (const uint8_t *)(uintptr_t)cmdBuf->va;
    if (!b) { APC_E("invalid cmdbuf addr(%p)", (void *)nullptr); return false; }
    if (rd<uint64_t>(b, 0) != kApuMagic) { APC_E("invalid magic number"); return false; }
    if (!rd<uint64_t>(b, 8)) { APC_E("invalid cmd id"); return false; }
    if (b[0x10] != 1) { APC_E("invalid cmd version(%d/%d)", b[0x10], 1); return false; }
    if (b[0x11] >= 32) { APC_E("invalid priority(%d)", b[0x11]); return false; }
    if (!rd<uint32_t>(b, 0x20)) { APC_E("invalid num of subcmd(%d)", 0); return false; }
    return true;
}

bool apusysCmd::checkCmdValid(IApusysMem *cmdBuf) { return apc_check_cmd_valid(cmdBuf); }

void apusysCmd::printCmdTime(IApusysMem *) {}

void apusysCmd::printCmd(IApusysMem *cmdBuf) {
    if (!cmdBuf) { APC_E("invalid argument"); return; }
    const uint8_t *b = (const uint8_t *)(uintptr_t)cmdBuf->va;
    if (!b) { APC_E("invalid cmdbuf addr(0x%llx)", 0ULL); return; }
    if (!apucompat::g_verbose) return;
    uint32_t n = rd<uint32_t>(b, 0x20);
    APC_V("cmd magic=0x%llx uid=0x%llx ver=%u prio=%u hard=%u soft=%u flags=0x%llx num_sc=%u scr=0x%x pdr=0x%x",
          (unsigned long long)rd<uint64_t>(b, 0), (unsigned long long)rd<uint64_t>(b, 8), b[0x10], b[0x11],
          rd<uint16_t>(b, 0x12), rd<uint16_t>(b, 0x14), (unsigned long long)rd<uint64_t>(b, 0x18), n,
          rd<uint32_t>(b, 0x24), rd<uint32_t>(b, 0x28));
    for (uint32_t i = 0; i < n && i < 64; i++) {
        uint32_t o = rd<uint32_t>(b, kHdrSize + 4 * i);
        if (o + kScHdrSize > cmdBuf->size) break;
        APC_V("  sc#%u @0x%x type=%u boost=%u pack=%u ctx=%u cb_size=%u cb=0x%x", i, o, rd<uint32_t>(b, o),
              b[o + 0x19], b[o + 0x1a], rd<uint32_t>(b, o + 0x1c), rd<uint32_t>(b, o + 0x20),
              rd<uint32_t>(b, o + 0x24));
    }
}

bool apusysCmd::markExecute() {
    std::lock_guard<std::mutex> l(mMtx);
    if (mExecuting) {
        APC_E("cmd(0x%llx) is executing by pid(%d/%d)", (unsigned long long)(uintptr_t)mCmdBuf, mExecPid, mExecTid);
        return false;
    }
    mExecuting = true;
    mExecPid = getpid();
    mExecTid = gettid();
    return true;
}

bool apusysCmd::unMarkExecute() {
    std::lock_guard<std::mutex> l(mMtx);
    if (!mExecuting) APC_W("cmd(0x%llx) is not executed", (unsigned long long)(uintptr_t)mCmdBuf);
    mExecuting = false;
    mExecPid = 0;
    mExecTid = 0;
    return true;
}

bool apusysCmd::setFence(bool en) {  // [D] flags bit1 FENCE_EXEC, rewrites header if present
    mFence = en;
    set_flags64(this, (flags64(this) & ~2ULL) | (en ? 2ULL : 0ULL));
    if (mCmdBuf) _setCmdPropertyToBuf();
    return true;
}

bool apusysCmd::getFence(apusysCmdFence &f) {
    if (!mCmdBuf || mSubCmdList.empty()) return false;
    uint32_t off = kHdrSize + 4 * (uint32_t)mSubCmdList.size();
    if (off > mCmdBuf->size || !mCmdBuf->va) return false;
    const uint8_t *b = (const uint8_t *)(uintptr_t)mCmdBuf->va;
    f.fd = rd<uint64_t>(b, off);
    f.totalTime = rd<uint32_t>(b, off + 8);
    f.status = rd<uint32_t>(b, off + 12);
    return true;
}

// =============================================================================================
// apusysDev / apusysFirmware
// =============================================================================================
apusysDev::apusysDev() : mDevType(-1), mIdx(-1), mHandle(0) {}
apusysDev::~apusysDev() {}

apusysFirmware::apusysFirmware() : mName(""), mDevType(-1), mIdx(-1), mMagic(0), mFwBuf(nullptr) {}
apusysFirmware::~apusysFirmware() {}
