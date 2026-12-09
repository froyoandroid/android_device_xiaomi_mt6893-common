/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <android/hardware/graphics/mapper/IMapper.h>
#include <log/log.h>

#include <atomic>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <dlfcn.h>
#include <elf.h>
#include <functional>
#include <link.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace {

constexpr const char* kExtTag = "r56ext";
constexpr const char* kMapperTag = "r56mapper5";

constexpr const char* kMapper4ImplLib = "android.hardware.graphics.mapper@4.0-impl-mediatek.so";
constexpr const char* kGetMetadataSym =
        "_ZN3arm6mapper6common12get_metadataEPK16private_handle_t"
        "RKN7android8hardware8graphics6mapper4V4_07IMapper12MetadataTypeE"
        "NSt3__18functionIFvNS9_5ErrorERKNS6_8hidl_vecIhEEEEE";
constexpr const char* kStandardMetadataTypeName =
        "android.hardware.graphics.common.StandardMetadataType";

// ABI-exact views of android::hardware::hidl_string, hidl_vec<uint8_t>,
// IMapper@4.0::MetadataType, and IMapper@4.0::Error so libmali_r56ext avoids
// extra HIDL DT_NEEDED entries in the sphal namespace.
struct HidlString {
    const char* mBuffer;
    uint32_t mSize;
    bool mOwnsBuffer;
    uint8_t mPad[3];
};
static_assert(sizeof(HidlString) == 16);
static_assert(offsetof(HidlString, mBuffer) == 0);
static_assert(offsetof(HidlString, mSize) == 8);
static_assert(offsetof(HidlString, mOwnsBuffer) == 12);

struct HidlVecU8 {
    const uint8_t* mBuffer;
    uint32_t mSize;
    bool mOwnsBuffer;
    uint8_t mPad[3];
};
static_assert(sizeof(HidlVecU8) == 16);
static_assert(offsetof(HidlVecU8, mBuffer) == 0);
static_assert(offsetof(HidlVecU8, mSize) == 8);
static_assert(offsetof(HidlVecU8, mOwnsBuffer) == 12);

struct HidlMetadataType {
    HidlString name;
    int64_t value;
};
static_assert(sizeof(HidlMetadataType) == 24);
static_assert(offsetof(HidlMetadataType, value) == 16);

enum class HidlError : int32_t {
    NONE = 0,
    BAD_DESCRIPTOR = 1,
    BAD_BUFFER = 2,
    BAD_VALUE = 3,
    NO_RESOURCES = 5,
    UNSUPPORTED = 7,
};

using GetMetadataCallback = std::function<void(HidlError, const HidlVecU8&)>;
using GetMetadataFn = void (*)(const void* handle, const HidlMetadataType& metadataType,
                               GetMetadataCallback cb);

pthread_once_t g_mapper_once = PTHREAD_ONCE_INIT;
GetMetadataFn g_get_metadata = nullptr;

void init_mapper4_once() {
    void* handle = dlopen(kMapper4ImplLib, RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        __android_log_print(ANDROID_LOG_ERROR, kMapperTag, "mapper@4.0 impl dlopen FAILED: %s",
                            dlerror());
        return;
    }
    g_get_metadata = reinterpret_cast<GetMetadataFn>(dlsym(handle, kGetMetadataSym));
    if (!g_get_metadata) {
        __android_log_print(ANDROID_LOG_ERROR, kMapperTag, "get_metadata dlsym FAILED: %s",
                            dlerror());
        return;
    }
    __android_log_print(ANDROID_LOG_INFO, kMapperTag,
                        "mapper@4.0 impl loaded; get_metadata resolved");
}

int32_t do_get(buffer_handle_t buffer, const char* name, int64_t value, void* destBuffer,
               size_t destBufferSize) {
    if (!buffer) {
        return -AIMAPPER_ERROR_BAD_BUFFER;
    }

    pthread_once(&g_mapper_once, init_mapper4_once);
    GetMetadataFn fn = g_get_metadata;
    if (!fn) {
        return -AIMAPPER_ERROR_UNSUPPORTED;
    }

    const char* safeName = name ? name : "";
    HidlMetadataType type = {
            .name =
                    {
                            .mBuffer = safeName,
                            .mSize = static_cast<uint32_t>(std::strlen(safeName)),
                            .mOwnsBuffer = false,
                            .mPad = {0, 0, 0},
                    },
            .value = value,
    };

    int32_t ret = -AIMAPPER_ERROR_UNSUPPORTED;
    fn(buffer, type, [&](HidlError err, const HidlVecU8& vec) {
        if (err != HidlError::NONE) {
            ret = -static_cast<int32_t>(err);
            return;
        }
        ret = static_cast<int32_t>(vec.mSize);
        if (destBuffer != nullptr && destBufferSize >= vec.mSize && vec.mBuffer != nullptr &&
            vec.mSize > 0) {
            std::memcpy(destBuffer, vec.mBuffer, vec.mSize);
        }
    });
    return ret;
}

