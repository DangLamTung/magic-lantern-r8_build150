MODULE_NAME = ogate
MODULE_OBJS = $(BUILD_DIR)/ogate.o \
              $(BUILD_DIR)/ogate_patches_core.o \
              $(BUILD_DIR)/ogate_patches_sensor.o \
              $(BUILD_DIR)/ogate_revert.o \
              $(BUILD_DIR)/ogate_diag.o \
              $(BUILD_DIR)/ogate_menu.o
ifeq ($(OGATE_DIAG),1)
MODULE_CFLAGS += -DOGATE_DIAG
endif
TOP_DIR = ../..

include $(TOP_DIR)/modules/Makefile
.DEFAULT_GOAL := $(BUILD_DIR)/module_complete
