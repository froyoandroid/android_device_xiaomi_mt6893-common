// apusys_abi.h -- binary-compatible re-declaration of the STOCK MT6893 libapusys.so
// ("apusys 1.1" userspace API), reverse engineered from
//   vendor/lib64/libapusys.so  md5 7297cfcd96bd244b5f4d6f27fbb8a238  (primary)
//   vendor/lib/libapusys.so    md5 2aeb9cb8c034ae9952f5ebf4c4a7f7ef  (32-bit, sizes cross-checked)
//
// Build with the Android libc++ (std::__1, ABI v1) and -fno-rtti (stock vtables carry
// offset-to-top 0 / typeinfo 0, i.e. no RTTI). All classes here must be compiled with the
// same member order: the layouts below are asserted at the end of the file.
//
// Verification legend used in comments:
//   [D] read directly from disassembly / relocations of the stock binary
//   [I] inferred from usage (names, semantics), layout-neutral
//   [G] guessed name only (no symbol/string evidence); offset/size still [D] where stated
//
// Interface classes (IApusys*) have no emitted vtable/typeinfo in the stock lib: they are
// pure-virtual headers. Their slot ORDER is fixed by the concrete vtables in .data.rel.ro.

#pragma once
#include <stddef.h>
#include <stdint.h>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

// ---------------------------------------------------------------------------
// Enums (values [D] from call sites; names [I])
// ---------------------------------------------------------------------------
typedef enum {
    APUSYS_DEVICE_NONE   = 0,
    APUSYS_DEVICE_SAMPLE = 1,
    APUSYS_DEVICE_MDLA   = 2,  // [D] subcmd gets +12 B apu_mdla_hdr when type==2
    APUSYS_DEVICE_VPU    = 3,  // [D] libvpu passes 3
    APUSYS_DEVICE_EDMA   = 4,  // [I] kernel apusys_device.h order
    APUSYS_DEVICE_5      = 5,  // [I] 6.12 header: EDMA_LITE; stock lib only tracks types 0..5
    APUSYS_DEVICE_MAX    = 6,  // [D] per-type counter vector has 6 entries; packSubCmd rejects >=6
} APUSYS_DEVICE_E;

typedef enum {
    APUSYS_USER_MEM_DRAM = 0,  // [D] memAlloc(...,0) -> DRAM allocator (+memSync)
    APUSYS_USER_MEM_VLM  = 1,  // [D] memAlloc(...,1) -> vlmAllocator
    APUSYS_USER_MEM_MAX,
} APUSYS_USER_MEM_E;

// ---------------------------------------------------------------------------
// Public PODs
// ---------------------------------------------------------------------------
// 8 bytes, align 2 [D]: libvpu passes &req[0x12]; setCmdProperty loads it as one 8-byte word.
struct apusysCmdProp {
    uint8_t  priority;   // +0 [D] valid 0..32 (>=0x21 rejected)        -> apu_cmd_hdr.priority (+0x11)
    uint16_t softLimit;  // +2 [D] offset; name [I] (goes to hdr +0x14 = soft_limit in 4.14 uapi)
    uint16_t hardLimit;  // +4 [D] offset; name [I] (goes to hdr +0x12 = hard_limit)
    uint8_t  powerSave;  // +6 [D] OR'ed into cmd flags bit0 (HDR_FLAG_MASK_POWER_SAVE)
};

// 20 bytes, align 4 [D]
struct apusysSubCmdTuneParam {
    uint8_t  boostVal;     // +0x00 [D] valid 0..100 or 0xFF(=none); -> sc_hdr.boost_val (+0x19)
    uint32_t estimateTime; // +0x04 [D] offset; name [G]; -> sc_hdr +0x04 (driver_time slot in 4.14 uapi)
    uint32_t suggestTime;  // +0x08 [D] -> sc_hdr +0x0c suggest_time
    uint32_t bandwidth;    // +0x0c [D] -> sc_hdr +0x10 bandwidth
    uint8_t  tcmForce;     // +0x10 [D] -> sc_hdr +0x18 tcm_force
};

// 16 bytes [D] (filled from the command buffer after execution)
struct apusysSubCmdRunInfo {
    uint32_t bandwidth;  // sc_hdr +0x10
    uint32_t tcmUsage;   // sc_hdr +0x14
    uint32_t execTime;   // sc_hdr +0x04 (driver_time)
    uint32_t ipTime;     // sc_hdr +0x08
};

