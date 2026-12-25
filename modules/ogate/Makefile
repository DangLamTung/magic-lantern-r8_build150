MODULE_NAME = ogate
MODULE_OBJS = $(BUILD_DIR)/ogate.o
ifeq ($(OGATE_DIAG),1)
MODULE_CFLAGS += -DOGATE_DIAG
endif
TOP_DIR = ../..

include $(TOP_DIR)/modules/Makefile
.DEFAULT_GOAL := $(BUILD_DIR)/module_complete
