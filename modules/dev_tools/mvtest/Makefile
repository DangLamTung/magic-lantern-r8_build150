# Movie-mode test hook: sets PROP_LV_MOVIE_SELECT from a .RUN file so the QEMU
# harness can put Canon into Movie mode without a physical switch.
MODULE_NAME = mvtest
MODULE_OBJS = $(BUILD_DIR)/mvtest.o
TOP_DIR = ../../..

include $(TOP_DIR)/modules/Makefile
.DEFAULT_GOAL := $(BUILD_DIR)/module_complete
