ARCH:=aarch64
SUBTARGET:=rzg2lx
BOARDNAME:=Renesas RZ
CPU_TYPE:=cortex-a55

define Target/Description
	Build firmware image for Renesas RZ/G2L devices.
	This firmware features a 64 bit kernel.
endef
