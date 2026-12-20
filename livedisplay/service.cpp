/*
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "vendor.lineage.livedisplay-service.mt6893"

#include <aidl/vendor/lineage/livedisplay/BnSunlightEnhancement.h>
#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/parseint.h>
#include <android-base/strings.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>

#include <cstring>
#include <string>

using ::aidl::vendor::lineage::livedisplay::BnSunlightEnhancement;
using ::android::base::ParseInt;
using ::android::base::ReadFileToString;
using ::android::base::Split;
using ::android::base::StartsWith;
using ::android::base::Trim;
using ::android::base::WriteStringToFile;

namespace {

// mi_disp panel parameter node. A write is "<feature id> <value>" in
// decimal; a read lists every feature as "<name>[<id>]: <value>".
constexpr const char* kDispParamPath =
        "/sys/devices/virtual/mi_display/disp_feature/disp-DSI-0/disp_param";

// DISP_FEATURE_HBM and FEATURE_ON/FEATURE_OFF from uapi/drm/mi_disp.h.
constexpr const char* kHbmOn = "1 1";
constexpr const char* kHbmOff = "1 0";
constexpr const char* kHbmStatePrefix = "hbm[01]:";

class SunlightEnhancement : public BnSunlightEnhancement {
  public:
    ndk::ScopedAStatus getEnabled(bool* _aidl_return) override {
        std::string params;
        if (!ReadFileToString(kDispParamPath, &params)) {
            PLOG(ERROR) << "Failed to read " << kDispParamPath;
            return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
        }

        for (const auto& line : Split(params, "\n")) {
            if (!StartsWith(line, kHbmStatePrefix)) continue;

            int value;
            if (!ParseInt(Trim(line.substr(strlen(kHbmStatePrefix))), &value)) break;
            *_aidl_return = value != 0;
            return ndk::ScopedAStatus::ok();
        }

        LOG(ERROR) << "No HBM state in " << kDispParamPath;
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }

    ndk::ScopedAStatus setEnabled(bool enabled) override {
        if (!WriteStringToFile(enabled ? kHbmOn : kHbmOff, kDispParamPath)) {
            PLOG(ERROR) << "Failed to write " << kDispParamPath;
            return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
        }
        return ndk::ScopedAStatus::ok();
    }
};

}  // namespace

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(0);

    auto se = ndk::SharedRefBase::make<SunlightEnhancement>();
    std::string instance = std::string() + SunlightEnhancement::descriptor + "/default";
    binder_status_t status = AServiceManager_addService(se->asBinder().get(), instance.c_str());
    CHECK_EQ(status, STATUS_OK);

    ABinderProcess_joinThreadPool();
    return EXIT_FAILURE;  // should not reach
}
