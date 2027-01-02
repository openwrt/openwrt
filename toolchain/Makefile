# 
# Copyright (C) 2007-2009 OpenWrt.org
#
# This is free software, licensed under the GNU General Public License v2.
# See /LICENSE for more information.
#
# Main makefile for the toolchain
#
# Steps:
# 1) toolchain/binutils/compile
#    build & install binutils
# 2) toolchain/gcc/minimal/compile
#    build & install a minimal gcc, needed for steps 3 & 4
# 3) toolchain/kernel-headers/compile
#    install kernel headers, needed for step 4
# 4) toolchain/libc/headers/compile
#    build & install libc headers & support files, needed for step 5
# 5) toolchain/gcc/initial/compile
#    build & install an initial gcc, needed for step 6
# 6) toolchain/libc/compile
#    build & install the final libc
# 7) toolchain/gcc/final/compile
#    build & install the final gcc
#
# For musl, steps 2 and 4 are skipped, and step 3 is done after 5

curdir:=toolchain

# subdirectories to descend into
$(curdir)/builddirs := $(if $(CONFIG_GDB),gdb) $(if $(CONFIG_EXTERNAL_TOOLCHAIN),wrapper,kernel-headers binutils gcc/initial gcc/final $(LIBC) fortify-headers) $(if $(CONFIG_NASM),nasm) $(if $(CONFIG_USE_MOLD),mold)

# builddir dependencies
# GCC version string and buildbot rebuild check, computed on first use.
toolchain_hash=$(eval toolchain_hash:=$(shell find toolchain -type f ! -path '*/.*' \
	! -name '*.orig' ! -name '*.rej' ! -name '*~' -exec $(MKHASH) -n md5 {} + | \
	LC_ALL=C sort | $(MKHASH) md5 | cut -c1-10))$(toolchain_hash)

ifeq ($(CONFIG_EXTERNAL_TOOLCHAIN),)
  $(curdir)/gcc/%: export TOOLCHAIN_HASH=$(toolchain_hash)

  ifdef CONFIG_USE_MUSL
    $(curdir)/gcc/initial/compile:=$(curdir)/binutils/compile
    $(curdir)/kernel-headers/compile:=$(curdir)/gcc/initial/compile
  else
    $(curdir)/builddirs += $(LIBC)/headers gcc/minimal
    $(curdir)/gcc/minimal/compile:=$(curdir)/binutils/compile
    $(curdir)/kernel-headers/compile:=$(curdir)/gcc/minimal/compile
    $(curdir)/$(LIBC)/headers/compile:=$(curdir)/kernel-headers/compile
    $(curdir)/gcc/initial/compile:=$(curdir)/$(LIBC)/headers/compile
  endif

  $(curdir)/$(LIBC)/compile:=$(curdir)/gcc/initial/compile $(curdir)/kernel-headers/compile
  $(curdir)/gcc/final/compile:=$(curdir)/$(LIBC)/compile
endif

ifndef DUMP_TARGET_DB
ifneq ($(ARCH),)
  $(TOOLCHAIN_DIR)/info.mk: .config
	@for dir in $(TOOLCHAIN_DIR); do ( \
		$(if $(QUIET),,set -x;) \
		mkdir -p "$$dir"; \
		cd "$$dir"; \
		ln -nsf lib lib64; \
		ln -nsf lib lib32; \
		mkdir -p stamp lib usr/include usr/lib ; \
	); done
	@grep GCC_VERSION $@ >/dev/null 2>&1 || $(INSTALL_DATA) $(TOPDIR)/toolchain/info.mk $@
	@touch $@
endif
endif

ifdef CONFIG_BUILDBOT
  $(TOOLCHAIN_DIR)/stamp/.ver_check: $(TMP_DIR)/.build
	$(call locked, \
		[ "$$(cat $@ 2>/dev/null)" = "$(toolchain_hash)" ] || { \
			rm -rf $(BUILD_DIR) $(STAGING_DIR) $(TOOLCHAIN_DIR) $(BUILD_DIR_TOOLCHAIN); \
			mkdir -p $(TOOLCHAIN_DIR)/stamp; \
			echo $(toolchain_hash) > $@; \
		}; \
		touch $@ \
	,toolchain-ver-check)

$(TOOLCHAIN_DIR)/info.mk $(STAGING_DIR)/.prepared: $(TOOLCHAIN_DIR)/stamp/.ver_check
endif

# prerequisites for the individual targets
$(curdir)/ := .config prereq
$(curdir)//compile = $(STAGING_DIR)/.prepared $(TOOLCHAIN_DIR)/info.mk $(tools/stamp-compile)

ifndef DUMP_TARGET_DB
$(TOOLCHAIN_DIR)/stamp/.gcc_final_installed:
endif

