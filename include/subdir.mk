# SPDX-License-Identifier: GPL-2.0-only
#
# Copyright (C) 2007-2020 OpenWrt.org

ifeq ($(MAKECMDGOALS),prereq)
  SUBTARGETS:=prereq
  PREREQ_ONLY:=1
# For target/linux related targets, add DTB build and schema checks
else ifneq ($(filter target/linux/%,$(MAKECMDGOALS)),)
  SUBTARGETS:=$(DEFAULT_SUBDIR_TARGETS) dtb dtbs_check
else
  SUBTARGETS:=$(DEFAULT_SUBDIR_TARGETS)
endif

subtarget-default = $(filter-out ., \
	$(if $($(1)/builddirs-$(2)),$($(1)/builddirs-$(2)), \
	$(if $($(1)/builddirs-default),$($(1)/builddirs-default), \
	$($(1)/builddirs))))

define subtarget
  $(call warn_eval,$(1),t,T,$(1)/$(2): $($(1)/) $(foreach bd,$(call subtarget-default,$(1),$(2)),$(1)/$(bd)/$(2)))

endef

define ERROR
	($(call MESSAGE, $(2)); $(if $(BUILD_LOG), echo "$(2)" >> $(BUILD_LOG_DIR)/$(1)/error.txt;) $(if $(3),, exit 1;))
endef

diralias=$(if $(findstring /,$(1)),$(notdir $(1)))

subdir_make_opts = \
	$(if $(SUBDIR_MAKE_DEBUG),-d) -r -C $(1) \
		BUILD_SUBDIR="$(1)" \
		BUILD_VARIANT="$(4)" \
		ALL_VARIANTS="$(5)"

ifdef CONFIG_PKG_BUILD_SANDBOX
  SANDBOX_DIR:=$(BUILD_DIR_BASE)/sandbox-$(TARGET_DIR_NAME)

  # 1: subdir, 2: build variant, 3: build type
  sandbox_id = $(notdir $(1))$(if $(3),+$(3),$(if $(filter-out __default,$(2)),.$(2)))

  # The variants of a dependency that the packages of one variant of the
  # consumer depend on. A dependency without a variant gives "*".
  # 1: variant-deps of the consumer, 2: variant of the consumer, 3: dependency
  sandbox_variants_wanted = \
	$(patsubst $(2)=$(3)=%,%,$(filter $(2)=$(3)=%,$(1))) \
	$(patsubst *=$(3)=%,%,$(filter *=$(3)=%,$(1)))

  # A build dependency can name the source package and not one of its
  # binary packages. The consumer then gets all selected variants. The
  # metadata lists every edge to a source package with variants, so a
  # consumer variant without an entry does not need that dependency.
  # 1: dependency, 2: wanted variants, 3: variant-deps of the consumer
  sandbox_variants_pick = \
	$(if $(filter *,$(2)),$(call subdir_variants,$(1)), \
	$(if $(strip $(2)),$(or $(filter $(2),$(call subdir_variants,$(1))),$(call subdir_variants,$(1))), \
	$(if $(findstring =$(1)=,$(3)),,$(call subdir_variants,$(1)))))

  # 1: subdir, 2: variant
  sandbox_variants_before = $(subst :, ,$(patsubst ^%,%,$(firstword \
	$(subst :$(2):, ,^:$(subst $(space),:,$(strip $(call subdir_variants,$(1)))):))))

  # A package without a variant is packed in the first variant only. A later
  # variant that depends on it reads the package information of the first
  # variant. Variants of a source with parallel variants have no order.
  # 1: subdir, 2: variant-deps, 3: variant
  sandbox_self_deps = $(if $($(1)/parallel-variants),, \
	$(foreach variant,$(sort $(patsubst *,$(firstword $(call subdir_variants,$(1))),$(call sandbox_variants_wanted,$(2),$(3),$(1)))), \
	$(if $(filter $(variant),$(call sandbox_variants_before,$(1),$(3))),$(call sandbox_id,$(1),$(variant))-dev)))

  # The host builds of the core packages run outside of the sandbox, and
  # every sandbox sees their files. They have no dev package.
  # 1: make dependencies of the package, 2: variant-deps, 3: variant
  sandbox_deps = $(sort \
	$(foreach dep,$(patsubst %/compile,%,$(filter-out %/host/compile,$(filter package/%/compile,$(1)))),$(foreach variant,$(call sandbox_variants_pick,$(dep),$(call sandbox_variants_wanted,$(2),$(3),$(dep)),$(2)),$(call sandbox_id,$(dep),$(variant))-dev)) \
	$(foreach dep,$(patsubst %/host/compile,%,$(filter package/feeds/%/host/compile,$(1))),$(call sandbox_id,$(dep),,host)-dev))

  # 1: subdir, 2: target, 3: build type
  sandbox_use = $(and $(filter package/%,$(1)),$(if $(3),$(filter package/feeds/%,$(1)),1))

  # 1: subdir, 2: build variant, 3: build type
  sandbox_make = env \
	SB_ID="$(call sandbox_id,$(1),$(2),$(3))" \
	SB_SUBDIR="$(1)" \
	SB_VARIANT="$(2)" \
	SB_DEPS="$(if $(3),$($(1)/$(3)/sandbox-deps),$($(1)/sandbox-deps/$(or $(2),__default)))" \
	SB_HOSTPKG_DIR="$(STAGING_DIR_HOSTPKG)" \
	SB_CROSS="$(if $(filter /%,$(TARGET_CROSS)),,$(TOOLCHAIN_DIR)/bin/)$(TARGET_CROSS)" \
	SB_HOST_BUILD_DIR="$(BUILD_DIR_BASE)/hostpkg" \
	SB_DL_DIR="$(DL_DIR)" \
	SB_DIR="$(SANDBOX_DIR)" \
	SB_TOPDIR="$(TOPDIR)" \
	SB_STAGING_DIR="$(STAGING_DIR)" \
	SB_BUILD_DIR="$(BUILD_DIR)" \
	SB_TMP_DIR="$(TMP_DIR)" \
	SB_HOST_DIR="$(STAGING_DIR_HOST)" \
	SB_SIGN_KEY="$(if $(CONFIG_SIGN_EACH_PACKAGE),$(BUILD_KEY_APK_SEC))" \
	$(SCRIPT_DIR)/sandbox-run.sh