// 16 bytes [D] == struct apu_fence_hdr
struct apusysCmdFence {
    uint64_t fd;         // sync_file fd written by the kernel (low 32 bits used)
    uint32_t totalTime;
    uint32_t status;
};

// ---------------------------------------------------------------------------
// Interfaces (pure virtual; slot order [D] from concrete vtables)
// ---------------------------------------------------------------------------
class IApusysMem {
public:
    virtual ~IApusysMem() {}            // slot 0/1 (complete / deleting)
    virtual int getMemFd() = 0;         // slot 2 (+0x10)

    // public data, read inline by consumers (libvpu reads va/iova/size) [D]
    uint64_t va;         // +0x08 [D] CPU mapping
    uint32_t iova;       // +0x10 [D] APU device address (kernel MEM_MAP/ALLOC result)
    uint32_t iova_size;  // +0x14 [D] kernel apusys_mem.iova_size
    uint32_t offset;     // +0x18 [D] always written 0; name [G]
    uint32_t size;       // +0x1c [D] requested size (cmd/ucmd/fw ioctls use it as length)
    uint32_t align;      // +0x20 [D] passed back to MEM_UNMAP/UNIMPORT; alloc stores 0
    uint32_t cache;      // +0x24 [D] never written by libapusys (zero/garbage); name [G]
    uint64_t khandle;    // +0x28 [D] kernel apusys_mem.khandle
    int      mem_type;   // +0x30 [D] 0 = DRAM (ion/dma/aosp), 1 = VLM; memFree dispatches on it
    // sizeof 0x38, data size 0x34: derived classes reuse the tail padding (fd at +0x34)
};

class IApusysSubCmd {
public:
    virtual ~IApusysSubCmd() {}                                   // 0,1
    virtual int      getDeviceType() = 0;                         // 2 (+0x10)
    virtual int      getIdx() = 0;                                // 3 (+0x18)
    virtual bool     setCtxId(unsigned int ctxId) = 0;            // 4 (+0x20)
    virtual unsigned int getCtxId() = 0;                          // 5 (+0x28)
    virtual bool     getRunInfo(apusysSubCmdRunInfo &info) = 0;   // 6 (+0x30)
    virtual apusysSubCmdTuneParam &getTuneParam() = 0;            // 7 (+0x38)
    virtual bool     setTuneParam(apusysSubCmdTuneParam &p) = 0;  // 8 (+0x40)
};

class IApusysCmd {
public:
    virtual ~IApusysCmd() {}                                                                // 0,1
    virtual unsigned int size() = 0;                                                        // 2 (+0x10) number of subcmds
    virtual apusysCmdProp &getCmdProperty() = 0;                                            // 3 (+0x18)
    virtual bool setCmdProperty(const apusysCmdProp &prop) = 0;                             // 4 (+0x20)
    virtual int  addSubCmd(IApusysMem *buf, APUSYS_DEVICE_E type, std::vector<int> &dep) = 0;                  // 5 (+0x28)
    virtual int  addSubCmd(IApusysMem *buf, APUSYS_DEVICE_E type, std::vector<int> &dep, unsigned int ctxId) = 0; // 6 (+0x30)
    virtual IApusysSubCmd *getSubCmd(int idx) = 0;                                          // 7 (+0x38)
    virtual int  packSubCmd(IApusysMem *buf, APUSYS_DEVICE_E type, int targetIdx) = 0;      // 8 (+0x40)
    virtual bool constructCmd() = 0;                                                        // 9 (+0x48)
};

class IApusysDev {
public:
    virtual ~IApusysDev() {}  // only slots 0/1
};

class IApusysFirmware {
public:
    virtual ~IApusysFirmware() {}  // only slots 0/1
};

