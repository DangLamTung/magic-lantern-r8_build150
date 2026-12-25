/* Puts a data file from this folder into the module, as a constant array. The path is relative
 * to where the compiler runs: the module's folder, or CRM_DATA_DIR if that is defined. */
#ifndef CRM_INCBIN_H
#define CRM_INCBIN_H

#include <stdint.h>

#ifndef CRM_DATA_DIR
#define CRM_DATA_DIR "crm/"
#endif

#define CRM_INCBIN(name, size, file)                        \
    extern const uint8_t name[size];                        \
    __asm__(".pushsection .rodata\n"                        \
            ".balign 4\n"                                   \
            #name ":\n"                                     \
            ".incbin \"" CRM_DATA_DIR file "\", 0, " #size "\n" \
            ".balign 4\n"                                   \
            ".popsection\n");

#endif
