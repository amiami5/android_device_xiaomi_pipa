#
# Copyright (C) 2021 The LineageOS Project
#
# SPDX-License-Identifier: Apache-2.0
#

# Inherit from sm8250-common
include device/xiaomi/sm8250-common/BoardConfigCommon.mk

DEVICE_PATH := device/xiaomi/pipa

# Board
TARGET_BOARD_INFO_FILE := $(DEVICE_PATH)/board-info.txt

# Camera (Miui/Leica Camera)
ifneq ($(wildcard device/xiaomi/camera/miuicamera.mk),)
TARGET_CAMERA_PACKAGE_NAME := com.android.camera

DEVICE_FRAMEWORK_COMPATIBILITY_MATRIX_FILE += \
    $(DEVICE_PATH)/framework_compatibility_matrix.xml

BOARD_VENDOR_SEPOLICY_DIRS += \
    device/xiaomi/camera/sepolicy/camera/vendor \
    device/xiaomi/camera/sepolicy/misys/vendor

SYSTEM_EXT_PRIVATE_SEPOLICY_DIRS += \
    device/xiaomi/camera/sepolicy/camera/private \
    device/xiaomi/camera/sepolicy/misys/private

SYSTEM_EXT_PUBLIC_SEPOLICY_DIRS += \
    device/xiaomi/camera/sepolicy/misys/public
endif

# Display
TARGET_SCREEN_DENSITY := 400

# Kernel (ACK 6.18 mainline hybrid)
TARGET_KERNEL_SOURCE := kernel/xiaomi/pipa-6.18
TARGET_KERNEL_CONFIG := pipa_defconfig
TARGET_KERNEL_DTB := qcom/sm8250-xiaomi-pipa.dtb
TARGET_DTB_LIST_WILDCARD := qcom/sm8250-xiaomi-pipa
TARGET_KERNEL_CLANG_PATH := $(abspath prebuilts/clang/host/linux-x86/clang-r574158)
TARGET_KERNEL_ADDITIONAL_FLAGS += LLVM=1 LLVM_IAS=1
BOARD_INCLUDE_DTB_IN_BOOTIMG := true
BOARD_KERNEL_SEPARATED_DTBO := false
BOARD_USES_QCOM_MERGE_DTBS_SCRIPT := false
AB_OTA_PARTITIONS := $(filter-out dtbo,$(AB_OTA_PARTITIONS))
BOARD_VENDOR_KERNEL_MODULES_LOAD := \
    bluetooth.ko \
    btqca.ko \
    hci_uart.ko \
    videocc-sm8250.ko \
    venus-core.ko \
    venus-dec.ko \
    venus-enc.ko \
    ax_dragonite.ko

# Properties
TARGET_SYSTEM_PROP += $(DEVICE_PATH)/system.prop
TARGET_VENDOR_PROP += $(DEVICE_PATH)/vendor.prop

# Sepolicy
BOARD_VENDOR_SEPOLICY_DIRS += $(DEVICE_PATH)/sepolicy/vendor

# Wi-Fi (ath11k mainline)
SOONG_CONFIG_XIAOMI_KONA_WIFI_SYMLINK_VERSION := v2
WIFI_DRIVER_DEFAULT :=
WIFI_DRIVER_STATE_CTRL_PARAM :=
WIFI_DRIVER_STATE_OFF :=
WIFI_DRIVER_STATE_ON :=

# Inherit from the proprietary version
include vendor/xiaomi/pipa/BoardConfigVendor.mk
