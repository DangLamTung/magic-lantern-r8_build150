#ifndef _property_whitelist_h_
#define _property_whitelist_h_

#include "property.h"

// By default, we allow "reads" (property_handler, ML hooking) for any property.
//
// Initial support for Digic 6, 7, 8 cams found some prop handlers triggered
// bad behaviour (crashes, hangs).  These are blacklisted for both read and write
// until investigated and fixed.
//
// For Digic 4 and 5 cams, "writes" (prop_request_change()) are controlled
// by a global flag, CONFIG_PROP_REQUEST_CHANGE.  This is all or nothing.
//
// For D678, we disallow all "writes" via the same flag, so,
// CONFIG_PROP_REQUEST_CHANGE should be #undef for new ports in features.h.
// Writing to props can brick cams if mistakes are made.
//
// Additionally, even when defined, we now have a per property check (on D678),
// so if prop_write_allow[] is empty, no writes will be attempted even
// with CONFIG_PROP_REQUEST_CHANGE.  This allows devs to enable properties
// one at a time after checking correctness via reversing, tests, etc.

// DO NOT put the same property in both lists;
// that would allow writes but not reads, which is untested
// (and unnecessary as far as I know).

// deny reads / do not register property handlers for these
const uint32_t prop_handler_deny[] =
{
    // PROP_ISO: allow (upstream R8 commit bb5ff3207; tested ISO 100..102400 + Auto on 1.4.0)
    PROP_MVR_REC_START, // probably related to MVR stubs being all wrong
    PROP_LV_AFFRAME // so far crash only confirmed on Digic 8
};

// allow writes / allow prop_request_change() for these.
// ONE PROPERTY AT A TIME: each one must be verified on hardware (write the value,
// read it back via the matching PROP_HANDLER, confirm no hang) before the next is
// added. The property length check in prop_request_change() protects against
// wrong-sized payloads, but not against wrong *semantics*.
const uint32_t prop_write_allow[] =
{
    // Movie standby sensor readout: 0 = full (FHD 2064x1168 / 4K 6192x3496),
    // 1 = low res (2064x688). Lets the MLV menu pick the RAW readout.
    // PROP_HANDLER(PROP_MOVIE_POWER_SAVE_STANDBY_SETTING) in propvalues.c keeps
    // video_mode_standby_low_res in sync, so a read-back verifies the write.
    PROP_MOVIE_POWER_SAVE_STANDBY_SETTING,
    // H.264 proxy audio on/off (mlv_lite "H.264 proxy"). 4-byte int, only written
    // from a menu action - never at boot. Kept in the base list so the write path
    // can be verified end-to-end on hardware and in QEMU.
    PROP_MOVIE_SOUND_RECORD,
    // 5D2/QEMU variant of the same setting (0x02050015). Harmless on R8 - the id
    // is simply not published - but it lets the write path be verified in QEMU,
    // where only this id exists. Never written unless the user runs the test.
    0x02050015,
    // NOTE: AFMA (0x80040027) is deliberately NOT here. src/afma.c calls
    // GUI_SetAFMicroAdjustment() @0xE0826776 directly on R8, so no property
    // write and no PROP_HANDLER registration is needed at all.
};

/* Optional write set - OFF at boot, opt-in at runtime with MAGIC.CFG:
 *     prop.extra = 1
 *
 * Rationale: the boot hang was caused by registering handlers for unknown ids,
 * not by writing, and prop_write_int()/prop_len_of() now take the length from
 * Canon so a wrong length can no longer assert. Keeping the boot-time write set
 * to one property and letting the user opt into the rest AFTER boot removes the
 * remaining risk without giving up ML's controls.
 *
 * Every entry below is used by an existing ML feature:
 *   ISO/SHUTTER/APERTURE/AE   - lens_set_raw*, expo lock, ETTR/AutoExpo
 *   WB modes/kelvin/custom    - White Balance menu
 *   DRIVE                     - drive mode menu
 *   MOVIE_SOUND_RECORD        - mlv_lite H.264 proxy audio toggle
 */
const uint32_t prop_write_allow_extra[] =
{
    PROP_ISO,
    PROP_SHUTTER,
    PROP_APERTURE,
    PROP_AE,
    PROP_WB_MODE_LV,
    PROP_WB_MODE_PH,
    PROP_WB_KELVIN_LV,
    PROP_WB_KELVIN_PH,
    PROP_CUSTOM_WB,
    PROP_DRIVE,
    PROP_MOVIE_SOUND_RECORD,
};

// anything not listed above will allow reads but not writes

#endif
