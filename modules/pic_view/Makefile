# define the module name - make sure the name is max 8 characters
MODULE_NAME = pic_view
MODULE_OBJS = $(BUILD_DIR)/pic_view.o $(BUILD_DIR)/lossless.o
TOP_DIR = ../..

# include modules environment
include $(TOP_DIR)/modules/Makefile
.DEFAULT_GOAL := $(BUILD_DIR)/module_complete

# pic_view calls lossless_decompress_raw() for compressed (lossless) MLV stills.
# That symbol lives in the silent module, so build a private copy of the file -
# exactly like raw_video/mlv_play does on this port.
$(BUILD_DIR)/lossless.o: ../silent/lossless.c
	$(CC) $(CFLAGS) $(CDEPS_FLAGS) -c -o $@ $<