class IApusysEngine {
public:
    virtual ~IApusysEngine() {}                                                              //  0,1
    virtual IApusysCmd *initCmd() = 0;                                                       //  2 +0x10
    virtual bool destroyCmd(IApusysCmd *cmd) = 0;                                            //  3 +0x18
    virtual bool runCmd(IApusysCmd *cmd) = 0;                                                //  4 +0x20
    virtual bool runCmdAsync(IApusysCmd *cmd) = 0;                                           //  5 +0x28
    virtual bool waitCmd(IApusysCmd *cmd) = 0;                                               //  6 +0x30
    virtual bool runCmd(IApusysMem *cmdBuf) = 0;                                             //  7 +0x38
    virtual bool runCmdAsync(IApusysMem *cmdBuf) = 0;                                        //  8 +0x40
    virtual bool waitCmd(IApusysMem *cmdBuf) = 0;                                            //  9 +0x48
    virtual bool checkCmdValid(IApusysMem *cmdBuf) = 0;                                      // 10 +0x50
    virtual bool sendUserCmdBuf(IApusysMem *buf, APUSYS_DEVICE_E type) = 0;                  // 11 +0x58
    virtual bool sendUserCmdBuf(IApusysMem *buf, APUSYS_DEVICE_E type, int idx) = 0;         // 12 +0x60
    virtual IApusysMem *memAlloc(size_t size) = 0;                                           // 13 +0x68
    virtual IApusysMem *memAlloc(size_t size, unsigned int align) = 0;                       // 14 +0x70
    virtual IApusysMem *memAlloc(size_t size, unsigned int align, unsigned int cache) = 0;   // 15 +0x78
    virtual IApusysMem *memAlloc(size_t size, unsigned int align, unsigned int cache,
                                 APUSYS_USER_MEM_E type) = 0;                                // 16 +0x80
    virtual bool memFree(IApusysMem *mem) = 0;                                               // 17 +0x88
    virtual bool memSync(IApusysMem *mem) = 0;                                               // 18 +0x90
    virtual bool memInvalidate(IApusysMem *mem) = 0;                                         // 19 +0x98
    virtual IApusysMem *memImport(int shareFd, unsigned int size) = 0;                       // 20 +0xa0
    virtual bool memUnImport(IApusysMem *mem) = 0;                                           // 21 +0xa8
    virtual int  getDeviceNum(APUSYS_DEVICE_E type) = 0;                                     // 22 +0xb0
    virtual IApusysDev *devAlloc(APUSYS_DEVICE_E type) = 0;                                  // 23 +0xb8
    virtual bool devFree(IApusysDev *dev) = 0;                                               // 24 +0xc0
    virtual bool setPower(APUSYS_DEVICE_E type, unsigned int idx, unsigned int boost) = 0;   // 25 +0xc8
    virtual IApusysFirmware *loadFirmware(APUSYS_DEVICE_E type, unsigned int magic, unsigned int idx,
                                          std::string name, IApusysMem *fwBuf) = 0;          // 26 +0xd0
    virtual bool unloadFirmware(IApusysFirmware *fw) = 0;                                    // 27 +0xd8

    static IApusysEngine *createInstance(const char *userName);  // new apusysEngine(userName) (0x160 B)
    static bool deleteInstance(IApusysEngine *engine);           // virtual delete; false if NULL
};

// ---------------------------------------------------------------------------
// Concrete classes (exported; layouts [D])
// ---------------------------------------------------------------------------
class apusysCmd;

class apusysSubCmd : public IApusysSubCmd {
public:
    apusysSubCmd(int idx, int devType, IApusysMem *subCmdBuf, apusysCmd *parent);
    virtual ~apusysSubCmd();
    int  getDeviceType() override;
    int  getIdx() override;
    bool setCtxId(unsigned int ctxId) override;   // always returns true (warns if ctx > idx)
    unsigned int getCtxId() override;
    bool getRunInfo(apusysSubCmdRunInfo &info) override;
    apusysSubCmdTuneParam &getTuneParam() override;
    bool setTuneParam(apusysSubCmdTuneParam &p) override;

    // non-virtual, exported
    unsigned int _getBandwidthFromBuf();
    apusysCmd   *_getParentCmd();
    unsigned int _getExecTimeFromBuf();
    unsigned int _getIpTimeFromBuf();
    unsigned int _getTcmUsageFromBuf();
    void         _setDirtyFlag();
    IApusysMem  *getSubCmdBuf();
    void         setInfoEntry(unsigned long long scHdrVa);
    void         setPredecessorList(std::vector<int> &l);
    std::vector<int> &getPredecessorList();
    void         setSuccessorList(std::vector<int> &l);
    std::vector<int> &getSuccessorList();
    void         setPackId(unsigned int id);
    unsigned int getPackId();
    void         setIdx(int idx);
    bool         constructHeader();
    bool         setIOParam();

