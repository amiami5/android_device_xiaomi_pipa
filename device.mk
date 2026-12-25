#
# Copyright (C) 2021 The LineageOS Project
#
# SPDX-License-Identifier: Apache-2.0
#

TARGET_IS_VAB := true
TARGET_IS_TABLET := true

# Inherit from sm8250-common
$(call inherit-product, device/xiaomi/sm8250-common/kona.mk)

# AAPT
PRODUCT_AAPT_CONFIG := normal
PRODUCT_AAPT_PREF_CONFIG := xxxhdpi

# Audio configs
PRODUCT_COPY_FILES += \
    $(call find-copy-subdir-files,*,$(LOCAL_PATH)/audio/,$(TARGET_COPY_OUT_VENDOR)/etc)

# Boot animation
TARGET_SCREEN_HEIGHT := 2880
TARGET_SCREEN_WIDTH := 1800
TARGET_BOOT_ANIMATION_RES := 1080

# Camera
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/camera/camera_cnf.txt:$(TARGET_COPY_OUT_VENDOR)/etc/camera/camera_cnf.txt

PRODUCT_PACKAGES += \
    camera.pipa \
    libmodemenhance_aidl_client \
    libpiex_shim

# Input
PRODUCT_PACKAGES += \
    Xiaomi_Smart_Pen_Keyboard.kl

# MIDL
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/android.hardware.midi.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.midi.xml

# Overlays
PRODUCT_PACKAGES += \
    ApertureOverlayDevice \
    FrameworkResOverlayDevice \
    LineageSDKOverlayDevice \
    LineageSettingsOverlayDevice \
    LineageSystemUIOverlayDevice \
    SystemUIOverlayDevice

# Peripheral Manager
PRODUCT_PACKAGES += \
    PipaControls

# Permissions
PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/handheld_core_hardware.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/handheld_core_hardware.xml

PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.software.freeform_window_management.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.software.freeform_window_management.xml \
    frameworks/native/data/etc/android.software.picture_in_picture.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.software.picture_in_picture.xml

# Rootdir
PRODUCT_PACKAGES += \
    init.device.rc \
    init.pipa.netd.rc

# Shipping API level
PRODUCT_SHIPPING_API_LEVEL := 30

# VINTF (Android 16 FCM 202504 has no kernel 6.18 entry)
PRODUCT_OTA_ENFORCE_VINTF_KERNEL_REQUIREMENTS := false

# Soong namespaces
PRODUCT_SOONG_NAMESPACES += \
    $(LOCAL_PATH) \
    external/v4l2_codec2 \
    external/libcamera-upstream

# libcamera (upstream SimplePipeline + SoftwareISP)
PRODUCT_PACKAGES += \
    camera.pipa_libcamera \
    ipa_softisp \
    softisp_ipa_proxy

PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/camera/camera_hal.yaml:$(TARGET_COPY_OUT_VENDOR)/etc/camera/libcamera/camera_hal.yaml \
    $(LOCAL_PATH)/camera/ov13b10.yaml:$(TARGET_COPY_OUT_VENDOR)/etc/camera/libcamera/ipa/softisp/ov13b10.yaml \
    $(LOCAL_PATH)/camera/hi846.yaml:$(TARGET_COPY_OUT_VENDOR)/etc/camera/libcamera/ipa/softisp/hi846.yaml \
    external/libcamera-upstream/src/ipa/softisp/data/uncalibrated.yaml:$(TARGET_COPY_OUT_VENDOR)/etc/camera/libcamera/ipa/softisp/uncalibrated.yaml

# Media (Mainline Venus V4L2 Codec2)
PRODUCT_PACKAGES += \
    android.hardware.media.c2-service-v4l2

PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/seccomp/android.hardware.media.c2-extended-seccomp_policy:$(TARGET_COPY_OUT_VENDOR)/etc/seccomp_policy/android.hardware.media.c2-extended-seccomp_policy

# WiFi
PRODUCT_PACKAGES += \
    TargetWifiOverlay

# Inherit from vendor blobs
$(call inherit-product, vendor/xiaomi/pipa/pipa-vendor.mk)
