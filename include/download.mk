# SPDX-License-Identifier: GPL-2.0-only
#
# Copyright (C) 2006-2012 OpenWrt.org
# Copyright (C) 2016 LEDE project

PROJECT_GIT = https://git.openwrt.org

OPENWRT_GIT = $(PROJECT_GIT)
LEDE_GIT = $(PROJECT_GIT)

ifdef PKG_SOURCE_VERSION
  ifndef PKG_VERSION
    PKG_VERSION := $(if $(PKG_SOURCE_DATE),$(subst -,.,$(PKG_SOURCE_DATE)),0)~$(call version_abbrev,$(PKG_SOURCE_VERSION))
  endif
  PKG_SOURCE_SUBDIR ?= $(PKG_NAME)-$(PKG_VERSION)
  PKG_SOURCE ?= $(PKG_SOURCE_SUBDIR).tar.zst
endif

DOWNLOAD_RDEP=$(STAMP_PREPARED) $(HOST_STAMP_PREPARED)

# Export options for download.pl
export DOWNLOAD_CHECK_CERTIFICATE:=$(CONFIG_DOWNLOAD_CHECK_CERTIFICATE)
export DOWNLOAD_TOOL_CUSTOM:=$(CONFIG_DOWNLOAD_TOOL_CUSTOM)