AIMapper_Error mapper_importBuffer(const native_handle_t* _Nonnull handle,
                                   buffer_handle_t _Nullable* _Nonnull outBufferHandle) {
    buffer_handle_t* out = outBufferHandle;
    if (out) {
        *out = handle;
    }
    return AIMAPPER_ERROR_NONE;
}

AIMapper_Error mapper_freeBuffer(buffer_handle_t _Nonnull /*buffer*/) {
    return AIMAPPER_ERROR_NONE;
}

AIMapper_Error mapper_getTransportSize(buffer_handle_t _Nonnull buffer,
                                       uint32_t* _Nonnull outNumFds,
                                       uint32_t* _Nonnull outNumInts) {
    const native_handle_t* h = buffer;
    uint32_t* fds = outNumFds;
    uint32_t* ints = outNumInts;
    if (!h) {
        if (fds) *fds = 0;
        if (ints) *ints = 0;
        return AIMAPPER_ERROR_NONE;
    }
    if (fds) *fds = static_cast<uint32_t>(h->numFds);
    if (ints) *ints = static_cast<uint32_t>(h->numInts);
    return AIMAPPER_ERROR_NONE;
}

AIMapper_Error mapper_lock(buffer_handle_t _Nonnull /*buffer*/, uint64_t /*cpuUsage*/,
                           ARect /*accessRegion*/, int /*acquireFence*/,
                           void* _Nullable* _Nonnull outData) {
    void** out = outData;
    if (out) {
        *out = nullptr;
    }
    return AIMAPPER_ERROR_UNSUPPORTED;
}

AIMapper_Error mapper_unlock(buffer_handle_t _Nonnull /*buffer*/, int* _Nonnull releaseFence) {
    int* out = releaseFence;
    if (out) {
        *out = -1;
    }
    return AIMAPPER_ERROR_NONE;
}

AIMapper_Error mapper_flushLockedBuffer(buffer_handle_t _Nonnull /*buffer*/) {
    return AIMAPPER_ERROR_NONE;
}

AIMapper_Error mapper_rereadLockedBuffer(buffer_handle_t _Nonnull /*buffer*/) {
    return AIMAPPER_ERROR_NONE;
}

int32_t mapper_getMetadata(buffer_handle_t _Nonnull buffer, AIMapper_MetadataType metadataType,
                           void* _Nullable destBuffer, size_t destBufferSize) {
    return do_get(buffer, metadataType.name, metadataType.value, destBuffer, destBufferSize);
}

int32_t mapper_getStandardMetadata(buffer_handle_t _Nonnull buffer, int64_t standardMetadataType,
                                   void* _Nullable destBuffer, size_t destBufferSize) {
    return do_get(buffer, kStandardMetadataTypeName, standardMetadataType, destBuffer,
                  destBufferSize);
}

AIMapper_Error mapper_setMetadata(buffer_handle_t _Nonnull /*buffer*/,
                                  AIMapper_MetadataType /*metadataType*/,
                                  const void* _Nonnull /*metadata*/, size_t /*metadataSize*/) {
    return AIMAPPER_ERROR_UNSUPPORTED;
}

AIMapper_Error mapper_setStandardMetadata(buffer_handle_t _Nonnull /*buffer*/,
                                          int64_t /*standardMetadataType*/,
                                          const void* _Nonnull /*metadata*/,
                                          size_t /*metadataSize*/) {
    return AIMAPPER_ERROR_UNSUPPORTED;
}

AIMapper_Error mapper_listSupportedMetadataTypes(
        const AIMapper_MetadataTypeDescription* _Nullable* _Nonnull outDescriptionList,
        size_t* _Nonnull outNumberOfDescriptions) {
    const AIMapper_MetadataTypeDescription** list = outDescriptionList;
    size_t* count = outNumberOfDescriptions;
    if (list) *list = nullptr;
    if (count) *count = 0;
    return AIMAPPER_ERROR_NONE;
}

AIMapper_Error mapper_dumpBuffer(buffer_handle_t _Nonnull /*buffer*/,
                                 AIMapper_DumpBufferCallback _Nonnull /*dumpBufferCallback*/,
                                 void* _Null_unspecified /*context*/) {
    return AIMAPPER_ERROR_UNSUPPORTED;
}

AIMapper_Error mapper_dumpAllBuffers(
        AIMapper_BeginDumpBufferCallback _Nonnull /*beginDumpCallback*/,
        AIMapper_DumpBufferCallback _Nonnull /*dumpBufferCallback*/,
        void* _Null_unspecified /*context*/) {
    return AIMAPPER_ERROR_UNSUPPORTED;
}

