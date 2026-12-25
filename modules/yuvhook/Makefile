# yuvhook: in-shutter YUV hook + film-look kernel for the R8 stills path
MODULE_NAME = yuvhook
MODULE_OBJS = $(BUILD_DIR)/yuvhook.o $(BUILD_DIR)/yh_hooks.o $(BUILD_DIR)/yh_dump.o $(BUILD_DIR)/yh_kernel.o $(BUILD_DIR)/yh_neon.o $(BUILD_DIR)/yh_m2m.o
TOP_DIR = ../..

# include modules environment (needed for the pattern rules below)
include $(TOP_DIR)/modules/Makefile

# The kernel is compiled for the CPU this body actually has (MIDR part 0xC09 =
# Cortex-A9, ARMv7-A) instead of the ARMv5TE module default, so the pixel loops
# get USAT for the 0..255 clamp and the ARMv7 addressing modes. Mixing it into a
# module whose other object is ARMv5TE is fine: one module, checked by the loader
# as a whole, executed by an ARMv7 core either way.
# -march=armv5te comes from the shared module flags; it has to be removed rather
# than overridden, or GCC complains that -mcpu conflicts with it.
# -mcpu alone implies -march=armv7-a; passing both makes GCC 13 warn (and -Werror
# turns that into a failure).
# -mfpu=neon is needed for the NEON *assembler* (the probe), but auto-vectorisation
# is switched off on purpose: the scalar kernels must not silently start using
# VFP/NEON registers, because DryOS on DIGIC X is not known to save them across a
# context switch. Only code that opts in (the probe) touches them.
KERNEL_CFLAGS = $(filter-out -march=armv5te,$(CFLAGS)) -mcpu=cortex-a9 -mtune=cortex-a9 \
                -mfpu=neon -mfloat-abi=softfp -fno-tree-vectorize -O3

$(BUILD_DIR)/yh_kernel.o: yh_kernel.c yh_m2m.c yh_uyvy.h yh_planar.h yh_detect.h | $(BUILD_DIR)
	$(CC) $(KERNEL_CFLAGS) -c -o $@ $<

# Same CPU flags: the NEON kernels and the CPACR probe live here, and the file is
# only ever entered through yh_neon_ready() (see yh_neon.c).
$(BUILD_DIR)/yh_neon.o: yh_neon.c yh_neon.h | $(BUILD_DIR)
	$(CC) $(KERNEL_CFLAGS) -c -o $@ $<

.DEFAULT_GOAL := $(BUILD_DIR)/module_complete
