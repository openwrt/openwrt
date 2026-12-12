# SPDX-License-Identifier: GPL-2.0-only
#
# Copyright (C) 2006-2022 OpenWrt.org

ifndef DUMP
  include $(INCLUDE_DIR)/feeds.mk
endif

IPKG_STATE_DIR:=$(TARGET_DIR)/usr/lib/opkg

define description_escape
$(subst `,\`,$(subst $$,\$$,$(subst ",\",$(subst \,\\,$(1)))))
endef

# Generates a make statement to return a wildcard for candidate ipkg files
# 1: package name
define gen_package_wildcard
  $(1)$$(if $$(filter -%,$$(ABIV_$(1))),,[^a-z$(if $(CONFIG_USE_APK),,-)])*
endef

# 1: command and initial arguments
# 2: arguments list
# 3: tmp filename
define maybe_use_xargs
  $(if $(word 512,$(2)), \
    $(file >$(3),$(2)) $(XARGS) $(1) < "$(3)"; rm "$(3)", \
    $(1) $(2))
endef

# 1: package name
# 2: candidate ipk files
define remove_ipkg_files
  $(if $(strip $(2)), \
    $(call maybe_use_xargs,$(SCRIPT_DIR)/ipkg-remove $(1),$(2),$(TMP_DIR)/$(1).in))
endef

# 1: package name
# 2: variable name
# 3: variable suffix
# 4: file is a script
define BuildPackVariable
ifdef Package/$(1)/$(2)
  $$(PACK_$(1)) : VAR_$(2)$(3)=$$(Package/$(1)/$(2))
  $(call shexport,Package/$(1)/$(2))
  $(1)_COMMANDS += echo "$$$$$$$$$(call shvar,Package/$(1)/$(2))" > $(2)$(3); $(if $(4),chmod 0755 $(2)$(3);)
endif
endef

PARENL :=(
PARENR :=)

dep_split=$(subst :,$(space),$(1))
dep_rem=$(subst !,,$(subst $(strip $(PARENL)),,$(subst $(strip $(PARENR)),,$(word 1,$(call dep_split,$(1))))))
dep_and=dep_and_res:=$$(and $(subst $(space),$(comma),$(foreach cond,$(subst &&, ,$(1)),$$(CONFIG_$(cond)))))
dep_confvar=$(strip $(foreach cond,$(subst ||, ,$(call dep_rem,$(1))),$(eval $(call dep_and,$(cond)))$(dep_and_res)))
dep_pos=$(if $(call dep_confvar,$(1)),$(call dep_val,$(1)))
dep_neg=$(if $(call dep_confvar,$(1)),,$(call dep_val,$(1)))
dep_if=$(if $(findstring !,$(1)),$(call dep_neg,$(1)),$(call dep_pos,$(1)))
dep_val=$(word 2,$(call dep_split,$(1)))
strip_deps=$(strip $(subst +,,$(filter-out @%,$(1))))
filter_deps=$(foreach dep,$(call strip_deps,$(1)),$(if $(findstring :,$(dep)),$(call dep_if,$(dep)),$(dep)))

define AddDependency
  $$(if $(1),$$(if $(2),$$(foreach pkg,$(1),$$(PACK_$$(pkg))): $$(foreach pkg,$(2),$$(PACK_$$(pkg)))))
endef

define FixupReverseDependencies
  DEPS := $$(filter %:$(1),$$(IDEPEND))
  DEPS := $$(patsubst %:$(1),%,$$(DEPS))
  DEPS := $$(filter $$(DEPS),$$(IPKGS))
  $(call AddDependency,$$(DEPS),$(1))
endef

define FixupDependencies
  DEPS := $$(filter $(1):%,$$(IDEPEND))
  DEPS := $$(patsubst $(1):%,%,$$(DEPS))
  DEPS := $$(filter $$(DEPS),$$(IPKGS))
  $(call AddDependency,$(1),$$(DEPS))
endef

# Format dependencies and extra dependencies
#
# ABI-version EXTRA_DEPENDS so dependencies can be correctly looked up using the
# existing semantics without the ABI specified. This is needed since ABI-
# versioned libraries don't provide `${package_name}=${package_version}`, so
# that same library but with different ABI versions can be installed side by
# side.
#
# Remove duplicate dependencies when EXTRA_DEPENDS specifies a versioned one
# that is already in DEPENDS.
#
# 1: list of dependencies
# 2: list of extra dependencies
define FormatDepends
$(strip
  $(eval _COMMA_SEP := __COMMA_SEP__)
  $(eval _SPACE_SEP := __SPACE_SEP__)
  $(eval _DEPENDS := $(1))
  $(eval _EXTRA_DEPENDS_ABI := )
  $(eval _DEP_ITEMS := $(subst $(_COMMA_SEP),$(space),$(subst $(space),$(_SPACE_SEP),$(subst $(comma),$(_COMMA_SEP),$(2)))))

  $(foreach dep,$(_DEP_ITEMS),
    $(eval _EXTRA_DEP := )
    $(eval _CUR_DEP := $(subst $(_SPACE_SEP),$(space),$(strip $(dep))))
    $(eval _PKG_NAME := $(word 1,$(_CUR_DEP)))
    $(if $(findstring $(paren_left), $(_PKG_NAME)),
      $(error "Unsupported extra dependency format: no space before '(': $(_CUR_DEP)"))
    )
    $(eval _ABI_SUFFIX := $(call GetABISuffix,$(_PKG_NAME)))
    $(eval _PKG_NAME_ABI := $(_PKG_NAME)$(_ABI_SUFFIX))
    $(eval _VERSION_CONSTRAINT := $(word 2,$(_CUR_DEP)))
    $(if $(_VERSION_CONSTRAINT),
      $(eval _EXTRA_DEP := $(_PKG_NAME_ABI) $(_VERSION_CONSTRAINT)),
      $(error "Extra dependencies must have version constraints. $(_PKG_NAME) seems to be unversioned.")
    )
    $(if $(and $(_EXTRA_DEPENDS_ABI),$(_EXTRA_DEP)),
      $(eval _EXTRA_DEPENDS_ABI := $(_EXTRA_DEPENDS_ABI)$(comma)$(_EXTRA_DEP)),
      $(eval _EXTRA_DEPENDS_ABI := $(_EXTRA_DEP))
    )
    $(if $(_DEPENDS),
      $(eval _DEPENDS := $(filter-out $(_PKG_NAME_ABI),$(_DEPENDS)))
    )
  )

  $(eval _DEPENDS := $(call mergelist,$(_DEPENDS)))
  $(_EXTRA_DEPENDS_ABI)$(if $(_DEPENDS),$(comma) $(_DEPENDS))
)
endef

# Format provide and add ABI and version if it's not a virtual provide marked
# with an @.
#
# Same as for the base package name, if ABI version is set, provide both
# unversioned provide and one with ABI version and version.
#
# 1: provide name
# 2: provide version
# 3: (optional) ABI version
define AddProvide
$(strip
  $(if $(filter @%,$(1)),
    $(patsubst @%,%,$(1)),
    $(if $(3),
      $(1) $(1)$(call FormatABISuffix,$(1),$(3))=$(2),
      $(1)=$(2)
    )
  )
)
endef

# Remove virtual provides prefix and self. apk doesn't like it when packages
# specify a redundant provide pointing to self.
#
# 1: package name
# 2: list of provides
define SanitizeProvides
$(filter-out $(1),$(patsubst @%,%,$(2)))
endef

# Format provides both for apk and control
#
# - If ABI version is defined:
#   - package is named `${package_name}${ABI_version}`
#     if a `package_name` ends in a number, the `ABI_version` will be prefixed
#     with a - sign, e.g.: libsqlite3-0
#   - package implicitly provides
#     `${package_name}${ABI_version}=${package_version}`
#     this implies that only one version of a package per ABI can be installed
#     at the same time
#   - additionally provide `${package_name}` so multiple packages can be looked
#     up by its base name
#   - for each `provides`:
#     - provide `${provide}${ABI_version}=${package_version}`
#       this implies that only one version of a provide can be installed at the
#       same time
#     - if a `provide` ends in a number, the `ABI_version` will be prefixed with
#       a - sign, e.g.: provide1-0
#     - additionally provide `${provide}` so multiple packages can be looked up
#       by its base name
#
# - else if ABI version is _not_ defined
#   - package is named `${package_name}`
#   - package implicitly provides `${package_name}=${package_version}`
#     this implies that only one version of a package can be installed at the
#     same time
#   - for each `provides`, provide `${provide}=${package_version}` this implies
#     that only one version of a provide can be installed at the same time
#
# - Both with and without an ABI, if a provide starts with an @, treat it as a
#   virtual provide, that doesn't own the name by not appending version.
#   Multiple packages with the same virtual provides can be installed
#   side-by-side.
#   Each co-installable package keeps its own distinct real name, different
#   from the shared provide name. Without one, a provider is tied to the
#   shared name alone: when a second provider is installed, apk's solver
#   selects the package satisfying more constraints - including that shared
#   name - and replaces the other instead of keeping both installed.
#
# - apk doesn't like it when packages specify a redundant provide pointing to
#   self. Filter it out, but keep virtual self provides, in the form of
#   @(kmod-)?${package_name}-any.
#
# - Packages implicitly add a virtual @${package_name}-any provide in Package,
#   which implies that kmods, which are also packages, will have a virtual
#   @kmod-${package_name}-any provide.
#
# - Aside from the two aforementioned implicit provides, packages are expected
#   to manage their provides themselves.
#
# - A provide is either a name listed in PROVIDES or the package's own
#   name, which is an implicit provide (versioned in apk). When packages
#   from different Makefile sources share a provide, make it a virtual
#   provide (@-prefixed) and set a default using DEFAULT_PROVIDER:=1. If
#   different sources share a versioned (i.e. non-virtual) provide the
#   package with a higher version will be preferred, which results in
#   unintended behavior, because the order might change with package
#   updates. The flag is advisory: without a claim the kconfig resolution
#   head falls through to the default variant, then a provider whose own
#   name is that provide, then package scan order, while apk resolves by
#   provider priority (200 for a claim, else 100 for a default variant,
#   10 for an ABI version, otherwise 0) and then repository index order
#   (from the lexicographical *.apk glob). Set the flag when those
#   fallbacks do not elect the intended provider, or to state the choice
#   explicitly.
#
# - Within one package's variants, DEFAULT_VARIANT:=1 elects the family's
#   default when the variants share a provide (or a provide matching some
#   variant's package real name). It feeds the subdir build fallback and
#   the implicit-conflicts home in that family. Without a mark the build
#   fallback still exists - the first variant in Makefile order - but no
#   implicit conflicts are generated, so declare CONFLICTS explicitly if
#   the variants must not coexist.
#
#   Provider priority alone needs no VARIANT machinery:
#   DEFAULT_PROVIDER confers the top tier without implying a
#   variant family. Where no provider default is set,
#   DEFAULT_VARIANT remains preferred when present. Note
#   DEFAULT_VARIANT has limits: it is meant once per makefile
#   (one default variant across all its subpackages, not one
#   per subpackage), and several flags in one makefile collapse
#   into a single build default, last set wins (today e.g.
#   eapol-test overwrites hostapd-basic-mbedtls).
#   DEFAULT_PROVIDER enables what the variant mechanism cannot
#   express: electing a default across packages, coexisting
#   with each family's own default variant inside a shared
#   provides group, and claiming that group's head for
#   resolution and apk priority. The claim is package-wide:
#   one flag elects the default for every virtual the package
#   provides; the names in the dump are informational only.
#   The implicit-conflicts generator is untouched: it never
#   reads DEFAULT_PROVIDER, so the home stays with the
#   variant_default bearer.
#
#   Example:
#   - wget is provided cross-package by uclient-fetch and the
#     wget variants
#   - wget doesn't have a variant called wget that would provide an
#     implicit @wget-any
#     - add wget to PROVIDES for both wget-ssl and wget-nossl variants so they
#       can't be installed at the same time
#     - add @wget-any to both packages so packages outside of wget can provide
#       it
#     - mark wget-ssl as the default variant using DEFAULT_VARIANT:=1,
#       as the rule above requires: no DEFAULT_PROVIDER claims wget, so
#       it keeps the provides priority for it
#   - uclient-fetch has only one variant
#     - add @wget-any to PROVIDES
#     - mark uclient-fetch as the default provider using DEFAULT_PROVIDER:=1:
#       DEFAULT_VARIANT stays the intra-variant mechanism, and coexistence
#       follows: a future variant family in uclient-fetch's own makefile
#       could hold its own default variant too, so the shared @wget-any
#       group could carry wget-ssl's default variant plus a uclient family
#       default variant, while uclient-fetch still claims default provider
#       for the group - several variant defaults, one provider default
#   - switch wget consumer that don't depend on a specific version like apk to
#     depend on @wget-any
#   - uclient-fetch is the default provider of @wget-any, and wget-ssl of
#     wget
#
# - Alternatives don't affect the packaging.
#
# 1: package name
# 2: package version
# 3: ABI version
# 4: list of provides
define FormatProvides
$(strip \
  $(if $(call FormatABISuffix,$(1),$(3)), \
    $(1) $(foreach provide, \
      $(filter-out $(1),$(4)), \
      $(call AddProvide,$(provide),$(2),$(3)) \
    ), \
    $(foreach provide, \
      $(filter-out $(1),$(4)), \
      $(call AddProvide,$(provide),$(2)) \
    ) \
  ) \
)
endef

# Get apk provider priority
#
# - if a package is marked as a default provider, set it to 200;
#
# - else, if it is marked as a default variant, set it to 100;
#
# - else, if it has an ABI version defined, set it to 10.
#   This enables packages with an ABI version to be installed by their base name
#   instead of a name and an ABI version, e.g.:
#   libfoo3, where 3 is the ABI version can be installed by just libfoo.
#   This affects manual installation only, as the dependency resolution takes
#   care of ABI versions.
#
# - otherwise return nothing, i.e. package will have the default priority 0.
#
# 1: Default provider (DEFAULT_PROVIDER)
# 2: Default variant (DEFAULT_VARIANT)
# 3: ABI version
define GetProviderPriority
$(strip
  $(if $(1),200,
    $(if $(2),100,
      $(if $(3),10)
    )
  )
)
endef

ifneq ($(PKG_NAME),toolchain)
  define CheckDependencies
	@( \
		rm -f $(PKG_INFO_DIR)/$(1).missing; \
		( \
			export \
				READELF=$(TARGET_CROSS)readelf \
				OBJCOPY=$(TARGET_CROSS)objcopy \
				XARGS="$(XARGS)"; \
			$(SCRIPT_DIR)/gen-dependencies.sh "$$(IDIR_$(1))"; \
		) | while read FILE; do \
			grep -qxF "$$$$FILE" $(PKG_INFO_DIR)/$(1).provides || \
				echo "$$$$FILE" >> $(PKG_INFO_DIR)/$(1).missing; \
		done; \
		if [ -f "$(PKG_INFO_DIR)/$(1).missing" ]; then \
			echo "Package $(1) is missing dependencies for the following libraries:" >&2; \
			cat "$(PKG_INFO_DIR)/$(1).missing" >&2; \
			false; \
		fi; \
	)
  endef
endif

_addsep=$(word 1,$(1))$(foreach w,$(wordlist 2,$(words $(1)),$(1)),$(strip $(2) $(w)))
_cleansep=$(subst $(space)$(2)$(space),$(2)$(space),$(1))
mergelist=$(call _cleansep,$(call _addsep,$(1),$(comma)),$(comma))
addfield=$(if $(strip $(2)),$(1): $(2))
_define=define
_endef=endef

ifeq ($(DUMP),)
  define BuildTarget/ipkg
    ABIV_$(1):=$(call FormatABISuffix,$(1),$(ABI_VERSION))
    PDIR_$(1):=$(call FeedPackageDir,$(1))
ifeq ($(CONFIG_USE_APK),)
    PACK_$(1):=$$(PDIR_$(1))/$(1)$$(ABIV_$(1))_$(VERSION)_$(PKGARCH).ipk
else
    PACK_$(1):=$$(PDIR_$(1))/$(1)$$(ABIV_$(1))-$(VERSION).apk
endif
    IDIR_$(1):=$(PKG_BUILD_DIR)/ipkg-$(PKGARCH)/$(1)
    ADIR_$(1):=$(PKG_BUILD_DIR)/apk-$(PKGARCH)/$(1)
    KEEP_$(1):=$(strip $(call Package/$(1)/conffiles))

    APK_SCRIPTS_$(1):=

    ifdef Package/$(1)/preinst
      APK_SCRIPTS_$(1)+=--script "pre-install:$$(ADIR_$(1))/preinst"
    endif
    APK_SCRIPTS_$(1)+=--script "post-install:$$(ADIR_$(1))/post-install"

    ifdef Package/$(1)/preinst
      APK_SCRIPTS_$(1)+=--script "pre-upgrade:$$(ADIR_$(1))/pre-upgrade"
    endif
    APK_SCRIPTS_$(1)+=--script "post-upgrade:$$(ADIR_$(1))/post-upgrade"

    APK_SCRIPTS_$(1)+=--script "pre-deinstall:$$(ADIR_$(1))/pre-deinstall"
    ifdef Package/$(1)/postrm
      APK_SCRIPTS_$(1)+=--script "post-deinstall:$$(ADIR_$(1))/postrm"
    endif

ifneq ($(CONFIG_USE_APK),)
    APK_TAGS_$(1):=
    APK_INFO_$(1):=

    ifneq ($$(ABIV_$(1)),)
      APK_TAGS_$(1)+=openwrt:abiversion=$$(ABIV_$(1))
    endif

    ifneq ($(SECTION),)
      APK_TAGS_$(1)+=openwrt:section=$(SECTION)
    endif

    ifneq ($(PKG_CPE_ID),)
      APK_TAGS_$(1)+=openwrt:cpe=$(PKG_CPE_ID)
    endif
endif

    TARGET_VARIANT:=$$(if $(ALL_VARIANTS),$$(if $$(VARIANT),$$(filter-out *,$$(VARIANT)),$(firstword $(ALL_VARIANTS))))
    ifeq ($(BUILD_VARIANT),$$(if $$(TARGET_VARIANT),$$(TARGET_VARIANT),$(BUILD_VARIANT)))
    do_install=
    ifdef Package/$(1)/install
      do_install=yes
    endif
    ifdef Package/$(1)/install-overlay
      do_install=yes
    endif
    ifdef do_install
      ifneq ($(CONFIG_PACKAGE_$(1))$(DEVELOPER),)
        IPKGS += $(1)
        $(_pkg_target)compile: $$(PACK_$(1)) $(PKG_INFO_DIR)/$(1).provides $(PKG_BUILD_DIR)/.pkgdir/$(1).installed
        prepare-package-install: $$(PACK_$(1))
        compile: $(STAGING_DIR_ROOT)/stamp/.$(1)_installed
      else
        $(if $(CONFIG_PACKAGE_$(1)),$$(info WARNING: skipping $(1) -- package not selected))
      endif

      .PHONY: $(PKG_INSTALL_STAMP).$(1)
      ifeq ($(CONFIG_PACKAGE_$(1)),y)
        compile: $(PKG_INSTALL_STAMP).$(1)
      endif
      $(PKG_INSTALL_STAMP).$(1): prepare-package-install
		echo "$(1)" >> $(PKG_INSTALL_STAMP)
    else
      $(if $(CONFIG_PACKAGE_$(1)),$$(warning WARNING: skipping $(1) -- package has no install section))
    endif
    endif

    DEPENDS:=$(call PKG_FIXUP_DEPENDS,$(1),$(DEPENDS))
    IDEPEND_$(1):=$$(call filter_deps,$$(DEPENDS))
    IDEPEND += $$(patsubst %,$(1):%,$$(IDEPEND_$(1)))
    $(FixupDependencies)
    $(FixupReverseDependencies)

    $(eval $(call BuildPackVariable,$(1),conffiles))
    $(eval $(call BuildPackVariable,$(1),preinst,,1))
    $(eval $(call BuildPackVariable,$(1),postinst,-pkg,1))
    $(eval $(call BuildPackVariable,$(1),prerm,-pkg,1))
    $(eval $(call BuildPackVariable,$(1),postrm,,1))

    $(PKG_BUILD_DIR)/.pkgdir/$(1).installed : export PATH=$$(TARGET_PATH_PKG)
    $(PKG_BUILD_DIR)/.pkgdir/$(1).installed: $(STAMP_BUILT)
	rm -rf $$@ $(PKG_BUILD_DIR)/.pkgdir/$(1)
	mkdir -p $(PKG_BUILD_DIR)/.pkgdir/$(1)
	$(call Package/$(1)/install,$(PKG_BUILD_DIR)/.pkgdir/$(1))
	$(call Package/$(1)/install_lib,$(PKG_BUILD_DIR)/.pkgdir/$(1))
	touch $$@

    $(STAGING_DIR_ROOT)/stamp/.$(1)_installed: $(PKG_BUILD_DIR)/.pkgdir/$(1).installed
	mkdir -p $(STAGING_DIR_ROOT)/stamp
	$(if $(ABI_VERSION),echo '$(ABI_VERSION)' | cmp -s - $(PKG_INFO_DIR)/$(1).version || { \
		mkdir -p $(PKG_INFO_DIR); \
		echo '$(ABI_VERSION)' > $(PKG_INFO_DIR)/$(1).version; \
		$(foreach pkg,$(call SanitizeProvides,$(1),$(PROVIDES)), \
			cp $(PKG_INFO_DIR)/$(1).version $(PKG_INFO_DIR)/$(pkg).version; \
		) \
	} )
	$(call locked,$(CP) $(PKG_BUILD_DIR)/.pkgdir/$(1)/. $(STAGING_DIR_ROOT)/,root-copy)
	touch $$@

    Package/$(1)/DEPENDS := $$(foreach dep,$$(filter-out @%,$$(IDEPEND_$(1))),$$(dep)$$(call GetABISuffix,$$(dep)))
    ifneq ($$(EXTRA_DEPENDS),)
      ifeq ($(CONFIG_USE_APK),)
        Package/$(1)/DEPENDS := $$(call mergelist,$$(Package/$(1)/DEPENDS))
        Package/$(1)/DEPENDS := $$(EXTRA_DEPENDS)$$(if $$(Package/$(1)/DEPENDS),$$(comma) $$(Package/$(1)/DEPENDS))
      else
        Package/$(1)/DEPENDS := $$(call FormatDepends,$$(Package/$(1)/DEPENDS),$$(EXTRA_DEPENDS))
      endif
    else
      Package/$(1)/DEPENDS := $$(call mergelist,$$(Package/$(1)/DEPENDS))
    endif

    ifeq ($(CONFIG_USE_APK),)
      Package/$(1)/PROVIDES := $$(patsubst @%,%,$(PROVIDES))
      Package/$(1)/PROVIDES := $$(filter-out $(1)$$(ABIV_$(1)),$$(Package/$(1)/PROVIDES)$$(if $$(ABIV_$(1)), $(1) $$(foreach provide,$$(Package/$(1)/PROVIDES),$$(provide)$$(ABIV_$(1)))))
    else
      Package/$(1)/PROVIDES := $$(call FormatProvides,$(1),$(VERSION),$(ABI_VERSION),$(PROVIDES))
      Package/$(1)/PRIORITY := $$(call GetProviderPriority,$(DEFAULT_PROVIDER),$(DEFAULT_VARIANT),$(ABI_VERSION))
    endif

$(_define) Package/$(1)/CONTROL
Package: $(1)$$(ABIV_$(1))
Version: $(VERSION)
$$(call addfield,Depends,$$(Package/$(1)/DEPENDS)
)$$(call addfield,Conflicts,$$(call mergelist,$(CONFLICTS))
)$$(call addfield,Provides,$$(call mergelist,$$(Package/$(1)/PROVIDES))
)$$(call addfield,Alternatives,$$(call mergelist,$(ALTERNATIVES))
)$$(call addfield,Source,$(SOURCE)
)$$(call addfield,SourceName,$(PKG_NAME)
)$$(call addfield,License,$(LICENSE)
)$$(call addfield,LicenseFiles,$(LICENSE_FILES)
)$$(call addfield,Section,$(SECTION)
)$$(call addfield,Require-User,$(USERID)
)$$(call addfield,SourceDateEpoch,$$(PKG_SOURCE_DATE_EPOCH)
)$$(call addfield,URL,$(URL)
)$$(if $$(ABIV_$(1)),ABIVersion: $$(ABIV_$(1))
)$(if $(PKG_CPE_ID),CPE-ID: $(PKG_CPE_ID)
)$(if $(filter hold,$(PKG_FLAGS)),Status: unknown hold not-installed
)$(if $(filter essential,$(PKG_FLAGS)),Essential: yes
)$(if $(MAINTAINER),Maintainer: $(MAINTAINER)
)Architecture: $(PKGARCH)
Installed-Size: 0
$(_endef)

    $$(PACK_$(1)) : export CONTROL=$$(Package/$(1)/CONTROL)
    $$(PACK_$(1)) : $(call shexport,Package/$(1)/description)
    $$(PACK_$(1)) : export PATH=$$(TARGET_PATH_PKG)
    $$(PACK_$(1)) : export SOURCE_DATE_EPOCH=$$(PKG_SOURCE_DATE_EPOCH)
    $(PKG_INFO_DIR)/$(1).provides $$(PACK_$(1)): $(STAMP_BUILT) $(INCLUDE_DIR)/package-pack.mk
	rm -rf $$(IDIR_$(1))
ifeq ($$(CONFIG_USE_APK),)
	$$(call remove_ipkg_files,$(1),$$(call opkg_package_files,$(call gen_package_wildcard,$(1))))
else
	$$(call remove_ipkg_files,$(1),$$(call apk_package_files,$(call gen_package_wildcard,$(1))))
endif
	mkdir -p $(PACKAGE_DIR) $$(IDIR_$(1)) $(PKG_INFO_DIR)
	$(call Package/$(1)/install,$$(IDIR_$(1)))
	$(if $(Package/$(1)/install-overlay),mkdir -p $(PACKAGE_DIR) $$(IDIR_$(1))/rootfs-overlay)
	$(call Package/$(1)/install-overlay,$$(IDIR_$(1))/rootfs-overlay)
	-find $$(IDIR_$(1)) -name '.svn' -o -name '.#*' -o -name '*~'| $(XARGS) rm -rf
	@( \
		find $$(IDIR_$(1)) -name lib\*.so\* -or -name \*.ko | awk -F/ '{ print $$$$NF }'; \
		for file in $$(patsubst %,$(PKG_INFO_DIR)/%.provides,$$(IDEPEND_$(1))); do \
			if [ -f "$$$$file" ]; then \
				cat $$$$file; \
			fi; \
		done; $(Package/$(1)/extra_provides) \
	) | sort -u > $(PKG_INFO_DIR)/$(1).provides
	$(if $(PROVIDES),@for pkg in $(call SanitizeProvides,$(1),$(PROVIDES)); do cp $(PKG_INFO_DIR)/$(1).provides $(PKG_INFO_DIR)/$$$$pkg.provides; done)
	$(CheckDependencies)

	$(RSTRIP) $$(IDIR_$(1))

    ifneq ($$(CONFIG_IPK_FILES_CHECKSUMS),)
	mkdir -p $$(IDIR_$(1))/CONTROL
	(cd $$(IDIR_$(1)); \
		( \
			find . -type f \! -path ./CONTROL/\* -exec $(MKHASH) sha256 -n \{\} \; 2> /dev/null | \
			sed 's|\([[:blank:]]\)\./| \1/|' > $$(IDIR_$(1))/CONTROL/files-sha256sum \
		) \
	)
    endif

    ifneq ($$(KEEP_$(1)),)
		@( \
			keepfiles=""; \
			for x in $$(KEEP_$(1)); do \
				[ -f "$$(IDIR_$(1))/$$$$x" ] || keepfiles="$$$${keepfiles:+$$$$keepfiles }$$$$x"; \
			done; \
			[ -z "$$$$keepfiles" ] || { \
				mkdir -p $$(IDIR_$(1))/lib/upgrade/keep.d; \
				for x in $$$$keepfiles; do echo $$$$x >> $$(IDIR_$(1))/lib/upgrade/keep.d/$(1); done; \
			}; \
		)
    endif

	$(INSTALL_DIR) $$(PDIR_$(1))

ifeq ($(CONFIG_USE_APK),)
	mkdir -p $$(IDIR_$(1))/CONTROL
	(cd $$(IDIR_$(1))/CONTROL; \
		( \
			echo "$$$$CONTROL"; \
			printf "Description: "; echo "$$$$$(call shvar,Package/$(1)/description)" | sed -e 's,^[[:space:]]*, ,g'; \
		) > control; \
		chmod 644 control; \
		( \
			echo "#!/bin/sh"; \
			echo "[ \"\$$$${IPKG_NO_SCRIPT}\" = \"1\" ] && exit 0"; \
			echo "[ -s "\$$$${IPKG_INSTROOT}/lib/functions.sh" ] || exit 0"; \
			echo ". \$$$${IPKG_INSTROOT}/lib/functions.sh"; \
			echo "default_postinst \$$$$0 \$$$$@"; \
		) > postinst; \
		( \
			echo "#!/bin/sh"; \
			echo "[ -s "\$$$${IPKG_INSTROOT}/lib/functions.sh" ] || exit 0"; \
			echo ". \$$$${IPKG_INSTROOT}/lib/functions.sh"; \
			echo "default_prerm \$$$$0 \$$$$@"; \
		) > prerm; \
		chmod 0755 postinst prerm; \
		$($(1)_COMMANDS) \
	)

	$(FAKEROOT) $(STAGING_DIR_HOST)/bin/bash $(SCRIPT_DIR)/ipkg-build -m "$(FILE_MODES)" $$(IDIR_$(1)) $$(PDIR_$(1))
else
	mkdir -p $$(ADIR_$(1))/
	mkdir -p $$(IDIR_$(1))/lib/apk/packages/

	(cd $$(ADIR_$(1)); $($(1)_COMMANDS))

	( \
		echo "#!/bin/sh"; \
		echo "[ \"\$$$${IPKG_NO_SCRIPT}\" = \"1\" ] && exit 0"; \
		echo "[ -s "\$$$${IPKG_INSTROOT}/lib/functions.sh" ] || exit 0"; \
		echo ". \$$$${IPKG_INSTROOT}/lib/functions.sh"; \
		echo 'export root="$$$${IPKG_INSTROOT}"'; \
		echo 'export pkgname="$(1)$$(ABIV_$(1))"'; \
		echo "add_group_and_user"; \
		echo "default_postinst"; \
		[ ! -f $$(ADIR_$(1))/postinst-pkg ] || sed '/^\s*#!/d' "$$(ADIR_$(1))/postinst-pkg"; \
	) > $$(ADIR_$(1))/post-install;

    ifdef Package/$(1)/preinst
	( \
		echo "#!/bin/sh"; \
		echo 'export PKG_UPGRADE=1'; \
		[ ! -f $$(ADIR_$(1))/preinst ] || sed '/^\s*#!/d' "$$(ADIR_$(1))/preinst"; \
	) > $$(ADIR_$(1))/pre-upgrade;
    endif

	( \
		echo "#!/bin/sh"; \
		echo 'export PKG_UPGRADE=1'; \
		[ ! -f $$(ADIR_$(1))/post-install ] || sed '/^\s*#!/d' "$$(ADIR_$(1))/post-install"; \
	) > $$(ADIR_$(1))/post-upgrade;

	( \
		echo "#!/bin/sh"; \
		echo "[ -s "\$$$${IPKG_INSTROOT}/lib/functions.sh" ] || exit 0"; \
		echo ". \$$$${IPKG_INSTROOT}/lib/functions.sh"; \
		echo 'export root="$$$${IPKG_INSTROOT}"'; \
		echo 'export pkgname="$(1)$$(ABIV_$(1))"'; \
		echo "default_prerm"; \
		[ ! -f $$(ADIR_$(1))/prerm-pkg ] || sed '/^\s*#!/d' "$$(ADIR_$(1))/prerm-pkg"; \
	) > $$(ADIR_$(1))/pre-deinstall;

	[ ! -f $$(ADIR_$(1))/postrm ] || sed -zi 's/^\s*#!/#!/' "$$(ADIR_$(1))/postrm";

	if [ -n "$(USERID)" ]; then echo $(USERID) > $$(IDIR_$(1))/lib/apk/packages/$(1)$$(ABIV_$(1)).rusers; fi;
	if [ -n "$(ALTERNATIVES)" ]; then echo $(ALTERNATIVES) > $$(IDIR_$(1))/lib/apk/packages/$(1)$$(ABIV_$(1)).alternatives; fi;
	$$(if $$(findstring layer:1,$$(APK_INFO_$(1))),,(cd $$(IDIR_$(1)) && find . -type f,l -printf "/%P\n" | sort > $(TMP_DIR)/$(1).list && mv $(TMP_DIR)/$(1).list $$(IDIR_$(1))/lib/apk/packages/$(1)$$(ABIV_$(1)).list))
	# Move conffiles to IDIR and build conffiles_static with csums
	if [ -f $$(ADIR_$(1))/conffiles ]; then \
		mv -f $$(ADIR_$(1))/conffiles $$(IDIR_$(1))/lib/apk/packages/$(1)$$(ABIV_$(1)).conffiles; \
		for file in $$$$(cat $$(IDIR_$(1))/lib/apk/packages/$(1)$$(ABIV_$(1)).conffiles); do \
			[ -f $$(IDIR_$(1))/$$$$file ] || continue; \
			csum=$$$$($(MKHASH) sha256 $$(IDIR_$(1))/$$$$file); \
			echo $$$$file $$$$csum >> $$(IDIR_$(1))/lib/apk/packages/$(1)$$(ABIV_$(1)).conffiles_static; \
		done; \
	fi

	# Some package (base-files) manually append stuff to conffiles
	# Append stuff from it and delete the CONTROL directory since everything else should be migrated
	if [ -f $$(IDIR_$(1))/CONTROL/conffiles ]; then \
		echo $$$$(IDIR_$(1))/CONTROL/conffiles >> $$(IDIR_$(1))/lib/apk/packages/$(1)$$(ABIV_$(1)).conffiles; \
		for file in $$$$(cat $$(IDIR_$(1))/CONTROL/conffiles); do \
			[ -f $$(IDIR_$(1))/$$$$file ] || continue; \
			csum=$$$$($(MKHASH) sha256 $$(IDIR_$(1))/$$$$file); \
			echo $$$$file $$$$csum >> $$(IDIR_$(1))/lib/apk/packages/$(1)$$(ABIV_$(1)).conffiles_static; \
		done; \
		rm -rf $$(IDIR_$(1))/CONTROL/conffiles; \
	fi

	if [ -z "$$$$(ls -A $$(IDIR_$(1))/CONTROL 2>/dev/null)" ]; then \
		rm -rf $$(IDIR_$(1))/CONTROL; \
	else \
		echo "CONTROL directory $$(IDIR_$(1))/CONTROL is not empty! This is not right and should be checked!" >&2; \
		exit 1; \
	fi

	SOURCE_DATE_EPOCH=0 $(FAKEROOT) $(STAGING_DIR_HOST)/bin/apk mkpkg \
	  --info "name:$(1)$$(ABIV_$(1))" \
	  --info "version:$(VERSION)" \
	  $$(if $$(APK_TAGS_$(1)),--info "tags:$$(APK_TAGS_$(1))") \
	  $$(APK_INFO_$(1)) \
	  --info "description:$$(call description_escape,$$(strip $$(Package/$(1)/description)))" \
	  $(if $(findstring all,$(PKGARCH)),--info "arch:noarch",--info "arch:$(PKGARCH)") \
	  --info "license:$(LICENSE)" \
	  --info "origin:$(SOURCE)" \
	  --info "url:$(URL)" \
	  --info "maintainer:$(MAINTAINER)" \
	  $$(if $$(Package/$(1)/PROVIDES),--info "provides:$$(Package/$(1)/PROVIDES)") \
	  $$(if $$(Package/$(1)/PRIORITY),--info "provider-priority:$$(Package/$(1)/PRIORITY)") \
	  $$(APK_SCRIPTS_$(1)) \
	  --info "depends:$$(foreach depends,$$(subst $$(comma),$$(space),$$(subst $$(space),,$$(subst $$(paren_right),,$$(subst $$(paren_left),,$$(Package/$(1)/DEPENDS))))),$$(depends))" \
	  --files "$$(IDIR_$(1))" \
	  $(if $(CONFIG_SIGN_EACH_PACKAGE),--sign $(BUILD_KEY_APK_SEC),) \
	  --output "$$(PACK_$(1))"
endif

	@[ -f $$(PACK_$(1)) ]

$(BuildTarget/ipkg/disabled)
  endef

  # Packages that are not selected only need the clean rule, which removes
  # packages built before they were deselected. The rest of BuildTarget/ipkg
  # takes about 0.7 ms per package to parse, for more than 1000 kmods.
  define BuildTarget/ipkg/disabled
    $(1)-clean:
ifeq ($(CONFIG_USE_APK),)
	$$(call remove_ipkg_files,$(1),$$(call opkg_package_files,$(call gen_package_wildcard,$(1))))
else
	$$(call remove_ipkg_files,$(1),$$(call apk_package_files,$(call gen_package_wildcard,$(1))))
endif

    clean: $(1)-clean
  endef
endif