    // data                                     LP64   ILP32
    int                   mDevType;          // 0x08   0x04
    int                   mIdx;              // 0x0c   0x08
    IApusysMem           *mSubCmdBuf;        // 0x10   0x0c
    std::vector<int>      mPredecessorList;  // 0x18   0x10
    std::vector<int>      mSuccessorList;    // 0x30   0x1c
    unsigned int          mCtxId;            // 0x48   0x28
    unsigned int          mPackId;           // 0x4c   0x2c
    unsigned long long    mInfoEntry;        // 0x50   0x30  VA of this subcmd's apu_sc_hdr_cmn in cmd buf
    apusysSubCmdTuneParam mTuneParam;        // 0x58   0x38
    bool                  mDirty;            // 0x6c   0x4c  (set by _setDirtyFlag, never read) [D]
    apusysCmd            *mParent;           // 0x70   0x50
};                                           // size 0x78 / 0x58

class apusysCmd : public IApusysCmd {
public:
    explicit apusysCmd(IApusysEngine *engine);
    virtual ~apusysCmd();
    unsigned int   size() override;
    apusysCmdProp &getCmdProperty() override;
    bool setCmdProperty(const apusysCmdProp &prop) override;
    int  addSubCmd(IApusysMem *buf, APUSYS_DEVICE_E type, std::vector<int> &dep) override;
    int  addSubCmd(IApusysMem *buf, APUSYS_DEVICE_E type, std::vector<int> &dep, unsigned int ctxId) override;
    IApusysSubCmd *getSubCmd(int idx) override;
    int  packSubCmd(IApusysMem *buf, APUSYS_DEVICE_E type, int targetIdx) override;
    bool constructCmd() override;

    // non-virtual, exported
    IApusysMem *getCmdBuf();
    unsigned int _calcCmdSize();
    bool _setCmdPropertyToBuf();
    unsigned long long getCmdId();             // returns (u64)mCmdBuf
    bool setCmdId(unsigned long long id);      // ignores id, writes (u64)mCmdBuf into hdr.uid
    bool checkCmdValid(IApusysMem *cmdBuf);
    void printCmdTime(IApusysMem *cmdBuf);     // empty in stock
    void printCmd(IApusysMem *cmdBuf);         // logging only
    bool markExecute();
    bool unMarkExecute();
    bool setFence(bool en);
    bool getFence(apusysCmdFence &f);

    // data                                     LP64   ILP32
    unsigned int                mScrListSize;  // 0x08 0x04  bytes of successor list (4/sc + 4/edge)
    IApusysMem                 *mCmdBuf;       // 0x10 0x08
    std::vector<int>            mUnused18;     // 0x18 0x0c  never used except dtor [D]; element type [G]
    std::vector<apusysSubCmd *> mSubCmdList;   // 0x30 0x18
    std::vector<int>            mDevNumList;   // 0x48 0x24  per-device-type subcmd count, 6 entries
    unsigned int                mPackIdCnt;    // 0x60 0x30
    std::mutex                  mMtx;          // 0x64 0x34
    bool                        mDirty;        // 0x8c 0x38  rebuild cmd buffer on next constructCmd
    int                         mExecPid;      // 0x90 0x3c
    int                         mExecTid;      // 0x94 0x40
    bool                        mExecuting;    // 0x98 0x44
    bool                        mFence;        // 0x99 0x45
    IApusysEngine              *mEngine;       // 0xa0 0x48
    apusysCmdProp               mProp;         // 0xa8 0x4c
    uint32_t                    mFlags[2];     // 0xb0 0x54  64-bit apu_cmd_hdr.flags, but only 4-aligned on ILP32 [D]
};                                             // size 0xb8 / 0x5c

class apusysDev : public IApusysDev {
public:
    apusysDev();        // type=-1, idx=-1, handle=0
    virtual ~apusysDev();
    int                mDevType;  // 0x08 / 0x04
    int                mIdx;      // 0x0c / 0x08  (kernel dev_idx)
    unsigned long long mHandle;   // 0x10 / 0x10  (kernel handle)
};                                // size 0x18 / 0x18

class apusysFirmware : public IApusysFirmware {
public:
    apusysFirmware();   // name="", type=-1, idx=-1, magic=0, buf=NULL
    virtual ~apusysFirmware();
    std::string  mName;     // 0x08 / 0x04
    int          mDevType;  // 0x20 / 0x10
    int          mIdx;      // 0x24 / 0x14
    unsigned int mMagic;    // 0x28 / 0x18
    IApusysMem  *mFwBuf;    // 0x30 / 0x1c
};                          // size 0x38 / 0x20