endif

# 1: subdir
# 2: target
# 3: build type
# 4: build variant
sandbox_wrap = $(if $(call sandbox_use,$(1),$(2),$(3)),$(call sandbox_make,$(1),$(4),$(3)))

# 1: subdir
# 2: target
# 3: build type
# 4: build variant
# 5: all variants
log_make = \
	 $(if $(call debug,$(1),v),,@)+ \
	 $(if $(BUILD_LOG), \
		set -o pipefail; \
		mkdir -p $(BUILD_LOG_DIR)/$(1)$(if $(4),/$(4));) \
	$(SCRIPT_DIR)/time.pl "time: $(1)$(if $(4),/$(4))/$(if $(3),$(3)-)$(2)" \
	$(sandbox_wrap) \
	$(SUBMAKE) $(subdir_make_opts) $(if $(3),$(3)-)$(2) \
		$(if $(BUILD_LOG),SILENT= 2>&1 | tee $(BUILD_LOG_DIR)/$(1)$(if $(4),/$(4))/$(if $(3),$(3)-)$(2).txt)

ifdef CONFIG_AUTOREMOVE
rebuild_check = \
	@-$(sandbox_wrap) $(NO_TRACE_MAKE) $(subdir_make_opts) check-depends >/dev/null 2>/dev/null; \
		$(if $(BUILD_LOG),mkdir -p $(BUILD_LOG_DIR)/$(1)$(if $(4),/$(4));) \
		$(sandbox_wrap) $(NO_TRACE_MAKE) $(if $(BUILD_LOG),-d) -q $(subdir_make_opts) .$(if $(3),$(3)-)$(2) \
			> $(if $(BUILD_LOG),$(BUILD_LOG_DIR)/$(1)$(if $(4),/$(4))/check-$(if $(3),$(3)-)$(2).txt,/dev/null) 2>&1 || \
			$(sandbox_wrap) $(SUBMAKE) $(subdir_make_opts) clean-build >/dev/null 2>/dev/null

endif

subdir_variants = $(filter-out *,$(if $(BUILD_VARIANT),$(BUILD_VARIANT),$(if $(strip $($(1)/variants)),$($(1)/variants),$(if $($(1)/default-variant),$($(1)/default-variant),__default))))

# Parameters: <subdir> <builddir> <target> <variant>
define subdir_variant
	$(if $(BUILD_LOG),@mkdir -p $(BUILD_LOG_DIR)/$(1)/$(2)/$(filter-out __default,$(4)))
	$(if $($(1)/autoremove),$(call rebuild_check,$(1)/$(2),$(3),,$(filter-out __default,$(4)),$($(1)/$(2)/variants)))
	$(call log_make,$(1)/$(2),$(3),,$(filter-out __default,$(4)),$($(1)/$(2)/variants)) \
		|| $(call ERROR,$(1),   ERROR: $(1)/$(2) failed to build$(if $(filter-out __default,$(4)), (build variant: $(4))).,$(findstring $(2),$($(1)/builddirs-ignore-$(3))))
endef

