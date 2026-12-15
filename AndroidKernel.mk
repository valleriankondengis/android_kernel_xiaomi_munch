# Android makefile to build the munch-7.4 kernel as part of the Android build.
# Pattern taken from E404 (kernel-e404-bpf2/AndroidKernel.mk) and adapted
# for the mainline 7.4 layout: DTS lives in arch/arm64/boot/dts/qcom/
# (not arch/arm64/boot/dts/vendor/qcom/), there is no techpack sub-build,
# and the only DTB packaged is sm8250-xiaomi-munch.dtb.
# BoardConfig (device tree, branch 17) expects:
#   TARGET_KERNEL_SOURCE := kernel/xiaomi/munch
#   TARGET_KERNEL_CONFIG := munch_defconfig
#   BOARD_KERNEL_IMAGE_NAME := Image
#   BOARD_INCLUDE_DTB_IN_BOOTIMG := true
#   BOARD_KERNEL_SEPARATED_DTBO := true
# DTBO: sm8250-xiaomi-munch-overlay.dtbo, packed with mkdtboimg.py if
# the ROM build provides it; otherwise the .dtbo is left in KERNEL_OUT.

KERNEL_TARGET := $(strip $(INSTALLED_KERNEL_TARGET))
ifeq ($(KERNEL_TARGET),)
INSTALLED_KERNEL_TARGET := $(PRODUCT_OUT)/kernel
endif

INSTALLED_DTBIMAGE_TARGET := $(PRODUCT_OUT)/dtb.img

TARGET_KERNEL_ARCH := $(strip $(TARGET_KERNEL_ARCH))
ifeq ($(TARGET_KERNEL_ARCH),)
KERNEL_ARCH := arm64
else
KERNEL_ARCH := $(TARGET_KERNEL_ARCH)
endif

TARGET_KERNEL_CROSS_COMPILE_PREFIX := $(strip $(TARGET_KERNEL_CROSS_COMPILE_PREFIX))
ifeq ($(TARGET_KERNEL_CROSS_COMPILE_PREFIX),)
KERNEL_CROSS_COMPILE := aarch64-linux-gnu-
else
KERNEL_CROSS_COMPILE := $(shell pwd)/$(TARGET_TOOLS_PREFIX)
endif

ifeq ($(KERNEL_LLVM_SUPPORT),true)
KERNEL_LLVM_BIN := $(shell pwd)/$(CLANG)
real_cc := REAL_CC=$(KERNEL_LLVM_BIN) CLANG_TRIPLE=aarch64-linux-gnu-
else
real_cc :=
endif

TARGET_KERNEL_SOURCE := kernel/xiaomi/munch
KERNEL_OUT := $(TARGET_OUT_INTERMEDIATES)/KERNEL_OBJ
KERNEL_SYMLINK := $(TARGET_OUT_INTERMEDIATES)/KERNEL_OBJ
KERNEL_USR := $(KERNEL_SYMLINK)/usr

KERNEL_DEFCONFIG := $(strip $(TARGET_KERNEL_CONFIG))
ifeq ($(KERNEL_DEFCONFIG),)
KERNEL_DEFCONFIG := munch_defconfig
endif

KERNEL_CONFIG := $(KERNEL_OUT)/.config
KERNEL_HEADERS_INSTALL := $(KERNEL_OUT)/usr
KERNEL_MODULES_INSTALL ?= system
KERNEL_MODULES_OUT ?= $(PRODUCT_OUT)/$(KERNEL_MODULES_INSTALL)/lib/modules

# Uncompressed Image, as BOARD_KERNEL_IMAGE_NAME requires.
TARGET_PREBUILT_INT_KERNEL := $(KERNEL_OUT)/arch/$(KERNEL_ARCH)/boot/Image
TARGET_PREBUILT_KERNEL := $(TARGET_PREBUILT_INT_KERNEL)

