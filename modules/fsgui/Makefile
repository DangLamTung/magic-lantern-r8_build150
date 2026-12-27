# Film Shelf / WB / Colour-creator GUI + the in-camera bake chain
MODULE_NAME = fsgui
GUI_OBJS = $(BUILD_DIR)/gui_fsg.o $(BUILD_DIR)/gui_fsg_dat.o \
           $(BUILD_DIR)/gui_fsg_ml.o $(BUILD_DIR)/gui_fsg_creator.o \
           $(BUILD_DIR)/gui_fsg_wb.o $(BUILD_DIR)/gui_fs_fuji.o
# The pointwise look engine, the same sources fspost streams JPEGs through, so a
# wheel dialled here bakes to the same bytes a desktop bake would produce.
SE_DIR  = ../fspost/se
SE_OBJS = $(BUILD_DIR)/se_look.o $(BUILD_DIR)/se_stock.o $(BUILD_DIR)/se_wb.o \
          $(BUILD_DIR)/se_se.o $(BUILD_DIR)/se_grade.o $(BUILD_DIR)/se_lut.o
IMP_OBJS = $(BUILD_DIR)/fsgui_import.o $(BUILD_DIR)/fsg_cube.o $(BUILD_DIR)/fsg_xmp.o
MODULE_OBJS = $(BUILD_DIR)/fsgui.o $(BUILD_DIR)/fsgui_storage.o $(BUILD_DIR)/fsgui_creator.o $(BUILD_DIR)/fsgui_touch.o $(BUILD_DIR)/r8_blob.o $(IMP_OBJS) $(GUI_OBJS) $(SE_OBJS)
MODULE_CFLAGS = -I./gui -I$(SE_DIR)
TOP_DIR = ../..

include $(TOP_DIR)/modules/Makefile

$(BUILD_DIR)/gui_%.o: gui/%.c
	$(CC) $(CFLAGS) -I./gui -c -o $@ $<

# -ffast-math turns x*x*x*... into __powisf2, which the R8 symbol table does not have.
$(BUILD_DIR)/fsg_xmp.o: CFLAGS += -fno-fast-math

# Same flags fspost uses for the engine (-O3, no -Werror): at the module's
# default -Os the grade path pulled in __powisf2, a libgcc helper the R8 symbol
# table does not have.
$(BUILD_DIR)/se_%.o: $(SE_DIR)/%.c
	$(CC) $(CFLAGS) -O3 -Wno-error -Wno-unused-function -Wno-unused-parameter \
	      -Wno-sign-compare -I$(SE_DIR) -c -o $@ $<

.DEFAULT_GOAL := $(BUILD_DIR)/module_complete
