# Reads the time QR code of GoPro Labs and sets the clock and time code (EOS R8 1.5.0)
MODULE_NAME = qrsync
MODULE_OBJS = $(BUILD_DIR)/qrsync.o $(BUILD_DIR)/qr_time.o $(BUILD_DIR)/qr_luma.o $(BUILD_DIR)/qr_offset.o \
              $(BUILD_DIR)/quirc.o $(BUILD_DIR)/decode.o $(BUILD_DIR)/identify.o $(BUILD_DIR)/version_db.o
TOP_DIR = ../..

include $(TOP_DIR)/modules/Makefile

$(BUILD_DIR)/%.o: quirc/%.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -Wno-error -DNDEBUG -fstack-usage -Wno-sign-compare -Wno-type-limits -Wno-double-promotion -include qr_port.h -DQUIRC_FLOAT_TYPE=float -DQUIRC_USE_TGMATH $(CDEPS_FLAGS) -c -o $@ $<

.DEFAULT_GOAL := $(BUILD_DIR)/module_complete
