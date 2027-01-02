#!/usr/bin/env -S PYTHONPATH=../../../tools/extract-utils python3
#
# SPDX-FileCopyrightText: 2024 The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#

import re

from extract_utils.fixups_blob import (
    blob_fixup,
    blob_fixups_user_type,
)
from extract_utils.fixups_lib import (
    lib_fixups,
    lib_fixups_user_type,
)
from extract_utils.main import (
    ExtractUtils,
    ExtractUtilsModule,
)

namespace_imports = [
        'device/xiaomi/mt6893-common',
        'hardware/mediatek',
        'hardware/mediatek/libmtkperf_client',
        'hardware/xiaomi'
]

def lib_fixup_vendor_suffix(lib: str, partition: str, *args, **kwargs):
    return f'{lib}_{partition}' if partition == 'vendor' else None


lib_fixups: lib_fixups_user_type = {
    **lib_fixups,
    (
        'vendor.mediatek.hardware.videotelephony@1.0',
    ): lib_fixup_vendor_suffix,
}


blob_fixups: blob_fixups_user_type = {
    'vendor/lib/libvcodec_oal.so': blob_fixup()
        .clear_symbol_version('__aeabi_memcpy')
        .clear_symbol_version('__aeabi_memset')
        .clear_symbol_version('__gnu_Unwind_Find_exidx'),

    # libvcodecdrv_v3a.so is a shim that loads both video drivers and
    # exports eVDecDrvQueryCapability and eVEncDrvQueryCapability, which
    # the drivers also call themselves. Mark them DF_SYMBOLIC so that those
    # calls stay inside the driver.
    'vendor/lib/libvcodecdrv_lyriq.so': blob_fixup()
        .binary_regex_replace(re.escape(bytes.fromhex('1e00000008000000fbffff6f01000000')),
                              bytes.fromhex('1e0000000a000000fbffff6f01000000')),

    'vendor/lib/libvcodecdrv_stock.so': blob_fixup()
        .replace_needed('libvcodec_utility.so', 'libvcodec_utility_v3a.so')
        .binary_regex_replace(re.escape(bytes.fromhex('1e00000008000000fbffff6f01000000')),
                              bytes.fromhex('1e0000000a000000fbffff6f01000000')),

    'vendor/lib64/egl/libGLESr32p1.so': blob_fixup()
        .replace_needed('libgpud.so', 'libgpud_stock.so'),
    'vendor/lib64/libbluetooth_mtk.so': blob_fixup()
        .binary_regex_replace(rb'ro\.boot\.btmacaddr\x00', b'vendor.bt.macaddr\x00')
        .binary_regex_replace(b'\x1a\x1a\x00\x94\x5d\x19\x00\x94\x08\x6b\x53\x79',
                              b'\x1a\x1a\x00\x94\x1f\x20\x03\xd5\x08\x6b\x53\x79'),

    'vendor/lib64/libOpenCL.so': blob_fixup()
        .binary_regex_replace(b'/system/vendor/lib64/egl/libGLES_mali.so', b'/system/vendor/lib64/egl/libGLESr32p1.so'),

    'vendor/bin/hw/android.hardware.neuralnetworks@1.3-service-mtk-neuron': blob_fixup()
        .add_needed('libbase_shim.so'),

    'vendor/etc/vintf/manifest/manifest_media_c2_V1_2_default.xml': blob_fixup()
        .regex_replace('1.1', '1.2'),

    ('vendor/etc/init/vendor.xiaomi.hardware.mtdservice@1.2-iseeservice.rc',
     'vendor/etc/init/vendor.xiaomi.hardware.mtdservice@1.2-miteeservice.rc'): blob_fixup()
        .regex_replace('group system keystore drmrpc', 'group system keystore drmrpc mediadrm'),

    'vendor/etc/init/android.hardware.neuralnetworks@1.3-service-mtk-neuron.rc': blob_fixup()
        .regex_replace('on property:ro.vendor.mtk_nn_baseline_support=1',
                       'on boot && property:ro.vendor.mtk_nn_baseline_support=1'),

    'vendor/bin/mnld': blob_fixup()
        .replace_needed('android.hardware.sensors-V2-ndk.so', 'android.hardware.sensors-V3-ndk.so')
        .replace_needed('libmnl.so', 'libmnl-mtk.so'),

    'vendor/lib64/libaalservice.so': blob_fixup()
        .replace_needed('android.hardware.sensors-V2-ndk.so', 'android.hardware.sensors-V3-ndk.so'),

    ('vendor/lib/libteei_daemon_vfs.so', 'vendor/lib64/libteei_daemon_vfs.so'): blob_fixup()
        .add_needed('liblog.so'),

    # The 6.12 kernel registers utos as a child of /soc, so the platform
    # device is soc:utos.
    'vendor/etc/init/microtrust.rc': blob_fixup()
        .regex_replace('/sys/bus/platform/devices/utos/', '/sys/bus/platform/devices/soc:utos/'),

    # Start the soter HAL on demand through hwservicemanager.
    'vendor/etc/init/vendor.microtrust.hardware.soter@1.0-service.rc': blob_fixup()
        .regex_replace('    group system\n',
                       '    group system\n'
                       '    interface vendor.microtrust.hardware.soter@1.0::ISoter default\n'
                       '    disabled\n'),

    'vendor/bin/hw/android.hardware.audio.service-aidl.mediatek': blob_fixup()
        .replace_needed('android.media.audio.common.types-V5-ndk.so', 'android.media.audio.common.types-V3-ndk.so')
        .replace_needed('libaudio_aidl_conversion_common_ndk.so', 'libaudio_aidl_conversion_common_ndk_prebuilt.so'),

    'vendor/lib64/android.hardware.audio.core-impl-mediatek.so': blob_fixup()
        .add_needed('libaudioutils_shim.so')
        .replace_needed('android.media.audio.common.types-V5-ndk.so', 'android.media.audio.common.types-V3-ndk.so')
        .replace_needed('libaudio_aidl_conversion_common_ndk.so', 'libaudio_aidl_conversion_common_ndk_prebuilt.so'),

    'vendor/lib64/hw/android.hardware.audio.effect.aidl-impl-mediatek.so': blob_fixup()
        .replace_needed('android.media.audio.common.types-V5-ndk.so', 'android.media.audio.common.types-V3-ndk.so')
        .replace_needed('libtinyxml2.so', 'libtinyxml2-v34.so'),

    'vendor/lib64/hw/android.hardware.soundtrigger3-impl.so': blob_fixup()
        .replace_needed('android.media.audio.common.types-V5-ndk.so', 'android.media.audio.common.types-V3-ndk.so')
        .replace_needed('libaudio_aidl_conversion_common_ndk.so', 'libaudio_aidl_conversion_common_ndk_prebuilt.so'),

    'vendor/lib64/hw/audio.primary.mt6893.so': blob_fixup()
        .replace_needed('libtinyxml2.so', 'libtinyxml2-v34.so'),

    'vendor/lib64/libaudio_aidl_conversion_common_ndk_prebuilt.so': blob_fixup()
        .replace_needed('android.media.audio.common.types-V5-ndk.so', 'android.media.audio.common.types-V3-ndk.so'),

    'vendor/lib64/hw/vendor.mediatek.hardware.pq@2.13-impl.so': blob_fixup()
        .replace_needed('libutils.so', 'libutils-v32.so')
        .replace_needed('libtinyxml2.so', 'libtinyxml2-v34.so'),

    ('vendor/lib/libstagefright_soft_ac4dec.so',
     'vendor/lib/libstagefright_soft_ddpdec.so',
     'vendor/lib/libstagefrightdolby.so',
     'vendor/lib64/libdlbdsservice.so',
     'vendor/lib64/libstagefright_soft_ac4dec.so',
     'vendor/lib64/libstagefright_soft_ddpdec.so',
     'vendor/lib64/libstagefrightdolby.so',
     'vendor/lib64/mediadrm/libwvdrmengine.so'): blob_fixup()
        .replace_needed('libstagefright_foundation.so', 'libstagefright_foundation-v33.so'),

    # Allocates utils::ComponentStore with its Android 15 size, 0x110 bytes; the
    # libcodec2_hidl@1.2 built here constructs 0x120 with its RefBase at 0x110.
    'vendor/bin/hw/android.hardware.media.c2-mediatek': blob_fixup()
        .binary_regex_replace(b'\x00\x22\x80\x52\x44\x03\x00\x94', b'\x00\x24\x80\x52\x44\x03\x00\x94'),

    'vendor/lib64/libcodec2_mtk_vdec.so': blob_fixup()
        .replace_needed('libdpframework.so', 'libdpframework-v35.so')
        .replace_needed('libpqparamparser.so', 'libpqparamparser-v35.so'),

    # LayeringSetter refuses any temporal layering with B-layers, which is what
    # StagefrightRecorder asks for in slow motion (android.generic.2+2), and
    # leaves the stream unlayered; clear bLayerCount like the AOSP encoders do.
    'vendor/lib64/libcodec2_mtk_venc.so': blob_fixup()
        .replace_needed('libdpframework.so', 'libdpframework-v35.so')
        .replace_needed('libpqparamparser.so', 'libpqparamparser-v35.so')
        .binary_regex_replace(b'\x03\x09\x40\xb9\x7f\x18\x00\x71\xc8\x02\x00\x54\x09\x0d\x40\xb9\x89\x02\x00\x35',
                              b'\x03\x09\x40\xb9\x7f\x18\x00\x71\xc8\x02\x00\x54\x1f\x0d\x00\xb9\x1f\x20\x03\xd5'),

    # Maps the non-reference P frequency 1, 2 and 3 to a reference P distance of
    # 2, 3 and 4, which caps the base layer of a 240 fps recording at 60 fps;
    # make it 2, 4 and 8 so that its four temporal layers can be expressed.
    'vendor/lib/libvcodec_utility_v3a.so': blob_fixup()
        .binary_regex_replace(b'\xd1\xf8\x60\x3e\x03\\+\x14\xd8\x03\x21\x04\x22\xdf\xe8\x03\xf0',
                              b'\xd1\xf8\x60\x3e\x03\x2b\x14\xd8\x04\x21\x08\x22\xdf\xe8\x03\xf0'),

    # Has MDP convert a decoded video frame for the GPU again every time it is
    # composed, at 5 to 8 ms each. Keep the converted copy while the frame is not
    # marked dirty and the copy was made from the same buffer.
    'vendor/lib64/libgpu_aux.so': blob_fixup()
        .binary_regex_replace(b'\xba\x00\x80\x12\x2d\x01\x00\x14\x35\x81\x1f\xf8', b'\xba\x00\x80\x12\x2d\x01\x00\x14\x81\x2d\x00\x14')
        .binary_regex_replace(b'\x10\x00\x00\xb0\x11\xda\x46\xf9\x10\xc2\x36\x91\x20\x02\x1f\xd6' + b'\x00' * 48,
                              b'\x10\x00\x00\xb0\x11\xda\x46\xf9\x10\xc2\x36\x91\x20\x02\x1f\xd6'
                              b'\x2a\x81\x5f\xf8\x35\x81\x1f\xf8\x5f\x01\x15\xeb\xa1\x4f\xfa\x54'
                              b'\xe8\x2f\x43\xb9\x1f\x01\x15\x72\x41\x4f\xfa\x54\x08\x05\x00\x12'
                              b'\x1f\x09\x00\x71\xe1\x4e\xfa\x54\xfa\x03\x1f\x2a\xa0\xd3\xff\x17'),

    'vendor/lib64/libdpframework-v35.so': blob_fixup()
        .replace_needed('libaiselector.so', 'libaiselector-v35.so'),

    ('vendor/lib64/libpqhdrmetaparser.so',
     'vendor/lib64/libpqparamparser-v35.so',
     'vendor/lib64/libsdrparser.so'): blob_fixup()
        .replace_needed('libmml.so', 'libmml-v35.so'),


    (
        'vendor/bin/hw/android.hardware.graphics.allocator-V2-service-mediatek',
        'vendor/lib64/hw/mt6893/android.hardware.graphics.allocator-V2-mediatek.so',
        'vendor/lib64/hw/mt6893/mapper.mediatek.so',
        'vendor/lib64/vendor.mediatek.hardware.pq_aidl-V4-ndk.so',
    ): blob_fixup()
        .replace_needed('android.hardware.graphics.common-V5-ndk.so', 'android.hardware.graphics.common-V7-ndk.so'),

    'vendor/lib64/vendor.mediatek.hardware.pq_aidl-V7-ndk.so': blob_fixup()
        .replace_needed('android.hardware.graphics.common-V4-ndk.so', 'android.hardware.graphics.common-V7-ndk.so'),

    (
        'vendor/lib64/hw/hwcomposer.mt6893.so',
        'vendor/lib64/libsilkybrightnesscore.so',
    ): blob_fixup()
        .replace_needed('libtinyxml2.so', 'libtinyxml2-v34.so'),

    # loadXmlFile returns without dropping its lock when neither
    # cust_color.xml nor cust_color_0.xml exists, so the next call from the
    # PQ thread blocks forever and the HDR tables never reach the composer.
    # Branch to the unlock path instead of past it.
    'vendor/lib64/libpqxmlparser.so': blob_fixup()
        .replace_needed('libtinyxml2.so', 'libtinyxml2-v34.so')
        .binary_regex_replace(b'\xa9\x11\x00\x94\x2f\x00\x00\x14\xe1\xff\xff\xd0',
                              b'\xa9\x11\x00\x94\x2c\x00\x00\x14\xe1\xff\xff\xd0'),

    # libgz_uree here lacks the FF-A calls the PQ service makes; it keeps its
    # own copy beside the one the secure codecs use.
    'vendor/lib64/hw/vendor.mediatek.hardware.pq_aidl-impl.so': blob_fixup()
        .replace_needed('libtinyxml2.so', 'libtinyxml2-v34.so')
        .replace_needed('libgz_uree.so', 'libgz_uree-pq.so'),

    # The display stack's libdpframework lacks the DpAsyncBlitStream
    # setSrcConfig/setDstConfig overloads mms calls, so mms keeps the stock
    # blit stack under its own names.
    'vendor/lib64/hw/vendor.mediatek.hardware.mms@1.6-impl.so': blob_fixup()
        .replace_needed('libdpframework.so', 'libdpframework-mms.so'),

    'vendor/lib64/libdpframework-mms.so': blob_fixup()
        .replace_needed('libaiselector.so', 'libaiselector-mms.so'),

    # imgIon_getHandle() and imgIon_getPA() import the destination buffer with a
    # raw ioctl(ION_IOC_IMPORT), which has no device to go to on this kernel.
    # Call ion_custom_ioctl() there instead: in camerahalserver that resolves to
    # the camera ION shim, which serves the import from the dma-buf fd.
    'vendor/lib64/libJpgEncPipe.so': blob_fixup()
        .binary_regex_replace(b'\xa1\x20\x89\x52\x01\x01\xb8\x72\xf4\x09\x00\x94',
                              b'\xa1\x20\x89\x52\x01\x01\xb8\x72\xf8\x09\x00\x94')
        .binary_regex_replace(b'\xa1\x20\x89\x52\x01\x01\xb8\x72\xa7\x09\x00\x94',
                              b'\xa1\x20\x89\x52\x01\x01\xb8\x72\xab\x09\x00\x94'),

    (
        'vendor/lib64/soundfx/libdlbvolaidl.so',
        'vendor/lib64/soundfx/libswdapaidl.so',
        'vendor/lib64/soundfx/libswgamedapaidl.so',
    ): blob_fixup()
        .replace_needed('libaudio_aidl_conversion_common_ndk_prebuilt.so', 'libaudio_aidl_conversion_common_ndk_prebuilt-v4.so'),
    (
        'vendor/lib64/soundfx/libswdapaidl.so',
        'vendor/lib64/soundfx/libswgamedapaidl.so',
    ): blob_fixup()
        .binary_regex_replace(
            re.escape(bytes.fromhex('fd7bbda9f50b00f9f44f02a9fd030091020c40f901200091044040f903e00191')),
            bytes.fromhex('20008052c0035fd6f44f02a9fd030091020c40f901200091044040f903e00191'),
        ),
}  # fmt: skip

module = ExtractUtilsModule(
    'mt6893-common',
    'xiaomi',
    blob_fixups=blob_fixups,
    lib_fixups=lib_fixups,
    namespace_imports=namespace_imports,
)

if __name__ == '__main__':
    utils = ExtractUtils.device(module)
    utils.run()