$(curdir)/install: $(curdir)/compile
ifeq ($(CONFIG_EXTERNAL_TOOLCHAIN),)
ifneq ($(CONFIG_USE_ICECC),)
	@set -e; \
	mkdir -p "$(TOOLCHAIN_DIR)/icecc-bin"; \
	TOOLS=""; \
	for tool in gcc g++; do \
		BIN="$(TOOLCHAIN_DIR)/bin/$(TARGET_CROSS)$$tool"; \
		REAL="$${BIN}.real"; \
		[ -e "$$BIN" ] || continue; \
		ln -sf "$(STAGING_DIR_HOST)/bin/icecc" "$(TOOLCHAIN_DIR)/icecc-bin/$(TARGET_CROSS)$$tool"; \
		if file -b "$$BIN" | grep -q ELF; then \
			mv -f "$$BIN" "$$REAL"; \
		fi; \
		TOOLS="$$TOOLS $$REAL"; \
	done; \
	if [ ! -f "$(TOOLCHAIN_DIR)/.icecc-env" ] || [ "$(TOOLCHAIN_DIR)/stamp/.gcc_final_installed" -nt "$(TOOLCHAIN_DIR)/.icecc-env" ]; then \
		rm -f "$(TOOLCHAIN_DIR)"/icecc-env-*.tar.gz; \
		TMP_ICECC=$$(mktemp -d); \
		(cd "$$TMP_ICECC" && "$(STAGING_DIR_HOST)/bin/icecc-create-env" --gcc $$TOOLS); \
		TAR_NAME=$$(basename "$$TMP_ICECC"/*.tar.gz); \
		mv -f "$$TMP_ICECC/$$TAR_NAME" "$(TOOLCHAIN_DIR)/icecc-env-$$TAR_NAME"; \
		echo "$(TOOLCHAIN_DIR)/icecc-env-$$TAR_NAME" > "$(TOOLCHAIN_DIR)/.icecc-env"; \
		rm -rf "$$TMP_ICECC"; \
	fi; \
	ICECC_TAR=$$(cat "$(TOOLCHAIN_DIR)/.icecc-env"); \
	CXX_LINE=""; \
	[ -x "$(TOOLCHAIN_DIR)/bin/$(TARGET_CROSS)g++.real" ] && \
		CXX_LINE='export ICECC_CXX="$(TOOLCHAIN_DIR)/bin/$(TARGET_CROSS)g++.real"'; \
	ZERO_INIT_CASE=""; \
	ICECC_VER=$$("$(STAGING_DIR_HOST)/bin/icecc" --version 2>/dev/null | awk '{print $$2}'); \
	case "$$ICECC_VER" in \
		""|0.*|1.[0-3]|1.[0-3].*) \
			ZERO_INIT_CASE="		-fzero-init-padding-bits=*) use_icecc=0; set -- \"\$$@\" \"\$$arg\" ;;";; \
	esac; \
	for tool in gcc g++; do \
		BIN="$(TOOLCHAIN_DIR)/bin/$(TARGET_CROSS)$$tool"; \
		REAL="$${BIN}.real"; \
		[ -f "$$REAL" ] || continue; \
		{ \
			printf '%s\n' \
				'#!/bin/sh' \
				'export STAGING_DIR="$${STAGING_DIR:-$(STAGING_DIR)}"' \
				'export ICECC_VERSION="'"$$ICECC_TAR"'"' \
				'export ICECC_CC="$(TOOLCHAIN_DIR)/bin/$(TARGET_CROSS)gcc.real"'; \
			[ -n "$$CXX_LINE" ] && printf '%s\n' "$$CXX_LINE"; \
			printf '%s\n' \
				'export ICECC_CARET_WORKAROUND=0' \
				'first=1; prev_G=0; use_icecc=1' \
				'for arg in "$$@"; do' \
				'	[ "$$first" -eq 1 ] && { set --; first=0; }' \
				'	[ "$$prev_G" -eq 1 ] && { set -- "$$@" "-G$$arg"; prev_G=0; continue; }' \
				'	case "$$arg" in' \
				'		-G) prev_G=1 ;;'; \
			[ -n "$$ZERO_INIT_CASE" ] && printf '%s\n' "$$ZERO_INIT_CASE"; \
			printf '%s\n' \
				'		*) set -- "$$@" "$$arg" ;;' \
				'	esac' \
				'done' \
				'if [ "$$use_icecc" -eq 1 ]; then' \
				'	exec "$(TOOLCHAIN_DIR)/icecc-bin/$(TARGET_CROSS)'"$$tool"'" "$$@"' \
				'else' \
				'	exec "'"$$REAL"'" "$$@"' \
				'fi'; \
		} > "$$BIN"; \
		chmod +x "$$BIN"; \
	done
else
	@for tool in gcc g++; do \
		BIN="$(TOOLCHAIN_DIR)/bin/$(TARGET_CROSS)$$tool"; \
		REAL="$${BIN}.real"; \
		[ -f "$$REAL" ] && mv -f "$$REAL" "$$BIN"; \
	done; \
	rm -rf "$(TOOLCHAIN_DIR)/icecc-bin" "$(TOOLCHAIN_DIR)/.icecc-env" "$(TOOLCHAIN_DIR)"/icecc-env-*.tar.gz
endif

ICECC_STATE_STAMP := $(TOOLCHAIN_DIR)/stamp/.icecc_state_$(if $(CONFIG_USE_ICECC),y,n)

$(ICECC_STATE_STAMP):
	@mkdir -p "$(dir $@)"
	@rm -f "$(TOOLCHAIN_DIR)/stamp/.icecc_state_"*
	@touch "$@"

$(TOOLCHAIN_DIR)/stamp/.toolchain_installed: $(ICECC_STATE_STAMP)
endif

$(eval $(call stampfile,$(curdir),toolchain,compile,$(TOOLCHAIN_DIR)/stamp/.gcc_final_installed,,$(TOOLCHAIN_DIR)))
$(eval $(call stampfile,$(curdir),toolchain,check,$(TMP_DIR)/.build))
$(eval $(call subdir,$(curdir)))