define dl_method_git
$(if $(filter https://github.com/% git://github.com/%,$(1)),github_archive,git)
endef

# Try to guess the download method from the URL
define dl_method
$(strip \
  $(if $(filter git,$(2)),$(call dl_method_git,$(1),$(2)),
    $(if $(2),$(2), \
      $(if $(filter @OPENWRT @APACHE/% @DEBIAN/% @GITHUB/% @GNOME/% @GNU/% @KERNEL/% @SF/% @SAVANNAH/% ftp://% http://% https://% file://%,$(1)),default, \
        $(if $(filter git://%,$(1)),$(call dl_method_git,$(1),$(2)), \
          $(if $(filter svn://%,$(1)),svn, \
            $(if $(filter hg://%,$(1)),hg, \
              $(if $(filter sftp://%,$(1)),bzr, \
                unknown \
              ) \
            ) \
          ) \
        ) \
      ) \
    ) \
  ) \
)
endef

# code for creating tarballs from svn/git/bzr/hg/darcs checkouts - useful for mirror support
dl_pack/bz2=bzip2 -c > $(1)
dl_pack/gz=gzip -nc > $(1)
dl_pack/xz=xz -zc -7e > $(1)
dl_pack/zst=zstd -T0 --ultra -20 -c > $(1)
dl_pack/unknown=$(error ERROR: Unknown pack format for file $(1))
define dl_pack
	$(if $(dl_pack/$(call ext,$(1))),$(dl_pack/$(call ext,$(1))),$(dl_pack/unknown))
endef
define dl_tar_pack
	$(TAR) --numeric-owner --owner=0 --group=0 --mode=a-s --sort=name \
		$$$${TAR_TIMESTAMP:+--mtime="$$$$TAR_TIMESTAMP"} -c $(2) | $(call dl_pack,$(1))
endef

gen_sha256sum = $(shell $(MKHASH) sha256 $(DL_DIR)/$(1))

# $(1): file name, $(2): expected hash
# Same as gen_sha256sum, but a file that matched the expected hash is only
# hashed again after it changed. Large archives are otherwise hashed on
# every parse of every Makefile that uses them.
DL_VERIFIED_DIR:=$(TMP_DIR)/dl-verified
define gen_sha256sum_cached
$(shell \
	stat_cmd="$(STAGING_DIR_HOST)/bin/stat"; \
	[ -x "$$stat_cmd" ] || stat_cmd=stat; \
	meta="$$("$$stat_cmd" -c '%i %s %Y %Z' $(DL_DIR)/$(1) 2>/dev/null)"; \
	id="$(2) $$meta"; \
	stamp="$(DL_VERIFIED_DIR)/$(1)"; \
	if [ -n "$(2)" ] && [ -n "$$meta" ] && [ "$$(cat "$$stamp" 2>/dev/null)" = "$$id" ]; then \
		echo "$(2)"; \
	else \
		hash="$$($(MKHASH) sha256 $(DL_DIR)/$(1))"; \
		[ "$$hash" != "$(2)" ] || [ -z "$$meta" ] || \
			{ mkdir -p $(DL_VERIFIED_DIR); echo "$$id" > "$$stamp"; }; \
		echo "$$hash"; \
	fi)
endef

# Used in Build/CoreTargets and HostBuild/Core as an integrity check for
# downloaded files.  It will add a FORCE rule if the sha256 hash does not
# match, so that the download can be more thoroughly handled by download.pl.
define check_download_integrity
  expected_hash:=$(strip $(if $(filter-out x,$(HASH)),$(HASH),$(MIRROR_HASH)))
  $$(if $$(and $(FILE),$$(wildcard $(DL_DIR)/$(FILE)), \
	       $$(filter undefined,$$(flavor DownloadChecked/$(FILE)))), \
    $$(eval DownloadChecked/$(FILE):=1) \
    $$(if $$(filter-out $$(call gen_sha256sum_cached,$(FILE),$$(expected_hash)),$$(expected_hash)), \
      $(DL_DIR)/$(FILE): FORCE) \
  )
endef

ifdef CHECK
check_escape=$(subst ','\'',$(1))
#')

# $(1): suffix of the F_, C_ variables, e.g. hash_deprecated, hash_mismatch, etc.
# $(2): filename
# $(3): expected hash value
# $(4): var name of the the form: {PKG_,Download/<name>:}{,MIRROR_}{HASH,MIRROR_HASH}
check_warn_nofix = $(info $(shell printf "$(_R)WARNING: %s$(_N)" '$(call check_escape,$(call C_$(1),$(2),$(3),$(4)))'))
ifndef FIXUP
  check_warn = $(check_warn_nofix)
else
  check_warn = $(if $(filter-out undefined,$(origin F_$(1))),$(filter ,$(shell $(call F_$(1),$(2),$(3),$(4)) >&2)),$(check_warn_nofix))
endif

ifdef FIXUP
F_hash_deprecated = $(SCRIPT_DIR)/fixup-makefile.pl $(CURDIR)/Makefile fix-hash $(3) $(call gen_sha256sum,$(1)) $(2)
F_hash_mismatch = $(F_hash_deprecated)
F_hash_missing = $(SCRIPT_DIR)/fixup-makefile.pl $(CURDIR)/Makefile add-hash $(3) $(call gen_sha256sum,$(1))
endif

# $(1): filename
# $(2): expected hash value
# $(3): var name of the the form: {PKG_,Download/<name>:}{,MIRROR_}{HASH,MIRROR_HASH}
C_download_missing = $(1) is missing, please run make download before re-running this check
C_hash_mismatch = $(3) does not match $(1) hash $(call gen_sha256sum,$(1))
C_hash_deprecated = $(3) uses deprecated hash, set to $(call gen_sha256sum,$(1))
C_hash_missing = $(3) is missing, set to $(call gen_sha256sum,$(1))

# $(1): filename
# $(2): expected hash value
# $(3): var name of the the form: {PKG_,Download/<name>:}{,MIRROR_}{HASH,MIRROR_HASH}
check_hash = \
  $(if $(wildcard $(DL_DIR)/$(1)), \
    $(if $(filter-out x,$(2)), \
      $(if $(filter 64,$(shell printf '%s' '$(2)' | wc -c)), \
        $(if $(filter $(2),$(call gen_sha256sum,$(1))),, \
          $(call check_warn,hash_mismatch,$(1),$(2),$(3)) \
        ), \
        $(call check_warn,hash_deprecated,$(1),$(2),$(3)), \
      ), \
      $(call check_warn,hash_missing,$(1),$(2),$(3)) \
    ), \
    $(call check_warn,download_missing,$(1),$(2),$(3)) \
  )

ifdef FIXUP
F_md5_deprecated = $(SCRIPT_DIR)/fixup-makefile.pl $(CURDIR)/Makefile rename-var $(2) $(3)
endif

C_md5_deprecated = Use of $(2) is deprecated, switch to $(3)

check_md5 = \
  $(if $(filter-out x,$(1)), \
    $(call check_warn,md5_deprecated,$(1),$(2),$(3)) \
  )

hash_var = $(if $(filter-out x,$(1)),MD5SUM,HASH)
endif

define DownloadMethod/unknown
	echo "ERROR: No download method available"; false
endef

define DownloadMethod/default
	$(SCRIPT_DIR)/download.pl "$(DL_DIR)" "$(FILE)" "$(HASH)" "$(URL_FILE)" $(foreach url,$(URL),"$(url)") \
	$(if $(filter check,$(1)), \
		$(call check_hash,$(FILE),$(HASH),$(2)$(call hash_var,$(MD5SUM))) \
		$(call check_md5,$(MD5SUM),$(2)MD5SUM,$(2)HASH) \
	)
endef

# Vendor tarballs: download a pre-generated vendor tarball from the OpenWrt
# mirror ($(URL) = @OPENWRT), or generate it from the upstream source when the
# mirror does not have it.
#
# PKG_HASH          sha256 of the vendor tarball (FILE)
# PKG_VENDOR_HASH   sha256 of the upstream source (VENDOR_FILE)
# PKG_VENDOR_FILE   upstream source filename
# PKG_VENDOR_URL    upstream source URL, the directory VENDOR_FILE is in
# PKG_VENDOR_SUBDIR subdirectory of the source containing Cargo.toml, optional
# PKG_VENDOR_NPM_DIRS directories of the source with a package-lock.json,
#                   optional; each gets a node_modules directory
# PKG_VENDOR_PIO_ENVS PlatformIO environments of the source, optional; the
#                   source gets their platforms, tools and libraries
#
# The top directory of the vendor tarball is the one PKG_BUILD_DIR unpacks to.
# The patches in the directory vendor-patches of the package change the
# upstream source before the vendor step, for a lock file that is wrong.
#
# $(1): "check"
# $(2): "PKG_" if <name> as in Download/<name> is "default", otherwise "Download/<name>:"
# $(3): mode and arguments of scripts/gen-cargo-vendor-tarball.sh
define vendor_generate
	$(SCRIPT_DIR)/download.pl "$(DL_DIR)" "$(FILE)" "$(HASH)" "$(URL_FILE)" \
		$(foreach url,$(URL),"$(url)") || \
	( \
		$(SCRIPT_DIR)/download.pl "$(DL_DIR)" "$(VENDOR_FILE)" "$(VENDOR_HASH)" "" \
			$(foreach url,$(VENDOR_URL),"$(url)") && \
		RUST_CARGO_URL="$(RUST_CARGO_URL)" RUST_CARGO_HASH="$(RUST_CARGO_HASH)" \
		GO_VENDOR_GO="$(GO_VENDOR_GO)" NPM_VENDOR_NPM="$(NPM_VENDOR_NPM)" \
		PIO_VENDOR_PYTHON="$(PIO_VENDOR_PYTHON)" \
			$(SCRIPT_DIR)/gen-cargo-vendor-tarball.sh $(3) \
			--cached-source "$(DL_DIR)/$(VENDOR_FILE)" \
			--output "$(DL_DIR)/$(FILE)" \
			--hash "$(HASH)" \
			$(if $(VENDOR_TOPDIR),--top-dir "$(VENDOR_TOPDIR)") \
			$(if $(VENDOR_SUBDIR),--subdir "$(VENDOR_SUBDIR)") \
			$(if $(VENDOR_NPM_DIRS),--npm-dirs "$(VENDOR_NPM_DIRS)") \
			$(if $(VENDOR_PIO_ENVS),--pio-envs "$(VENDOR_PIO_ENVS)") \
			$(if $(wildcard ./vendor-patches),--patch-dir "$(CURDIR)/vendor-patches") \
			--quiet \
	) \
	$(if $(filter check,$(1)), \
		$(call check_hash,$(VENDOR_FILE),$(VENDOR_HASH),$(2)VENDOR_HASH) \
		$(call check_hash,$(FILE),$(HASH),$(2)$(call hash_var,$(MD5SUM))) \
		$(call check_md5,$(MD5SUM),$(2)MD5SUM,$(2)HASH) \
	)
endef

# DownloadMethod/cargo-vendor-crate: vendor tarball of a .crate file.
#
# PKG_VENDOR_FILE defaults to $(PKG_NAME)-$(PKG_VERSION).crate
# PKG_VENDOR_URL  defaults to the crates.io download URL
define DownloadMethod/cargo-vendor-crate
	$(call vendor_generate,$(1),$(2),crate "$(PKG_NAME)" "$(PKG_VERSION)")
endef

# DownloadMethod/cargo-vendor-github: vendor tarball of a GitHub tag archive.
#
# PKG_VENDOR_REPO GitHub repository, owner/name
# PKG_VENDOR_TAG  git tag of the release
# PKG_VENDOR_FILE defaults to $(PKG_NAME)-$(PKG_VERSION).tar.gz
# PKG_VENDOR_URL  defaults to the codeload URL of the tag
define DownloadMethod/cargo-vendor-github
	$(call vendor_generate,$(1),$(2), \
		github "$(VENDOR_REPO)" "$(VENDOR_TAG)" "$(PKG_NAME)" "$(PKG_VERSION)")
endef

# DownloadMethod/cargo-vendor-archive: vendor tarball of any source archive
# that tar unpacks, with a single top directory. PKG_VENDOR_FILE and
# PKG_VENDOR_URL are required.
define DownloadMethod/cargo-vendor-archive
	$(call vendor_generate,$(1),$(2),archive "$(PKG_NAME)" "$(PKG_VERSION)")
endef

# DownloadMethod/meson-vendor-wraps: as cargo-vendor-archive, with the files
# of the meson [wrap-file] wraps in PKG_VENDOR_WRAPS (names in subprojects/
# without .wrap, globs allowed) in subprojects/packagecache in place of a
# vendor directory.
define DownloadMethod/meson-vendor-wraps
	$(call vendor_generate,$(1),$(2), \
		meson-wraps "$(PKG_NAME)" "$(PKG_VERSION)" --wraps "$(VENDOR_WRAPS)")
endef

# DownloadMethod/go-vendor-github: as cargo-vendor-github, with the modules
# of go.mod in a vendor directory, from "go mod vendor". PKG_VENDOR_SUBDIR is
# the directory of go.mod. GO_VENDOR_GO is the Go command; the Go support of
# the packages feed sets it.
define DownloadMethod/go-vendor-github
	$(call vendor_generate,$(1),$(2), \
		go-github "$(VENDOR_REPO)" "$(VENDOR_TAG)" "$(PKG_NAME)" "$(PKG_VERSION)")
endef

# DownloadMethod/go-vendor-archive: as go-vendor-github, for any source
# archive. PKG_VENDOR_FILE and PKG_VENDOR_URL are required.
define DownloadMethod/go-vendor-archive
	$(call vendor_generate,$(1),$(2),go-archive "$(PKG_NAME)" "$(PKG_VERSION)")
endef

# DownloadMethod/npm-vendor-github: as cargo-vendor-github, with only the
# node_modules directories of PKG_VENDOR_NPM_DIRS. NPM_VENDOR_NPM is the npm
# command; the Node.js support of the packages feed sets it.
define DownloadMethod/npm-vendor-github
	$(call vendor_generate,$(1),$(2), \
		npm-github "$(VENDOR_REPO)" "$(VENDOR_TAG)" "$(PKG_NAME)" "$(PKG_VERSION)")
endef

# DownloadMethod/npm-vendor-archive: as npm-vendor-github, for any source
# archive. PKG_VENDOR_FILE and PKG_VENDOR_URL are required.
define DownloadMethod/npm-vendor-archive
	$(call vendor_generate,$(1),$(2),npm-archive "$(PKG_NAME)" "$(PKG_VERSION)")
endef

# DownloadMethod/pio-vendor-github: as npm-vendor-github, with only the
# PlatformIO packages of PKG_VENDOR_PIO_ENVS. PIO_VENDOR_PYTHON is a Python
# command with the platformio module, which the package sets.
define DownloadMethod/pio-vendor-github
	$(call vendor_generate,$(1),$(2), \
		pio-github "$(VENDOR_REPO)" "$(VENDOR_TAG)" "$(PKG_NAME)" "$(PKG_VERSION)")
endef

# DownloadMethod/pio-vendor-archive: as pio-vendor-github, for any source
# archive. PKG_VENDOR_FILE and PKG_VENDOR_URL are required.
define DownloadMethod/pio-vendor-archive
	$(call vendor_generate,$(1),$(2),pio-archive "$(PKG_NAME)" "$(PKG_VERSION)")
endef

Validate/cargo-vendor-archive=VENDOR_FILE VENDOR_URL
Validate/go-vendor-archive=VENDOR_FILE VENDOR_URL
Validate/npm-vendor-github=VENDOR_NPM_DIRS
Validate/npm-vendor-archive=VENDOR_FILE VENDOR_URL VENDOR_NPM_DIRS
Validate/pio-vendor-github=VENDOR_PIO_ENVS
Validate/pio-vendor-archive=VENDOR_FILE VENDOR_URL VENDOR_PIO_ENVS
Validate/meson-vendor-wraps=VENDOR_FILE VENDOR_URL VENDOR_WRAPS

# $(1): "check"
# $(2): "PKG_" if <name> as in Download/<name> is "default", otherwise "Download/<name>:"
# $(3): shell command sequence to do the download
define wrap_mirror
$(if $(if $(MIRROR), \
	$(filter-out x,$(MIRROR_HASH))),$(SCRIPT_DIR)/download.pl "$(DL_DIR)" "$(FILE)" "$(MIRROR_HASH)" "" || \
		( $(3) ) \
		$(if $(filter-out x,$(MIRROR_HASH)), && ( \
			file_hash="$$$$($(MKHASH) sha256 "$(DL_DIR)/$(FILE)")"; \
			[ "$$$$file_hash" = "$(MIRROR_HASH)" ] || [ "$(MIRROR_HASH)" = "skip" ] || { \
				echo "Hash mismatch for file $(FILE): expected $(MIRROR_HASH), got $$$$file_hash"; \
				false; \
			}; \
		)), \
	$(3)) \
$(if $(filter check,$(1)), \
	$(call check_hash,$(FILE),$(MIRROR_HASH),$(2)MIRROR_$(call hash_var,$(MIRROR_MD5SUM))) \
	$(call check_md5,$(MIRROR_MD5SUM),$(2)MIRROR_MD5SUM,$(2)MIRROR_HASH) \
)
endef

define DownloadMethod/svn
	$(call wrap_mirror,$(1),$(2), \
		echo "Checking out files from the svn repository..."; \
		mkdir -p $(TMP_DIR)/dl && \
		cd $(TMP_DIR)/dl && \
		rm -rf $(SUBDIR) && \
		[ \! -d $(SUBDIR) ] && \
		( svn help export | grep -q trust-server-cert && \
		svn export --non-interactive --trust-server-cert -r$(SOURCE_VERSION) $(URL) $(SUBDIR) || \
		svn export --non-interactive -r$(SOURCE_VERSION) $(URL) $(SUBDIR) ) && \
		echo "Packing checkout..." && \
		export TAR_TIMESTAMP="`svn info -r$(SOURCE_VERSION) --show-item last-changed-date $(URL)`" && \
		$(call dl_tar_pack,$(TMP_DIR)/dl/$(FILE),$(SUBDIR)) && \
		mv $(TMP_DIR)/dl/$(FILE) $(DL_DIR)/ && \
		rm -rf $(SUBDIR); \
	)
endef

define DownloadMethod/git
	$(call wrap_mirror,$(1),$(2), \
		$(call DownloadMethod/rawgit) \
	)
endef

define DownloadMethod/github_archive
	$(call wrap_mirror,$(1),$(2), \
		$(SCRIPT_DIR)/dl_github_archive.py \
			--dl-dir="$(DL_DIR)" \
			--url="$(URL)" \
			--version="$(SOURCE_VERSION)" \
			--subdir="$(SUBDIR)" \
			--source="$(FILE)" \
			--hash="$(MIRROR_HASH)" \
			--submodules $(SUBMODULES) \
		|| ( $(call DownloadMethod/rawgit) ); \
	)
endef

# Only intends to be called as a submethod from other DownloadMethod
#
# We first clone, checkout and then we generate a tar using the
# git archive command to apply any rules of .gitattributes
# To keep consistency with github generated tar archive, we default
# the short hash to 8 (default is 7). (for git log related usage)
define DownloadMethod/rawgit
	echo "Checking out files from the git repository..."; \
	mkdir -p $(TMP_DIR)/dl && \
	cd $(TMP_DIR)/dl && \
	rm -rf $(SUBDIR) && \
	[ \! -d $(SUBDIR) ] && \
	git clone $(OPTS) $(URL) $(SUBDIR) && \
	(cd $(SUBDIR) && git checkout $(SOURCE_VERSION)) && \
	export TAR_TIMESTAMP=`cd $(SUBDIR) && git log -1 --no-show-signature --format='@%ct'` && \
	echo "Generating formal git archive (apply .gitattributes rules)" && \
	(cd $(SUBDIR) && git config core.abbrev 8 && \
	git archive --format=tar HEAD --output=../$(SUBDIR).tar.git) && \
	$(if $(filter skip,$(SUBMODULES)),true, \
		$(TAR) --numeric-owner --owner=0 --group=0 --ignore-failed-read -C $(SUBDIR) -f $(SUBDIR).tar.git -r .git .gitmodules 2>/dev/null \
	) && \
	rm -rf $(SUBDIR) && mkdir $(SUBDIR) && \
	$(TAR) -C $(SUBDIR) -xf $(SUBDIR).tar.git && \
	(cd $(SUBDIR) && $(if $(filter skip,$(SUBMODULES)),true,git submodule update --init --recursive -- $(SUBMODULES) && \
	rm -rf .git .gitmodules)) && \
	echo "Packing checkout..." && \
	$(call dl_tar_pack,$(TMP_DIR)/dl/$(FILE),$(SUBDIR)) && \
	mv $(TMP_DIR)/dl/$(FILE) $(DL_DIR)/ && \
	rm -rf $(SUBDIR);
endef

define DownloadMethod/bzr
	$(call wrap_mirror,$(1),$(2), \
		echo "Checking out files from the bzr repository..."; \
		mkdir -p $(TMP_DIR)/dl && \
		cd $(TMP_DIR)/dl && \
		rm -rf $(SUBDIR) && \
		[ \! -d $(SUBDIR) ] && \
		bzr export --per-file-timestamps -r$(SOURCE_VERSION) $(SUBDIR) $(URL) && \
		echo "Packing checkout..." && \
		export TAR_TIMESTAMP="" && \
		$(call dl_tar_pack,$(TMP_DIR)/dl/$(FILE),$(SUBDIR)) && \
		mv $(TMP_DIR)/dl/$(FILE) $(DL_DIR)/ && \
		rm -rf $(SUBDIR); \
	)
endef

define DownloadMethod/hg
	$(call wrap_mirror,$(1),$(2), \
		echo "Checking out files from the hg repository..."; \
		mkdir -p $(TMP_DIR)/dl && \
		cd $(TMP_DIR)/dl && \
		rm -rf $(SUBDIR) && \
		[ \! -d $(SUBDIR) ] && \
		hg clone -r $(SOURCE_VERSION) $(URL) $(SUBDIR) && \
		export TAR_TIMESTAMP=`cd $(SUBDIR) && hg log --template '@{date}' -l 1` && \
		find $(SUBDIR) -name .hg | xargs rm -rf && \
		echo "Packing checkout..." && \
		$(call dl_tar_pack,$(TMP_DIR)/dl/$(FILE),$(SUBDIR)) && \
		mv $(TMP_DIR)/dl/$(FILE) $(DL_DIR)/ && \
		rm -rf $(SUBDIR); \
	)
endef

define DownloadMethod/darcs
	$(call wrap_mirror, $(1), $(2), \
		echo "Checking out files from the darcs repository..."; \
		mkdir -p $(TMP_DIR)/dl && \
		cd $(TMP_DIR)/dl && \
		rm -rf $(SUBDIR) && \
		[ \! -d $(SUBDIR) ] && \
		darcs get -t $(SOURCE_VERSION) $(URL) $(SUBDIR) && \
		export TAR_TIMESTAMP=`cd $(SUBDIR) && LC_ALL=C darcs log --last 1 | sed -ne 's!^Date: \+!!p'` && \
		find $(SUBDIR) -name _darcs | xargs rm -rf && \
		echo "Packing checkout..." && \
		$(call dl_tar_pack,$(TMP_DIR)/dl/$(FILE),$(SUBDIR)) && \
		mv $(TMP_DIR)/dl/$(FILE) $(DL_DIR)/ && \
		rm -rf $(SUBDIR); \
	)
endef

Validate/svn=SOURCE_VERSION SUBDIR
Validate/git=SOURCE_VERSION SUBDIR
Validate/bzr=SOURCE_VERSION SUBDIR
Validate/hg=SOURCE_VERSION SUBDIR
Validate/darcs=SOURCE_VERSION SUBDIR

define Download/Defaults
  URL:=
  FILE:=
  URL_FILE:=
  PROTO:=
  HASH=$$(MD5SUM)
  MD5SUM:=x
  SUBDIR:=
  MIRROR:=1
  MIRROR_HASH=$$(MIRROR_MD5SUM)
  MIRROR_MD5SUM:=x
  SOURCE_VERSION:=
  OPTS:=
  SUBMODULES:=
  VENDOR_FILE:=
  VENDOR_HASH:=x
  VENDOR_URL:=
  VENDOR_SUBDIR:=
  VENDOR_NPM_DIRS:=
  VENDOR_PIO_ENVS:=
  VENDOR_REPO:=
  VENDOR_TAG:=
  VENDOR_TOPDIR:=
  VENDOR_WRAPS:=
endef

define Download/default
  FILE:=$(PKG_SOURCE)
  URL:=$(PKG_SOURCE_URL)
  URL_FILE:=$(PKG_SOURCE_URL_FILE)
  SUBDIR:=$(PKG_SOURCE_SUBDIR)
  PROTO:=$(PKG_SOURCE_PROTO)
  SUBMODULES:=$(PKG_SOURCE_SUBMODULES)
  $(if $(PKG_SOURCE_MIRROR),MIRROR:=$(filter 1,$(PKG_MIRROR)))
  $(if $(PKG_MIRROR_MD5SUM),MIRROR_MD5SUM:=$(PKG_MIRROR_MD5SUM))
  $(if $(PKG_MIRROR_HASH),MIRROR_HASH:=$(PKG_MIRROR_HASH))
  SOURCE_VERSION:=$(PKG_SOURCE_VERSION)
  $(if $(PKG_MD5SUM),MD5SUM:=$(PKG_MD5SUM))
  $(if $(PKG_HASH),HASH:=$(PKG_HASH))
  $(if $(PKG_VENDOR_HASH),VENDOR_HASH:=$(PKG_VENDOR_HASH))
  $(if $(PKG_VENDOR_FILE),VENDOR_FILE:=$(PKG_VENDOR_FILE), \
    $(if $(filter cargo-vendor-crate,$(PKG_SOURCE_PROTO)),VENDOR_FILE:=$(PKG_NAME)-$(PKG_VERSION).crate, \
    $(if $(filter %-vendor-github,$(PKG_SOURCE_PROTO)),VENDOR_FILE:=$(PKG_NAME)-$(PKG_VERSION).tar.gz)))
  $(if $(PKG_VENDOR_URL),VENDOR_URL:=$(PKG_VENDOR_URL), \
    $(if $(filter cargo-vendor-crate,$(PKG_SOURCE_PROTO)), \
      VENDOR_URL:=https://static.crates.io/crates/$(PKG_NAME), \
    $(if $(filter %-vendor-github,$(PKG_SOURCE_PROTO)), \
      VENDOR_URL:=https://codeload.github.com/$(PKG_VENDOR_REPO)/tar.gz/$(PKG_VENDOR_TAG)?)))
  $(if $(PKG_VENDOR_SUBDIR),VENDOR_SUBDIR:=$(PKG_VENDOR_SUBDIR))
  $(if $(PKG_VENDOR_NPM_DIRS),VENDOR_NPM_DIRS:=$(PKG_VENDOR_NPM_DIRS))
  $(if $(PKG_VENDOR_PIO_ENVS),VENDOR_PIO_ENVS:=$(PKG_VENDOR_PIO_ENVS))
  $(if $(PKG_VENDOR_REPO),VENDOR_REPO:=$(PKG_VENDOR_REPO))
  $(if $(PKG_VENDOR_TAG),VENDOR_TAG:=$(PKG_VENDOR_TAG))
  $(if $(PKG_VENDOR_WRAPS),VENDOR_WRAPS:=$(PKG_VENDOR_WRAPS))
  VENDOR_TOPDIR:=$(notdir $(or $(PKG_BUILD_DIR),$(HOST_BUILD_DIR)))
endef

define Download
  $(eval $(Download/Defaults))
  $(eval $(Download/$(1)))
  $(foreach FIELD,URL FILE $(Validate/$(call dl_method,$(URL),$(PROTO))),
    ifeq ($($(FIELD)),)
      $$(error Download/$(1) is missing the $(FIELD) field.)
    endif
  )

  $(foreach dep,$(DOWNLOAD_RDEP),
    $(dep): $(DL_DIR)/$(FILE)
  )
  download: $(DL_DIR)/$(FILE)

  $(DL_DIR)/$(FILE):
	mkdir -p $(DL_DIR)
	$(call locked, \
		$(if $(DownloadMethod/$(call dl_method,$(URL),$(PROTO))), \
			$(call DownloadMethod/$(call dl_method,$(URL),$(PROTO)),check,$(if $(filter default,$(1)),PKG_,Download/$(1):)), \
			$(DownloadMethod/unknown) \
		),\
		$(FILE))

endef