// Allocator base: not exported, name [G]. Vtable shape shared by all four allocators [D].
class apusysAllocator {
public:
    virtual ~apusysAllocator() {}
    virtual IApusysMem *alloc(unsigned int size, unsigned int align, unsigned int cache) = 0; // +0x10
    virtual bool free(IApusysMem *mem) = 0;                                                   // +0x18
    virtual bool flush(IApusysMem *mem) = 0;                                                  // +0x20
    virtual bool invalidate(IApusysMem *mem) = 0;                                             // +0x28
    virtual IApusysMem *import(int shareFd, unsigned int size) = 0;                           // +0x30
    virtual bool unimport(IApusysMem *mem) = 0;                                               // +0x38
    std::vector<IApusysMem *> mMemList;  // 0x08 / 0x04
};                                       // size 0x20 / 0x10

struct apusysHsInfo {             // copy of the HANDSHAKE_BEGIN reply, name [G]
    unsigned long long magic;      // +0x00
    unsigned char      cmdVersion; // +0x08
    unsigned long long devSupport; // +0x10
    unsigned int       memSupport; // +0x18  bit0 ION, bit1 DMA, bit2 VLM, bit3 ION_AOSP
    unsigned int       vlmStart;   // +0x1c
    unsigned int       vlmSize;    // +0x20
};                                 // size 0x28 (both ABIs)

class apusysEngine : public IApusysEngine {
public:
    apusysEngine();                       // == apusysEngine("defaultUser")
    explicit apusysEngine(const char *userName);
    virtual ~apusysEngine();
    IApusysCmd *initCmd() override;
    bool destroyCmd(IApusysCmd *cmd) override;
    bool runCmd(IApusysCmd *cmd) override;
    bool runCmdAsync(IApusysCmd *cmd) override;
    bool waitCmd(IApusysCmd *cmd) override;
    bool runCmd(IApusysMem *cmdBuf) override;
    bool runCmdAsync(IApusysMem *cmdBuf) override;
    bool waitCmd(IApusysMem *cmdBuf) override;
    bool checkCmdValid(IApusysMem *cmdBuf) override;
    bool sendUserCmdBuf(IApusysMem *buf, APUSYS_DEVICE_E type) override;
    bool sendUserCmdBuf(IApusysMem *buf, APUSYS_DEVICE_E type, int idx) override;
    IApusysMem *memAlloc(size_t size) override;
    IApusysMem *memAlloc(size_t size, unsigned int align) override;
    IApusysMem *memAlloc(size_t size, unsigned int align, unsigned int cache) override;
    IApusysMem *memAlloc(size_t size, unsigned int align, unsigned int cache, APUSYS_USER_MEM_E type) override;
    bool memFree(IApusysMem *mem) override;
    bool memSync(IApusysMem *mem) override;
    bool memInvalidate(IApusysMem *mem) override;
    IApusysMem *memImport(int shareFd, unsigned int size) override;
    bool memUnImport(IApusysMem *mem) override;
    int  getDeviceNum(APUSYS_DEVICE_E type) override;
    IApusysDev *devAlloc(APUSYS_DEVICE_E type) override;
    bool devFree(IApusysDev *dev) override;
    bool setPower(APUSYS_DEVICE_E type, unsigned int idx, unsigned int boost) override;
    IApusysFirmware *loadFirmware(APUSYS_DEVICE_E type, unsigned int magic, unsigned int idx,
                                  std::string name, IApusysMem *fwBuf) override;
    bool unloadFirmware(IApusysFirmware *fw) override;

    // data                                                         LP64   ILP32
    int                          mFd;          // /dev/apusys       0x008  0x04
    std::string                  mUserName;    //                   0x010  0x08
    int                          mPid;         // getpid()          0x028  0x14
    std::vector<apusysDev *>     mDevList;     //                   0x030  0x18
    std::mutex                   mDevMtx;      //                   0x048  0x24
    std::unordered_map<unsigned long long, unsigned long long>
                                 mAsyncCmdMap; // IApusysMem* -> kernel cmd_id   0x070 0x28
    std::mutex                   mAsyncCmdMtx; //                   0x098  0x3c
    std::unordered_map<unsigned long long, unsigned long long>
                                 mFwMap;       // apusysFirmware* -> IApusysMem* 0x0c0 0x40
    std::mutex                   mFwMtx;       //                   0x0e8  0x54
    std::map<int, int>           mDevNumMap;   // dev type -> core num (QUERY_DEV) 0x110 0x58
    apusysHsInfo                 mHsInfo;      //                   0x128  0x68
    apusysAllocator             *mMemAllocator;// DRAM allocator    0x150  0x90
    apusysAllocator             *mVlmAllocator;//                   0x158  0x94
};                                             // size 0x160 / 0x98   (libvpu's VpuStreamImp puts its
                                               //  secondary VpuStream vptr at +0x160: size is ABI!)

