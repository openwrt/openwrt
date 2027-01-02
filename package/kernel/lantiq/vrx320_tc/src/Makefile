# Vendor code is far from -Werror clean; keep warnings visible but non-fatal
# until the cleanup pass.
subdir-ccflags-y += -I$(src) -I$(src)/include -DCONFIG_LTQ_PPA_QOS -Wno-error \
	-Wframe-larger-than=2048 -include $(src)/vrx320_compat.h

obj-m += lantiq_vrx320_e1.o

lantiq_vrx320_e1-objs = vrx320_ptm_main.o vrx320_common.o vrx320_ppe_ptm_init.o \
	vrx320_ptm_datapath.o vrx320_api_qos.o vrx320_ptm_qos.o vrx320_drv_wrapper.o

# ATM (ADSL) variant not yet ported: still includes lantiq asm/ifx headers
#obj-m += lantiq_vrx320_a1.o
#lantiq_vrx320_a1-objs = vrx320_atm_main.o vrx320_common.o vrx320_ppe_atm_init.o vrx320_atm_datapath.o