# Parameters: <subdir> <builddir> <target> <build type>
define subdir_btype
	$(call log_make,$(1)/$(2),$(3),$(4),,$($(1)/$(2)/variants)) \
		|| $(call ERROR,$(1),   ERROR: $(1)/$(2) [$(4)] failed to build.,$(findstring $(2),$($(1)/builddirs-ignore-$(4)-$(3))))
endef

# Parameters: <subdir>
define subdir
  $(call warn,$(1),d,D $(1))
  $(foreach bd,$($(1)/builddirs),
    $(call warn,$(1),d,BD $(1)/$(bd))
    $(if $(CONFIG_PKG_BUILD_SANDBOX),$(foreach variant,$(call subdir_variants,$(1)/$(bd)),
      $(1)/$(bd)/sandbox-deps/$(variant):=$(call sandbox_deps,$($(1)/$(bd)/compile),$($(1)/$(bd)/variant-deps),$(variant)) $(call sandbox_self_deps,$(1)/$(bd),$($(1)/$(bd)/variant-deps),$(variant))
    ))
    $(if $(CONFIG_PKG_BUILD_SANDBOX),$(1)/$(bd)/host/sandbox-deps:=$(call sandbox_deps,$($(1)/$(bd)/host/compile)))
    $(foreach target,$(SUBTARGETS) $($(1)/subtargets),
      $(foreach btype,$(buildtypes-$(bd)),
        $(call warn_eval,$(1)/$(bd),t,T,$(1)/$(bd)/$(btype)/$(target): $(if $(NO_DEPS)$(QUILT),,$($(1)/$(bd)/$(btype)/$(target)) $(call $(1)//$(btype)/$(target),$(1)/$(bd)/$(btype))))
	$$(call subdir_btype,$(1),$(bd),$(target),$(btype))
        $(if $(call diralias,$(bd)),$(call warn_eval,$(1)/$(bd),l,T,$(1)/$(call diralias,$(bd))/$(btype)/$(target): $(1)/$(bd)/$(btype)/$(target)))
      )
      $(if $($(1)/$(bd)/parallel-variants),
        $(foreach variant,$(call subdir_variants,$(1)/$(bd)),
          $(call warn_eval,$(1)/$(bd),t,T,$(1)/$(bd)/$(variant)/$(target): $(if $(NO_DEPS)$(QUILT),,$($(1)/$(bd)/$(target)) $(call $(1)//$(target),$(1)/$(bd))))
	$$(call subdir_variant,$(1),$(bd),$(target),$(variant))
        )
        $(call warn_eval,$(1)/$(bd),t,T,$(1)/$(bd)/$(target): $(foreach variant,$(call subdir_variants,$(1)/$(bd)),$(1)/$(bd)/$(variant)/$(target)))
      ,
        $(call warn_eval,$(1)/$(bd),t,T,$(1)/$(bd)/$(target): $(if $(NO_DEPS)$(QUILT),,$($(1)/$(bd)/$(target)) $(call $(1)//$(target),$(1)/$(bd))))
          $(foreach variant,$(call subdir_variants,$(1)/$(bd)),
	$$(call subdir_variant,$(1),$(bd),$(target),$(variant))
          )
      )
      $(if $(PREREQ_ONLY)$(DUMP_TARGET_DB),,
        # aliases
        $(if $(call diralias,$(bd)),$(call warn_eval,$(1)/$(bd),l,T,$(1)/$(call diralias,$(bd))/$(target): $(1)/$(bd)/$(target)))
	  )
	)
  )
  $(foreach target,$(SUBTARGETS) $($(1)/subtargets),$(call subtarget,$(1),$(target)))
endef

ifndef DUMP_TARGET_DB
# Parameters: <subdir> <name> <target> <depends> <config options> <stampfile location>
define stampfile
  $(1)/stamp-$(3):=$(if $(6),$(6),$(STAGING_DIR))/stamp/.$(2)_$(3)$(5)
  $$($(1)/stamp-$(3)): $(TMP_DIR)/.build $(4)
	@+$(SCRIPT_DIR)/timestamp.pl -n $$($(1)/stamp-$(3)) $(1) $(4) || \
		$(MAKE) $(if $(QUIET),--no-print-directory) $$($(1)/flags-$(3)) $(1)/$(3)
	@mkdir -p $$$$(dirname $$($(1)/stamp-$(3)))
	@touch $$($(1)/stamp-$(3))

  $$(if $(call debug,$(1),v),,.SILENT: $$($(1)/stamp-$(3)))

  .PRECIOUS: $$($(1)/stamp-$(3)) # work around a make bug

  $(1)//clean+=$(1)/stamp-$(3)/clean
  $(1)/stamp-$(3)/clean: FORCE
	@rm -f $$($(1)/stamp-$(3))

endef
endif
