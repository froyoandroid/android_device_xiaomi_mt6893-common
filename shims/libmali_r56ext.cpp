/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <android/hardware/graphics/mapper/IMapper.h>
#include <log/log.h>

#include <dlfcn.h>
#include <pthread.h>

namespace {

constexpr const char* kMapperTag = "r56mapper5";

// The r56 GLES asks this library for its IMapper; hand it the stable-C
// mapper the allocator ships with, so both agree on the buffer handles.
constexpr const char* kMapperLib = "/vendor/lib64/hw/mapper.mediatek.so";
constexpr const char* kLoadSym = "AIMapper_loadIMapper";

using LoadIMapperFn = AIMapper_Error (*)(AIMapper* _Nullable* _Nonnull);

pthread_once_t g_mapper_once = PTHREAD_ONCE_INIT;
LoadIMapperFn g_load_imapper = nullptr;

void init_mapper_once() {
    void* handle = dlopen(kMapperLib, RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        __android_log_print(ANDROID_LOG_ERROR, kMapperTag, "%s dlopen failed: %s", kMapperLib,
                            dlerror());
        return;
    }
    g_load_imapper = reinterpret_cast<LoadIMapperFn>(dlsym(handle, kLoadSym));
    if (!g_load_imapper) {
        __android_log_print(ANDROID_LOG_ERROR, kMapperTag, "%s dlsym failed: %s", kLoadSym,
                            dlerror());
    }
}

}  // namespace

extern "C" __attribute__((visibility("default"))) AIMapper_Error AIMapper_loadIMapper(
        AIMapper* _Nullable* _Nonnull outImplementation) {
    pthread_once(&g_mapper_once, init_mapper_once);
    if (!g_load_imapper) {
        if (outImplementation) {
            *outImplementation = nullptr;
        }
        return AIMAPPER_ERROR_UNSUPPORTED;
    }
    return g_load_imapper(outImplementation);
}
