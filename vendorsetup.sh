#!/bin/bash
#
# Infinity-X general patches (patches, from android_patches), applied with
# the apply_patch() mechanism of akifakif32/android_device_oneplus_sm8350-common.
# Auto-sourced by build/envsetup.sh. Add a line below for each new patch.

PATCH_DIR="patches"

apply_patch() {
    local target_dir=$1
    local patch_file=$2
    local name=$(basename "$patch_file")

    if [ -d "$target_dir" ]; then
        pushd "$target_dir" >/dev/null
        if git apply --reverse --check "$patch_file" >/dev/null 2>&1; then
            echo "${target_dir}: Already applied ($name)"
        elif git apply "$patch_file" >/dev/null 2>&1; then
            echo "${target_dir}: Successfully applied ($name)"
        else
            echo "========================================================================"
            echo " [!] MERGE CONFLICT / PATCH ERROR"
            echo " Target: ${target_dir}"
            echo " Patch Name: ${name}"
            echo " Patch File: ${patch_file}"
            echo " Details of failure:"
            git apply --check "$patch_file"
            echo "========================================================================"
        fi
        popd >/dev/null
    fi
}

apply_patch "system/core" "../../$PATCH_DIR/system/core/0001-libutils-rate-limit-RefBase-explicit-destruction-bac.patch"
apply_patch "system/core" "../../$PATCH_DIR/system/core/0002-fastbootd-Always-return-false-for-GetDeviceLockStatus.patch"
apply_patch "system/fs/fs_mgr" "../../../$PATCH_DIR/system/fs/fs_mgr/0001-libfs_avb-Allow-LKs-patched-with-kaeru-to-boot-on-AOSP.patch"
apply_patch "device/lineage/sepolicy" "../../../$PATCH_DIR/device/lineage/sepolicy/0001-sepolicy-Guard-adbroot-policy-behind-non-user-builds.patch"
apply_patch "frameworks/native" "../../$PATCH_DIR/frameworks/native/0001-libui-Skip-SMPTE-2094-50-reads-the-mapper-does-not-list.patch"
apply_patch "frameworks/av" "../../$PATCH_DIR/frameworks/av/0001-Revert-codec2-Extend-the-queue-empty-work-hack-to-MT.patch"
apply_patch "frameworks/av" "../../$PATCH_DIR/frameworks/av/0003-libmediaplayerservice-Accept-fractional-I-frame-intervals.patch"
apply_patch "frameworks/av" "../../$PATCH_DIR/frameworks/av/0004-libcameraservice-Keep-Xiaomi-custom-stream-sizes-unrounded.patch"
apply_patch "frameworks/av" "../../$PATCH_DIR/frameworks/av/0005-media-Snap-time-lapse-timestamps-to-the-capture-rate.patch"
apply_patch "frameworks/av" "../../$PATCH_DIR/frameworks/av/0006-libcameraservice-Report-client-and-operating-mode-to.patch"
apply_patch "frameworks/base" "../../$PATCH_DIR/frameworks/base/0001-CameraServiceProxy-Optionally-hold-CAMERA_STREAMING_MID.patch"
apply_patch "frameworks/base" "../../$PATCH_DIR/frameworks/base/0002-GameManagerService-Hold-FIXED_PERFORMANCE-for-games-in-performance-mode.patch"
apply_patch "frameworks/base" "../../$PATCH_DIR/frameworks/base/0003-AdbRootService-Skip-adbroot_service-lookup-on-user-b.patch"
apply_patch "frameworks/base" "../../$PATCH_DIR/frameworks/base/0001-SystemUI-Read-the-colored-status-bar-icons-setting-o.patch"
apply_patch "frameworks/base" "../../$PATCH_DIR/frameworks/base/0002-SystemUI-Pick-the-variable-date-format-once-per-layo.patch"
apply_patch "frameworks/base" "../../$PATCH_DIR/frameworks/base/0003-SystemUI-Apply-the-shade-header-insets-again-once-it.patch"
apply_patch "frameworks/base" "../../$PATCH_DIR/frameworks/base/0004-SystemUI-Pause-the-falsing-proximity-sensor-during-a.patch"
apply_patch "frameworks/base" "../../$PATCH_DIR/frameworks/base/0005-SystemUI-Keep-the-scrims-black-in-the-doze-states.patch"
apply_patch "frameworks/base" "../../$PATCH_DIR/frameworks/base/0006-wm-Clear-the-expanded-shade-state-during-an-unlock-t.patch"
apply_patch "frameworks/base" "../../$PATCH_DIR/frameworks/base/0007-DisplayRefreshRateHelper-Read-Infinity-as-the-highes.patch"
apply_patch "frameworks/base" "../../$PATCH_DIR/frameworks/base/0008-DisplayModeDirector-Watch-the-global-battery-saver-r.patch"
apply_patch "frameworks/base" "../../$PATCH_DIR/frameworks/base/0010-Looper-Look-for-an-interrupt-before-asking-for-the-c.patch"
apply_patch "frameworks/base" "../../$PATCH_DIR/frameworks/base/0011-boot-Compile-the-frame-input-and-binder-paths-ahead-.patch"
apply_patch "frameworks/base" "../../$PATCH_DIR/frameworks/base/0012-wm-Remove-the-back-preview-picture-when-SystemUI-die.patch"
apply_patch "vendor/apn" "../../$PATCH_DIR/vendor/apn/0001-ID-Drop-the-RAT-restriction-from-the-IMS-APNs.patch"
apply_patch "frameworks/opt/telephony" "../../../$PATCH_DIR/Mediatek/frameworks/opt/telephony/0001-ServiceStateTracker-Report-NR-as-the-voice-network-i.patch"
apply_patch "packages/apps/DeviceDiagnostics" "../../../$PATCH_DIR/packages/apps/DeviceDiagnostics/0001-DeviceDiagnostics-Don-t-call-the-storage-lifetime-ba.patch"
apply_patch "packages/apps/Dialer" "../../../$PATCH_DIR/packages/apps/Dialer/0001-InCallUI-Don-t-read-credential-encrypted-preferences.patch"
apply_patch "packages/apps/Launcher3" "../../../$PATCH_DIR/packages/apps/Launcher3/0001-quickstep-Let-Clear-all-work-for-recent-tasks-withou.patch"
apply_patch "packages/apps/Launcher3" "../../../$PATCH_DIR/packages/apps/Launcher3/0002-Launcher3-Read-custom-seek-bar-attributes-from-the-L.patch"
apply_patch "packages/apps/Launcher3" "../../../$PATCH_DIR/packages/apps/Launcher3/0003-quickstep-Keep-the-navbar-burn-in-interval-at-least-.patch"
apply_patch "packages/apps/Launcher3" "../../../$PATCH_DIR/packages/apps/Launcher3/0004-Launcher3-Don-t-restart-when-the-Google-app-toggles-.patch"
apply_patch "packages/modules/Bluetooth" "../../../$PATCH_DIR/packages/modules/Bluetooth/0001-Bluetooth-Don-t-drop-connectAudio-while-a-disconnect.patch"
apply_patch "packages/services/Telecomm" "../../../$PATCH_DIR/packages/services/Telecomm/0001-Telecom-Don-t-disconnect-SCO-when-the-Bluetooth-rout.patch"
