#
# Copyright (C) 2026 The LineageOS Project
#
# SPDX-License-Identifier: Apache-2.0
#

# Inherit from those products. Most specific first.
$(call inherit-product, $(SRC_TARGET_DIR)/product/core_64_bit_only.mk)
$(call inherit-product, $(SRC_TARGET_DIR)/product/full_base_telephony.mk)

# Inherit from macan device
$(call inherit-product, device/oneplus/macan/device.mk)

# Inherit some common Lineage stuff.
$(call inherit-product, vendor/lineage/config/common_full_phone.mk)

PRODUCT_NAME := lineage_macan
PRODUCT_DEVICE := macan
PRODUCT_MANUFACTURER := OnePlus
PRODUCT_BRAND := OnePlus
PRODUCT_MODEL := CPH2769

PRODUCT_GMS_CLIENTID_BASE := android-oneplus

PRODUCT_BUILD_PROP_OVERRIDES += \
    BuildDesc="qssi_64-user 17 CP2A.260605.016 1793803937232 release-keys" \
    BuildFingerprint=OnePlus/CPH2769EEA/OP612DL1:17/CP2A.260605.016/B.R4T3.219256d_53b128_505b2f:user/release-keys \
    DeviceName=OP612DL1 \
    DeviceProduct=CPH2769 \
    SystemDevice=OP612DL1 \
    SystemName=CPH2769