BOARD_VENDOR_KERNEL_MODULES += $(wildcard $(KERNEL_MODULES_OUT)/*.ko)

define mv-modules
mdpath=`find $(KERNEL_MODULES_OUT) -type f -name modules.dep`;\
if [ "$$mdpath" != "" ];then\
mpath=`dirname $$mdpath`;\
ko=`find $$mpath/kernel -type f -name *.ko`;\
for i in $$ko; do mv $$i $(KERNEL_MODULES_OUT)/; done;\
fi
endef

define clean-module-folder
mdpath=`find $(KERNEL_MODULES_OUT) -type f -name modules.dep`;\
if [ "$$mdpath" != "" ];then\
mpath=`dirname $$mdpath`; rm -rf $$mpath;\
fi
endef

$(KERNEL_OUT):
	mkdir -p $(KERNEL_OUT)

$(KERNEL_CONFIG): $(KERNEL_OUT)
	$(MAKE) -C $(TARGET_KERNEL_SOURCE) O=$(KERNEL_OUT) ARCH=$(KERNEL_ARCH) CROSS_COMPILE=$(KERNEL_CROSS_COMPILE) $(real_cc) $(KERNEL_DEFCONFIG)

$(KERNEL_HEADERS_INSTALL): $(KERNEL_CONFIG)
	$(MAKE) -C $(TARGET_KERNEL_SOURCE) O=$(KERNEL_OUT) ARCH=$(KERNEL_ARCH) CROSS_COMPILE=$(KERNEL_CROSS_COMPILE) $(real_cc) headers_install

$(TARGET_PREBUILT_INT_KERNEL): $(KERNEL_CONFIG) $(KERNEL_HEADERS_INSTALL)
	$(hide) echo "Building kernel..."
	$(MAKE) -C $(TARGET_KERNEL_SOURCE) O=$(KERNEL_OUT) ARCH=$(KERNEL_ARCH) CROSS_COMPILE=$(KERNEL_CROSS_COMPILE) $(real_cc) Image
	$(MAKE) -C $(TARGET_KERNEL_SOURCE) O=$(KERNEL_OUT) ARCH=$(KERNEL_ARCH) CROSS_COMPILE=$(KERNEL_CROSS_COMPILE) $(real_cc) modules
	$(MAKE) -C $(TARGET_KERNEL_SOURCE) O=$(KERNEL_OUT) INSTALL_MOD_PATH=$(PRODUCT_OUT)/$(KERNEL_MODULES_INSTALL) INSTALL_MOD_STRIP=1 ARCH=$(KERNEL_ARCH) CROSS_COMPILE=$(KERNEL_CROSS_COMPILE) $(real_cc) modules_install
	$(mv-modules)
	$(clean-module-folder)

# DTB image: only the munch DTB, not every qcom DTB in the tree.
$(INSTALLED_DTBIMAGE_TARGET): $(TARGET_PREBUILT_INT_KERNEL)
	cat $(KERNEL_OUT)/arch/$(KERNEL_ARCH)/boot/dts/qcom/sm8250-xiaomi-munch.dtb > $@

INSTALLED_DTBOIMAGE_TARGET := $(PRODUCT_OUT)/dtbo.img
$(INSTALLED_DTBOIMAGE_TARGET): $(TARGET_PREBUILT_INT_KERNEL)
	$(hide) if command -v mkdtboimg.py >/dev/null 2>&1; then \
		mkdtboimg.py create $@ $(KERNEL_OUT)/arch/$(KERNEL_ARCH)/boot/dts/qcom/sm8250-xiaomi-munch-overlay.dtbo; \
	else \
		cp $(KERNEL_OUT)/arch/$(KERNEL_ARCH)/boot/dts/qcom/sm8250-xiaomi-munch-overlay.dtbo $@.dtbo; \
		$(warning "mkdtboimg.py not found; dtbo.img not packed, raw .dtbo copied to $@.dtbo"); \
	fi

.PHONY: kerneltags
kerneltags: $(KERNEL_OUT) $(KERNEL_CONFIG)
	$(MAKE) -C $(TARGET_KERNEL_SOURCE) O=$(KERNEL_OUT) ARCH=$(KERNEL_ARCH) CROSS_COMPILE=$(KERNEL_CROSS_COMPILE) $(real_cc) tags

.PHONY: kernelconfig
kernelconfig: $(KERNEL_OUT) $(KERNEL_CONFIG)
	env KCONFIG_NOTIMESTAMP=true \
	     $(MAKE) -C $(TARGET_KERNEL_SOURCE) O=$(KERNEL_OUT) ARCH=$(KERNEL_ARCH) CROSS_COMPILE=$(KERNEL_CROSS_COMPILE) $(real_cc) menuconfig
	env KCONFIG_NOTIMESTAMP=true \
	     $(MAKE) -C $(TARGET_KERNEL_SOURCE) O=$(KERNEL_OUT) ARCH=$(KERNEL_ARCH) CROSS_COMPILE=$(KERNEL_CROSS_COMPILE) $(real_cc) savedefconfig
	cp $(KERNEL_OUT)/defconfig $(TARGET_KERNEL_SOURCE)/arch/$(KERNEL_ARCH)/configs/$(KERNEL_DEFCONFIG)