// ---- memory objects (tail-pad reuse: first derived field lands at +0x34) ----
class apusysIonMem : public IApusysMem {
public:
    apusysIonMem();
    virtual ~apusysIonMem();
    int getMemFd() override;   // returns mShareFd
    int                mShareFd;    // 0x34 [D] ion_share() fd (import: caller's fd, not dup'd)
    int                mIonHandle;  // 0x38 [D] ion_user_handle_t
    int                mRsv3c;      // 0x3c [D] zeroed, unused
    unsigned long long mRsv40;      // 0x40 [D] zeroed, unused
};                                  // size 0x48 (both ABIs)

class apusysIonAospMem : public IApusysMem {
public:
    apusysIonAospMem();
    virtual ~apusysIonAospMem();
    int getMemFd() override;   // returns mFd
    int                mFd;         // 0x34 dma-buf fd from ion_alloc_fd
    int                mRsv38;      // 0x38
    int                mRsv3c;      // 0x3c
    unsigned long long mRsv40;      // 0x40
};                                  // size 0x48

class apusysDmaMem : public IApusysMem {
public:
    apusysDmaMem();
    virtual ~apusysDmaMem();
    int getMemFd() override;   // returns mFd -- stock alloc leaves it 0 [D]
    int mFd;                        // 0x34
};                                  // size 0x38

class apusysVlmMem : public IApusysMem {
public:
    apusysVlmMem();
    virtual ~apusysVlmMem();
    int getMemFd() override;   // always 0
    int mRsv34;                     // 0x34 (size stays 0x38)
};

// ---- allocators (exported but not used by consumers) ----
class vlmAllocator : public apusysAllocator {
public:
    vlmAllocator(unsigned int vlmStart, unsigned int vlmSize);
    virtual ~vlmAllocator();
    IApusysMem *alloc(unsigned int size, unsigned int align, unsigned int cache) override;
    bool free(IApusysMem *mem) override;
    bool flush(IApusysMem *mem) override;       // unsupported -> false
    bool invalidate(IApusysMem *mem) override;  // unsupported -> false
    IApusysMem *import(int shareFd, unsigned int size) override;  // unsupported -> NULL
    bool unimport(IApusysMem *mem) override;    // unsupported -> false
    std::mutex   mMtx;       // 0x20 / 0x10
    unsigned int mVlmStart;  // 0x48 / 0x14
    unsigned int mVlmSize;   // 0x4c / 0x18
};                           // size 0x50 / 0x1c

class ionAllocator : public apusysAllocator {
public:
    explicit ionAllocator(int apusysFd);
    virtual ~ionAllocator();
    IApusysMem *alloc(unsigned int size, unsigned int align, unsigned int cache) override;
    bool free(IApusysMem *mem) override;
    bool flush(IApusysMem *mem) override;
    bool invalidate(IApusysMem *mem) override;
    IApusysMem *import(int shareFd, unsigned int size) override;
    bool unimport(IApusysMem *mem) override;
    void setBufDbgName(apusysIonMem *mem);
    void print(IApusysMem *mem);
    std::mutex  mMtx;         // 0x20 / 0x10
    std::string mDbgName;     // 0x48 / 0x14  "apusysMemAllocator:<thread>:<tid>"
    std::string mProgName;    // 0x60 / 0x20  getprogname()
    int         mApusysFd;    // 0x78 / 0x2c
    int         mLogEnable;   // 0x7c / 0x30  vendor.camera.ion.alloc.free.log.enable
    static int        mIonFd;        // init -1, shared mt_ion_open() fd
    static int        mIonFdRefCnt;
    static std::mutex mIonFdMutex;
};                            // size 0x80 / 0x34

class ionAospAllocator : public apusysAllocator {
public:
    explicit ionAospAllocator(int apusysFd);
    virtual ~ionAospAllocator();
    IApusysMem *alloc(unsigned int size, unsigned int align, unsigned int cache) override;
    bool free(IApusysMem *mem) override;
    bool flush(IApusysMem *mem) override;
    bool invalidate(IApusysMem *mem) override;
    IApusysMem *import(int shareFd, unsigned int size) override;
    bool unimport(IApusysMem *mem) override;
    void print(IApusysMem *mem);
    std::mutex mMtx;       // 0x20 / 0x10
    int        mApusysFd;  // 0x48 / 0x14
    int        mIonFd;     // 0x4c / 0x18  open("/dev/ion")
};                         // size 0x50 / 0x1c

