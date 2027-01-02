# Copyright (C) 2010-2011 OpenWrt.org
#
# SPDX-License-Identifier: GPL-2.0-only

define AddDepends/nls
  DEPENDS+= +kmod-nls-base $(foreach cp,$(1),+kmod-nls-$(cp))
endef

define AddDepends/rfkill
  DEPENDS+= +USE_RFKILL:kmod-rfkill $(1)
endef
