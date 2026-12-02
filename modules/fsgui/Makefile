# Film Shelf / WB / Colour-creator GUI render test
MODULE_NAME = fsgui
GUI_OBJS = $(BUILD_DIR)/gui_fsg.o $(BUILD_DIR)/gui_fsg_dat.o \
           $(BUILD_DIR)/gui_fsg_ml.o $(BUILD_DIR)/gui_fsg_creator.o \
           $(BUILD_DIR)/gui_fsg_wb.o $(BUILD_DIR)/gui_fs_fuji.o
MODULE_OBJS = $(BUILD_DIR)/fsgui.o $(GUI_OBJS)
MODULE_CFLAGS = -I$(MODULE_DIR)/gui
TOP_DIR = ../..

include $(TOP_DIR)/modules/Makefile

$(BUILD_DIR)/gui_%.o: gui/%.c
	$(CC) $(CFLAGS) $(MODULE_CFLAGS) -c -o $@ $<

.DEFAULT_GOAL := $(BUILD_DIR)/module_complete
