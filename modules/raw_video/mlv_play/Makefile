# define the module name - make sure name is max 8 characters
MODULE_NAME = mlv_play
MODULE_OBJS = $(BUILD_DIR)/mlv_play.o $(BUILD_DIR)/video.bmp.rsc $(BUILD_DIR)/lossless.o
TOP_DIR = ../../..

# include modules environment
include $(TOP_DIR)/modules/Makefile
.DEFAULT_GOAL := $(BUILD_DIR)/module_complete

# mlv_play calls lossless_decompress_raw() when opening a compressed (lossless)
# MLV. On DIGIC X the decode engine has no known ROM entry points yet, so that
# call returns -1 and only uncompressed MLV plays - which is what this port
# records today (raw.output_format = 14-bit uncompressed).
$(BUILD_DIR)/lossless.o: ../../silent/lossless.c
	$(CC) $(CFLAGS) $(CDEPS_FLAGS) -c -o $@ $<

$(BUILD_DIR)/video.bmp.rsc: video.bmp
	$(LD) -r -b binary -o $@ $<
