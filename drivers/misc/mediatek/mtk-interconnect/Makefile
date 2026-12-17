# SPDX-License-Identifier: GPL-2.0

ccflags-y += -I$(srctree)/..  # w612: workspace-root relative trace re-include
CFLAGS_core.o				:= -I$(srctree)/$(src)
mtk-icc-core-objs			:= core.o

obj-$(CONFIG_INTERCONNECT_MTK_EXTENSION)	+= mtk-icc-core.o