AIMapper_Error mapper_getReservedRegion(buffer_handle_t _Nonnull /*buffer*/,
                                        void* _Nullable* _Nonnull outReservedRegion,
                                        uint64_t* _Nonnull outReservedSize) {
    void** region = outReservedRegion;
    uint64_t* size = outReservedSize;
    if (region) *region = nullptr;
    if (size) *size = 0;
    return AIMAPPER_ERROR_NONE;
}

static_assert(offsetof(AIMapper, v5) == 0x08);
static_assert(offsetof(AIMapper, v5) + offsetof(AIMapperV5, getMetadata) == 0x40);
static_assert(offsetof(AIMapper, v5) + offsetof(AIMapperV5, getStandardMetadata) == 0x48);

AIMapper g_aimapper = {
        .version = AIMAPPER_VERSION_5,
        .v5 =
                {
                        .importBuffer = mapper_importBuffer,
                        .freeBuffer = mapper_freeBuffer,
                        .getTransportSize = mapper_getTransportSize,
                        .lock = mapper_lock,
                        .unlock = mapper_unlock,
                        .flushLockedBuffer = mapper_flushLockedBuffer,
                        .rereadLockedBuffer = mapper_rereadLockedBuffer,
                        .getMetadata = mapper_getMetadata,
                        .getStandardMetadata = mapper_getStandardMetadata,
                        .setMetadata = mapper_setMetadata,
                        .setStandardMetadata = mapper_setStandardMetadata,
                        .listSupportedMetadataTypes = mapper_listSupportedMetadataTypes,
                        .dumpBuffer = mapper_dumpBuffer,
                        .dumpAllBuffers = mapper_dumpAllBuffers,
                        .getReservedRegion = mapper_getReservedRegion,
                },
        .v6 = {},
};

// Intercept libGLES_mali.so KBASE_IOCTL_GET_GPUPROPS (0x8003) and rewrite
// KBASE_GPUPROP_RAW_GPU_ID (id 55, 4-byte uint32) from 0x9080xxxx to 0x9003xxxx
// so Mali r56p0 userspace recognizes MT6893 Valhall Mali-G77.
constexpr unsigned long kKbaseIoctlTypeMask = 0xff00UL;
constexpr unsigned long kKbaseIoctlType = 0x8000UL;
constexpr unsigned long kKbaseIoctlGetGpuPropsNr = 0x03UL;
constexpr uint32_t kGpuPropRawGpuId = 55u;

std::atomic<bool> g_gpu_id_logged{false};

int hooked_ioctl(int fd, unsigned long req, ...) {
    va_list ap;
    va_start(ap, req);
    void* arg = va_arg(ap, void*);
    va_end(ap);

    long rc = syscall(SYS_ioctl, fd, req, arg);
    if ((req & kKbaseIoctlTypeMask) != kKbaseIoctlType ||
        (req & 0xffUL) != kKbaseIoctlGetGpuPropsNr || arg == nullptr || rc < 4) {
        return static_cast<int>(rc);
    }

    uint8_t* buf = nullptr;
    std::memcpy(&buf, arg, sizeof(buf));
    if (!buf) {
        return static_cast<int>(rc);
    }

    const size_t total = static_cast<size_t>(rc);
    size_t off = 0;
    while (off + 4 <= total) {
        uint32_t hdr = 0;
        std::memcpy(&hdr, buf + off, sizeof(hdr));
        off += 4;

        const uint32_t prop_id = hdr >> 2;
        const uint32_t type = hdr & 3u;
        const size_t len = static_cast<size_t>(1u) << type;
        if (off + len > total) {
            break;
        }

        if (prop_id == kGpuPropRawGpuId && type == 2u) {
            uint32_t val = 0;
            std::memcpy(&val, buf + off, sizeof(val));
            if ((val & 0xf0000000u) == 0x90000000u) {
                const uint32_t patched = (val & 0x9f00ffffu) | 0x00030000u;
                if (patched != val) {
                    std::memcpy(buf + off, &patched, sizeof(patched));
                    if (!g_gpu_id_logged.exchange(true, std::memory_order_relaxed)) {
                        __android_log_print(ANDROID_LOG_INFO, kExtTag,
                                            "REWRITE RAW_GPU_ID id=%u 0x%x -> 0x%x", prop_id, val,
                                            patched);
                    }
                }
            }
        }

        off += len;
    }

    return static_cast<int>(rc);
}

