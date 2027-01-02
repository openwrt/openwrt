ARCH:=mips
SUBTARGET:=xrx500
BOARDNAME:=XRX500 / GRX500
FEATURES+=nand ramdisk
# GRX500 kernel hard-disables MIPS16 (cpu_has_mips16=0). Userland built with
# -mips16 traps with SIGBUS, including BusyBox in the initramfs.
DISABLE_MIPS16:=1
CPU_TYPE:=interaptiv

define Target/Description
	Lantiq / Intel XRX500 / GRX500 (e.g. TP-Link Archer AX50 v1)
endef