class dmaAllocator : public apusysAllocator {
public:
    explicit dmaAllocator(int apusysFd);
    virtual ~dmaAllocator();
    IApusysMem *alloc(unsigned int size);  // non-virtual: alloc(size, 0x1000, 0)
    IApusysMem *alloc(unsigned int size, unsigned int align, unsigned int cache) override;
    bool free(IApusysMem *mem) override;
    bool flush(IApusysMem *mem) override;       // msync(va,size,MS_SYNC|MS_INVALIDATE)
    bool invalidate(IApusysMem *mem) override;  // msync(va,size,MS_INVALIDATE)
    IApusysMem *import(int shareFd, unsigned int size) override;  // unsupported -> NULL
    bool unimport(IApusysMem *mem) override;    // unsupported -> false
    int mApusysFd;  // 0x20 / 0x10
};                  // size 0x28 / 0x14

// free function [D]
bool setCmdIdToBuf(IApusysMem *cmdBuf, unsigned long long id);  // ignores id: hdr.uid = (u64)cmdBuf

extern int gLogLevel;   // debug.apusys.loglevel  (bit0 info, bit1 debug, bit3 mem dump)
extern int gPrintTime;  // debug.apusys.printtime

// ---------------------------------------------------------------------------
// Layout assertions (all values [D]; ILP32 sizes cross-checked against vendor/lib)
// ---------------------------------------------------------------------------
#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
#endif
static_assert(sizeof(apusysCmdProp) == 8 && alignof(apusysCmdProp) == 2, "apusysCmdProp");
static_assert(offsetof(apusysCmdProp, softLimit) == 2 && offsetof(apusysCmdProp, hardLimit) == 4 &&
              offsetof(apusysCmdProp, powerSave) == 6, "apusysCmdProp fields");
static_assert(sizeof(apusysSubCmdTuneParam) == 0x14 && offsetof(apusysSubCmdTuneParam, tcmForce) == 0x10, "tune");
static_assert(sizeof(apusysSubCmdRunInfo) == 0x10, "runinfo");
static_assert(sizeof(apusysCmdFence) == 0x10, "fence");
static_assert(sizeof(apusysHsInfo) == 0x28 && offsetof(apusysHsInfo, memSupport) == 0x18, "hs");
// IApusysMem is identical on both ABIs (va is u64)
static_assert(offsetof(IApusysMem, va) == 0x08 && offsetof(IApusysMem, iova) == 0x10 &&
              offsetof(IApusysMem, size) == 0x1c && offsetof(IApusysMem, align) == 0x20 &&
              offsetof(IApusysMem, khandle) == 0x28 && offsetof(IApusysMem, mem_type) == 0x30, "IApusysMem");
static_assert(sizeof(IApusysMem) == 0x38, "IApusysMem size");
static_assert(offsetof(apusysIonMem, mShareFd) == 0x34 && offsetof(apusysIonMem, mIonHandle) == 0x38 &&
              sizeof(apusysIonMem) == 0x48, "ionmem");
static_assert(offsetof(apusysIonAospMem, mFd) == 0x34 && sizeof(apusysIonAospMem) == 0x48, "aospmem");
static_assert(offsetof(apusysDmaMem, mFd) == 0x34 && sizeof(apusysDmaMem) == 0x38, "dmamem");
static_assert(sizeof(apusysVlmMem) == 0x38, "vlmmem");
#if defined(__LP64__)
static_assert(sizeof(std::mutex) == 40, "bionic LP64 pthread_mutex_t is 40 bytes");
static_assert(offsetof(apusysSubCmd, mDevType) == 0x08 && offsetof(apusysSubCmd, mIdx) == 0x0c &&
              offsetof(apusysSubCmd, mSubCmdBuf) == 0x10 && offsetof(apusysSubCmd, mPredecessorList) == 0x18 &&
              offsetof(apusysSubCmd, mSuccessorList) == 0x30 && offsetof(apusysSubCmd, mCtxId) == 0x48 &&
              offsetof(apusysSubCmd, mPackId) == 0x4c && offsetof(apusysSubCmd, mInfoEntry) == 0x50 &&
              offsetof(apusysSubCmd, mTuneParam) == 0x58 && offsetof(apusysSubCmd, mDirty) == 0x6c &&
              offsetof(apusysSubCmd, mParent) == 0x70 && sizeof(apusysSubCmd) == 0x78, "apusysSubCmd");
