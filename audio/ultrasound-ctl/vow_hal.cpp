/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * The stock HAL turns VOW off while the ultrasound usecase is open
 * (AudioALSAUltrasoundOutOfCallController::open -> setForceDisableVoiceWakeUpForUsnd(true),
 * closeInternal -> false). The lyriq HAL has no such hook. It still takes MTK_VOW_ENABLE in
 * set_parameters(), and its core module hands every vendor parameter id it does not know to
 * set_parameters() as is, so send "MTK_VOW_ENABLE=<0|1>" as a vendor parameter id.
 */
#define LOG_TAG "ultrasound-ctl"

#include "vow_hal.h"

#include <aidl/android/hardware/audio/core/IModule.h>
#include <android/binder_manager.h>
#include <log/log.h>

using aidl::android::hardware::audio::core::IModule;
using aidl::android::hardware::audio::core::VendorParameter;

int vow_hal_set(bool on) {
    ndk::SpAIBinder binder(AServiceManager_checkService("android.hardware.audio.core.IModule/default"));
    std::shared_ptr<IModule> module = IModule::fromBinder(binder);
    VendorParameter param;

    if (module == nullptr) {
        ALOGE("audio HAL module not available");
        return -1;
    }
    param.id = on ? "MTK_VOW_ENABLE=1" : "MTK_VOW_ENABLE=0";
    ndk::ScopedAStatus status = module->setVendorParameters({param}, false);
    if (!status.isOk()) {
        ALOGE("%s: %s", param.id.c_str(), status.getDescription().c_str());
        return -1;
    }
    ALOGI("%s", param.id.c_str());
    return 0;
}
