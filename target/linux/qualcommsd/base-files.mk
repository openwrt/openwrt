# SPDX-License-Identifier: GPL-2.0-only

# mount points of lib/preinit/79_mount_firmware
define Package/base-files/install-target
	$(INSTALL_DIR) $(1)/lib/firmware/modem $(1)/lib/firmware/persist
endef