int patch_rela_table(uintptr_t base, uintptr_t relro_start, uintptr_t relro_end,
                     const Elf64_Rela* rela, size_t rela_sz, const Elf64_Sym* symtab,
                     const char* strtab, size_t page_size) {
    if (!rela || !symtab || !strtab || rela_sz < sizeof(Elf64_Rela)) {
        return 0;
    }
    int patched = 0;
    const size_t count = rela_sz / sizeof(Elf64_Rela);
    for (size_t i = 0; i < count; ++i) {
        const uint64_t rtype = ELF64_R_TYPE(rela[i].r_info);
        if (rtype != R_AARCH64_JUMP_SLOT && rtype != R_AARCH64_GLOB_DAT) {
            continue;
        }
        const uint64_t sym_idx = ELF64_R_SYM(rela[i].r_info);
        const char* sym_name = strtab + symtab[sym_idx].st_name;
        if (std::strcmp(sym_name, "ioctl") != 0) {
            continue;
        }

        const uintptr_t slot = base + rela[i].r_offset;
        void* page = reinterpret_cast<void*>(slot & ~(page_size - 1));
        if (mprotect(page, page_size, PROT_READ | PROT_WRITE) != 0) {
            continue;
        }
        *reinterpret_cast<void**>(slot) = reinterpret_cast<void*>(hooked_ioctl);
        if (relro_end > relro_start && slot >= relro_start && slot < relro_end) {
            mprotect(page, page_size, PROT_READ);
        }
        ++patched;
    }
    return patched;
}

int phdr_callback(struct dl_phdr_info* info, size_t /*size*/, void* /*data*/) {
    if (!info->dlpi_name || std::strstr(info->dlpi_name, "libGLES_mali.so") == nullptr) {
        return 0;
    }

    const uintptr_t base = info->dlpi_addr;
    const Elf64_Dyn* dyn = nullptr;
    uintptr_t relro_start = 0;
    uintptr_t relro_end = 0;

    for (Elf64_Half i = 0; i < info->dlpi_phnum; ++i) {
        const Elf64_Phdr& phdr = info->dlpi_phdr[i];
        if (phdr.p_type == PT_DYNAMIC) {
            dyn = reinterpret_cast<const Elf64_Dyn*>(base + phdr.p_vaddr);
        } else if (phdr.p_type == PT_GNU_RELRO) {
            relro_start = base + phdr.p_vaddr;
            relro_end = relro_start + phdr.p_memsz;
        }
    }
    if (!dyn) {
        return 0;
    }

    auto relocate = [base](uintptr_t ptr) -> uintptr_t {
        return (ptr != 0 && ptr < base) ? (base + ptr) : ptr;
    };

    const Elf64_Sym* symtab = nullptr;
    const char* strtab = nullptr;
    const Elf64_Rela* jmprel = nullptr;
    size_t pltrelsz = 0;
    Elf64_Xword pltrel = DT_RELA;
    const Elf64_Rela* rela = nullptr;
    size_t relasz = 0;

    for (const Elf64_Dyn* d = dyn; d->d_tag != DT_NULL; ++d) {
        switch (d->d_tag) {
            case DT_SYMTAB:
                symtab = reinterpret_cast<const Elf64_Sym*>(relocate(d->d_un.d_ptr));
                break;
            case DT_STRTAB:
                strtab = reinterpret_cast<const char*>(relocate(d->d_un.d_ptr));
                break;
            case DT_JMPREL:
                jmprel = reinterpret_cast<const Elf64_Rela*>(relocate(d->d_un.d_ptr));
                break;
            case DT_PLTRELSZ:
                pltrelsz = d->d_un.d_val;
                break;
            case DT_PLTREL:
                pltrel = d->d_un.d_val;
                break;
            case DT_RELA:
                rela = reinterpret_cast<const Elf64_Rela*>(relocate(d->d_un.d_ptr));
                break;
            case DT_RELASZ:
                relasz = d->d_un.d_val;
                break;
            default:
                break;
        }
    }

    const long ps = sysconf(_SC_PAGESIZE);
    if (ps <= 0) {
        return 0;
    }
    const size_t page_size = static_cast<size_t>(ps);

    int patched = 0;
    if (pltrel == DT_RELA) {
        patched += patch_rela_table(base, relro_start, relro_end, jmprel, pltrelsz, symtab, strtab,
                                    page_size);
    }
    patched += patch_rela_table(base, relro_start, relro_end, rela, relasz, symtab, strtab,
                                page_size);

    __android_log_print(ANDROID_LOG_INFO, kExtTag, "GOT patch: base=0x%lx ioctl patched=%d",
                        static_cast<unsigned long>(base), patched);
    return 1;
}

__attribute__((constructor)) void r56ext_init() {
    dl_iterate_phdr(phdr_callback, nullptr);
}

}  // namespace

extern "C" __attribute__((visibility("default"))) AIMapper_Error AIMapper_loadIMapper(
        AIMapper* _Nullable* _Nonnull outImplementation) {
    pthread_once(&g_mapper_once, init_mapper4_once);
    AIMapper** out = outImplementation;
    if (out) {
        *out = &g_aimapper;
    }
    return AIMAPPER_ERROR_NONE;
}
