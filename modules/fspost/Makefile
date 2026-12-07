# Post-Shot Aspect Crop + Film Grain + Halation (zero-MMU, pure integer se/ engine)
MODULE_NAME = fspost
SE_OBJS = $(BUILD_DIR)/se_se.o $(BUILD_DIR)/se_jpeg_dec.o \
          $(BUILD_DIR)/se_jpeg_enc.o $(BUILD_DIR)/se_look.o \
          $(BUILD_DIR)/se_grade.o $(BUILD_DIR)/se_lut.o \
          $(BUILD_DIR)/se_stock.o $(BUILD_DIR)/se_color.o \
          $(BUILD_DIR)/se_wb.o
MODULE_OBJS = $(BUILD_DIR)/fspost.o $(SE_OBJS)
MODULE_CFLAGS = -Ise -O3 -Wno-error -Wno-unused-function -Wno-unused-parameter -Wno-sign-compare
TOP_DIR = ../..

include $(TOP_DIR)/modules/Makefile

$(BUILD_DIR)/se_%.o: se/%.c
	$(CC) $(CFLAGS) $(MODULE_CFLAGS) -c -o $@ $<

.DEFAULT_GOAL := $(BUILD_DIR)/module_complete
