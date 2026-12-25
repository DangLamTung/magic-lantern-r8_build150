# Read-only Open Gate / SensorDriverState probe (writes ML/LOGS/OGPROBE.LOG, no writes to Canon)
MODULE_NAME = ogprobe
MODULE_OBJS = $(BUILD_DIR)/ogprobe.o \
              $(BUILD_DIR)/ogprobe_ram.o \
              $(BUILD_DIR)/ogprobe_crx.o \
              $(BUILD_DIR)/ogprobe_tone.o
TOP_DIR = ../../..

include $(TOP_DIR)/modules/Makefile
.DEFAULT_GOAL := $(BUILD_DIR)/module_complete