static_assert(offsetof(apusysCmd, mScrListSize) == 0x08 && offsetof(apusysCmd, mCmdBuf) == 0x10 &&
              offsetof(apusysCmd, mSubCmdList) == 0x30 && offsetof(apusysCmd, mDevNumList) == 0x48 &&
              offsetof(apusysCmd, mPackIdCnt) == 0x60 && offsetof(apusysCmd, mMtx) == 0x64 &&
              offsetof(apusysCmd, mDirty) == 0x8c && offsetof(apusysCmd, mExecPid) == 0x90 &&
              offsetof(apusysCmd, mExecuting) == 0x98 && offsetof(apusysCmd, mFence) == 0x99 &&
              offsetof(apusysCmd, mEngine) == 0xa0 && offsetof(apusysCmd, mProp) == 0xa8 &&
              offsetof(apusysCmd, mFlags) == 0xb0 && sizeof(apusysCmd) == 0xb8, "apusysCmd");
static_assert(offsetof(apusysDev, mHandle) == 0x10 && sizeof(apusysDev) == 0x18, "apusysDev");
static_assert(offsetof(apusysFirmware, mDevType) == 0x20 && offsetof(apusysFirmware, mFwBuf) == 0x30 &&
              sizeof(apusysFirmware) == 0x38, "apusysFirmware");
static_assert(offsetof(apusysEngine, mFd) == 0x08 && offsetof(apusysEngine, mUserName) == 0x10 &&
              offsetof(apusysEngine, mPid) == 0x28 && offsetof(apusysEngine, mDevList) == 0x30 &&
              offsetof(apusysEngine, mDevMtx) == 0x48 && offsetof(apusysEngine, mAsyncCmdMap) == 0x70 &&
              offsetof(apusysEngine, mAsyncCmdMtx) == 0x98 && offsetof(apusysEngine, mFwMap) == 0xc0 &&
              offsetof(apusysEngine, mFwMtx) == 0xe8 && offsetof(apusysEngine, mDevNumMap) == 0x110 &&
              offsetof(apusysEngine, mHsInfo) == 0x128 && offsetof(apusysEngine, mMemAllocator) == 0x150 &&
              offsetof(apusysEngine, mVlmAllocator) == 0x158 && sizeof(apusysEngine) == 0x160, "apusysEngine");
static_assert(sizeof(vlmAllocator) == 0x50 && offsetof(vlmAllocator, mVlmStart) == 0x48, "vlmAllocator");
static_assert(sizeof(ionAllocator) == 0x80 && offsetof(ionAllocator, mApusysFd) == 0x78, "ionAllocator");
static_assert(sizeof(ionAospAllocator) == 0x50 && offsetof(ionAospAllocator, mIonFd) == 0x4c, "ionAospAllocator");
static_assert(sizeof(dmaAllocator) == 0x28 && offsetof(dmaAllocator, mApusysFd) == 0x20, "dmaAllocator");
#else  // ILP32 (armeabi-v7a): object sizes from operator new() call sites in vendor/lib/libapusys.so
static_assert(sizeof(apusysSubCmd) == 0x58 && offsetof(apusysSubCmd, mTuneParam) == 0x38, "apusysSubCmd32");
static_assert(sizeof(apusysCmd) == 0x5c && offsetof(apusysCmd, mMtx) == 0x34 && offsetof(apusysCmd, mEngine) == 0x48 &&
              offsetof(apusysCmd, mProp) == 0x4c && offsetof(apusysCmd, mFlags) == 0x54, "apusysCmd32");
static_assert(sizeof(apusysDev) == 0x18, "apusysDev32");
static_assert(sizeof(apusysFirmware) == 0x20, "apusysFirmware32");
static_assert(sizeof(apusysEngine) == 0x98 && offsetof(apusysEngine, mAsyncCmdMap) == 0x28 &&
              offsetof(apusysEngine, mDevNumMap) == 0x58 && offsetof(apusysEngine, mHsInfo) == 0x68 &&
              offsetof(apusysEngine, mMemAllocator) == 0x90, "apusysEngine32");
#endif
#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
