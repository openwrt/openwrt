# SPDX-License-Identifier: GPL-2.0-only
obj-$(CONFIG_QCOM_PPE_V1) += qcom-ppe-v1.o

qcom-ppe-v1-y := ppe_main.o ppe_table.o ppe_res.o ppe_fields.o ppe_soc.o \
		 ppe_queue.o ppe_edma.o ppe_edma_rx.o ppe_edma_tx.o \
		 ppe_edma_loop.o ppe_acl.o ppe_shape.o ppe_tc.o ppe_in.o ppe_devlink.o \
		 ppe_trap.o ppe_port.o ppe_ethtool.o ppe_l2.o ppe_switchdev.o ppe_lane.o ppe_flow.o \
		 ppe_mroute.o \
		 ppe_qdisc.o ppe_rule.o
qcom-ppe-v1-$(CONFIG_DCB) += ppe_dcb.o
qcom-ppe-v1-$(subst m,y,$(CONFIG_PSAMPLE)) += ppe_sample.o
qcom-ppe-v1-$(CONFIG_QCOM_PPE_V1_KUNIT_TEST) += ppe_model.o ppe_model_acl.o \
		 ppe_model_edma.o ppe_model_l2.o ppe_model_l3.o ppe_model_queue.o \
		 ppe_test.o ppe_test_acl.o ppe_test_codel.o \
		 ppe_test_devlink.o ppe_test_edma.o ppe_test_flow.o ppe_test_hw.o ppe_test_l2.o ppe_test_lane.o \
		 ppe_test_mroute.o ppe_test_net.o \
		 ppe_test_pcs.o ppe_test_port.o ppe_test_probe.o ppe_test_queue.o \
		 ppe_test_qdisc.o ppe_test_rule.o ppe_test_sample.o ppe_test_shape.o \
		 ppe_test_tc.o ppe_test.dtbo.o
ifdef CONFIG_DCB
qcom-ppe-v1-$(CONFIG_QCOM_PPE_V1_KUNIT_TEST) += ppe_test_dcb.o
endif
