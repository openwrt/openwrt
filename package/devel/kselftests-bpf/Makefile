#
# Copyright (C) 2021 Tony Ambardar <itugrok@yahoo.com>
#
# This is free software, licensed under the GNU General Public License v2.
# See /LICENSE for more information.
#

include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=kselftests-bpf
PKG_VERSION:=$(LINUX_VERSION)
PKG_RELEASE:=2
PKG_MAINTAINER:=Tony Ambardar <itugrok@yahoo.com>

PKG_BUILD_FLAGS:=no-lto
PKG_BUILD_PARALLEL:=1
PKG_FLAGS:=nonshared
PKG_BUILD_DEPENDS:=!LINUX_6_18:bpftool/host

include $(INCLUDE_DIR)/package.mk
include $(INCLUDE_DIR)/nls.mk

# Linux 6.18 does not need clang for the targets built here.
ifeq ($(CONFIG_LINUX_6_18),)
  include $(INCLUDE_DIR)/bpf.mk
endif

define Package/kselftests-bpf
  SECTION:=devel
  CATEGORY:=Development
  DEPENDS:= \
	+libelf +zlib +libpthread +librt +libpcap @!IN_SDK \
	@KERNEL_DEBUG_FS @KERNEL_DEBUG_INFO_BTF @KERNEL_BPF_EVENTS \
	@(LINUX_6_18||HAS_BPF_TOOLCHAIN)
  TITLE:=Linux Kernel Selftests (BPF)
  URL:=https://www.kernel.org
endef

define Package/kselftests-bpf/config
	config KSELFTESTS_BPF_CLANG
		bool
		depends on PACKAGE_kselftests-bpf && !LINUX_6_18
		select NEED_BPF_TOOLCHAIN
		default y
endef

define Package/kselftests-bpf/description
  kselftests-bpf is the Linux kernel BPF test suite
endef

EXE_TARGETS:= \
	test_verifier

MOD_TARGETS:= \
	bpf_testmod.ko

MAKE_PATH:=tools/testing/selftests/bpf

# Use SAN_CFLAGS to cover target libbpf as well as userspace selftests,
# without passing target flags to host tools or kernel modules.
# Clear SAN_LDFLAGS to prevent its default from exporting SAN_CFLAGS
# through LDFLAGS to host tools.
MAKE_VARS:= \
	ARCH="$(LINUX_KARCH)" \
	CROSS_COMPILE="$(TARGET_CROSS)" \
	SAN_CFLAGS="$(TARGET_CFLAGS) $(TARGET_CPPFLAGS)" \
	SAN_LDFLAGS="" \
	LDLIBS="$(TARGET_LDFLAGS)" \
	TOOLCHAIN_INCLUDE="$(TOOLCHAIN_INC_DIRS)" \
	KBUILD_OUTPUT="$(LINUX_DIR)"

# Use our host bpftool, as Linux 7.3 builds its own with SAN_CFLAGS.
ifeq ($(CONFIG_LINUX_6_18),)
  MAKE_VARS+= \
	BPFTOOL="$(STAGING_DIR_HOST)/usr/sbin/bpftool" \
	CLANG="$(CLANG)" \
	LLVM_STRIP="$(LLVM_STRIP)"
endif

MAKE_FLAGS:= \
	$(if $(findstring c,$(OPENWRT_VERBOSE)),V=1,V='') \
	OUTPUT=$(PKG_BUILD_DIR)

define Build/Compile
	+$(MAKE_VARS) \
	$(MAKE) $(PKG_JOBS) -C $(LINUX_DIR)/$(MAKE_PATH) \
		$(MAKE_FLAGS) $(EXE_TARGETS) $(MOD_TARGETS) ;
endef

define Package/kselftests-bpf/install
	$(INSTALL_DIR) $(1)/usr/libexec/$(PKG_NAME)
	$(foreach tgt,$(MOD_TARGETS), \
		$(INSTALL_DATA) \
			$(PKG_BUILD_DIR)/$(tgt) $(1)/usr/libexec/$(PKG_NAME); \
	)
	$(foreach tgt,$(EXE_TARGETS), \
		$(INSTALL_BIN) \
			$(PKG_BUILD_DIR)/$(tgt) $(1)/usr/libexec/$(PKG_NAME); \
	)
endef

$(eval $(call BuildPackage,kselftests-bpf))
