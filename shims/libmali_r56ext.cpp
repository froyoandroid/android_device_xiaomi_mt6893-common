/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <android/hardware/graphics/mapper/IMapper.h>
#include <log/log.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <dlfcn.h>
#include <functional>
#include <pthread.h>

namespace {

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
