# .cube LUTs and Lightroom presets, applied through the module fsgui
MODULE_NAME = looks
MODULE_OBJS = $(BUILD_DIR)/looks.o $(BUILD_DIR)/look_cube.o $(BUILD_DIR)/look_xmp.o
TOP_DIR = ../..

include $(TOP_DIR)/modules/Makefile

# -ffast-math turns x*x*x*... into __powisf2, which the R8 symbol table does not have.
$(BUILD_DIR)/look_xmp.o: CFLAGS += -fno-fast-math

.DEFAULT_GOAL := $(BUILD_DIR)/module_complete
