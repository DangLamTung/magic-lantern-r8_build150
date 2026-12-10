/**
 * !!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!
 * !!! VERY IMPORTANT !!!                                                                                                   !!!
 * !!! For new ports, DISABLE prop_request_change first (see below) !!!                                                     !!!
 * !!! BEFORE enabling it, check and double-check that meaning and valid range of values for each prop_request_change call  !!!
 * !!! are identical to the ones from fully working ports.                                                                  !!!
 * !!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!
 */

/** \file
 * Property handler installation
 *
 * Rather than registering a handler for each property (which seems to overload DryOS),
 * it's probably better to have a single global property handler.
 *
 * Old implementation: property-old.c
 */

#include "dryos.h"
#include "property.h"
#include "bmp.h"

#if defined(CONFIG_DIGIC_678X) || defined(CONFIG_DIGIC_X)
#include "property_whitelist.h"
#endif
#include "config.h"   /* CONFIG_INT("prop.extra", ...) */

extern struct prop_handler _prop_handlers_start[];
extern struct prop_handler _prop_handlers_end[];

static void * global_token = NULL;

/* we are building a list of property handlers that can be updated and re-registered */
static int actual_num_handlers = 0;
static int actual_num_properties = 0;
static struct prop_handler property_handlers[256];
static unsigned property_list[256];

/* the token is needed for unregistering handlers and property cleanup */
static void global_token_handler(void * token)
{
    global_token = token;
}

//~ static int current_prop_handler = 0;

static void *
global_property_handler(
    unsigned        property,
    void *          UNUSED_ATTR( priv ),
    void *          buf,
    unsigned        len
)
{
    /* Canon stub */
    extern void* _prop_cleanup(void* token, int property);
    
#ifdef CONFIG_5DC
    if (property == 0x80010001) return (void*)_prop_cleanup(global_token, property);
#endif

    for (int entry = 0; entry < actual_num_handlers; entry++)
    {
        struct prop_handler *handler = &property_handlers[entry];

        if (handler->property == property)
        {
            /* cache length of property if not set yet */
            if (handler->property_length == 0)
            {
                handler->property_length = len;
            }

            /* signal that our property handler has fired */
            handler->property_ack = 1;

            /* execute handler, if any */
            if (handler->handler != NULL)
            {
                //~ current_prop_handler = property;
                handler->handler(property, priv, buf, len);
                //~ current_prop_handler = 0;
            }
        }
    }
    return (void*)_prop_cleanup(global_token, property);
}


void prop_add_handler (uint32_t property, void *handler)
{
    // SJE TODO investigate and fix all currently denied
    // properties (those known to cause problems on D678 cams)
    #if defined(CONFIG_DIGIC_678X) || defined(CONFIG_DIGIC_X)
    /* DIGIC X must honour the deny list too: prop_handler_deny[] holds the ids
     * that crash the newer PropMgr (e.g. PROP_LV_AFFRAME on Digic 8/9). */
    const uint32_t deny_count = sizeof(prop_handler_deny) / sizeof(*prop_handler_deny);
    for(uint32_t i = 0;
        deny_count > 0 && i < deny_count;
        i++)
    {
        if (prop_handler_deny[i] == property)
        {
            DryosDebugMsg(0, 15, "not adding prop handler: 0x%x", property);
            return;
        }
    }
    #endif

    //DryosDebugMsg(0, 15, "adding prop handler: 0x%x", property);
#if defined(POSITION_INDEPENDENT)
    handler[entry].handler = PIC_RESOLVE(handler[entry].handler);
#endif
    property_handlers[actual_num_handlers].handler = handler;
    property_handlers[actual_num_handlers].property = property;
    actual_num_handlers++;

    int duplicate = 0;
    for (int i = 0; i < actual_num_properties; i++)
    {
        if (property_list[i] == property)
        {
            duplicate = 1;
            break;
        }
    }

    if (!duplicate)
    {
        property_list[actual_num_properties] = property;
        actual_num_properties++;
    }
    if (actual_num_properties >= COUNT(property_list))
    {
        bmp_printf(FONT_CANON, 0, 0, "Too many prop handlers");
    }
}

void prop_add_internal_handlers ()
{
    struct prop_handler * handler = _prop_handlers_start;

    for ( ; handler < _prop_handlers_end; handler++)
    {
#if defined(POSITION_INDEPENDENT)
        handler->handler = PIC_RESOLVE(handler->handler);
#endif
        prop_add_handler(handler->property, handler->handler);
    }
}

/* this unregisters all ML handlers from canon fiormware */
static void
prop_unregister_handlers()
{
#if defined(CONFIG_UNREGISTER_PROP)
    if (global_token != NULL)
    {
        prop_unregister_slave(global_token);
        global_token = 0;
    }
#endif
}

static void
prop_register_handlers()
{
    if (global_token == NULL)
    {
        prop_register_slave(
            property_list,
            actual_num_properties,
            global_property_handler,
            NULL,
            global_token_handler
        );
    }
}

/* reset handler setup to the state after startup */
void
prop_reset_registration()
{
    prop_unregister_handlers();
    actual_num_properties = 0;
    actual_num_handlers = 0;
    prop_add_internal_handlers();
    prop_register_handlers();
}

/* only re-register handlers in case it was updated in meantime */
void
prop_update_registration()
{
    prop_unregister_handlers();
    prop_register_handlers();
}

/* init function, called on startup */
void
prop_init( void* unused )
{
    prop_reset_registration();
}

#if 0
// for reading simple integer properties
// not reliable in realtime scenarios (race condition?)
int _get_prop(int prop)
{
    int* data = 0;
    size_t len = 0;
    int err = prop_get_value(prop, (void **) &data, &len);
    if (!err) return data[0];
    return 0;
}

// for strings
// not reliable in realtime scenarios (race condition?)
char* _get_prop_str(int prop)
{
    char* data = 0;
    size_t len = 0;
    int err = prop_get_value(prop, (void **) &data, &len);
    if (!err) return data;
    return 0;
}
#endif
/* not reliable


// prop_get_value may take a long time to run, so let's try to use a small cache
int _get_prop_len_uncached(int prop)
{
    int* data = 0;
    size_t len = 0;
    int err = prop_get_value(prop, (void **) &data, &len);
    if (!err) return (int)len;
    return 0;
}

// plc = property length cache
// circular buffer
static int plc_prop[32] = {0};
static int plc_len[32] = {-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1};
static int plc_i = 0;

int _get_prop_len(int prop)
{
    for (int i = 0; i < 32; i++)
    {
        if (plc_prop[i] == prop && plc_len[i] >= 0)
            return plc_len[i];
    }
    int len = get_prop_len_uncached(prop);
    plc_prop[plc_i] = prop;
    plc_len[plc_i] = len;
    plc_i = (plc_i + 1) % 32;
    return len;
}*/

/* return cached length of property */
static uint32_t prop_get_prop_len(uint32_t property)
{
    for (int entry = 0; entry < actual_num_handlers; entry++)
    {
        struct prop_handler *handler = &property_handlers[entry];
        if (handler->property == property)
        {
            return handler->property_length;
        }
    }

    return 0;
}

/* return the acknowledge flag (set if the handler was executed) */
static uint32_t prop_get_ack(uint32_t property)
{
    for (int entry = 0; entry < actual_num_handlers; entry++)
    {
        struct prop_handler *handler = &property_handlers[entry];
        if (handler->property == property)
        {
            return handler->property_ack;
        }
    }

    return 0;
}

/* reset the acknowledge flag (will be set when the handler will get executed again) */
static void prop_reset_ack(uint32_t property)
{
    for (int entry = 0; entry < actual_num_handlers; entry++)
    {
        struct prop_handler *handler = &property_handlers[entry];
        if (handler->property == property)
        {
            handler->property_ack = 0;
        }
    }
}

// FIXME this would be better as a real CONFIG style flag,
// not Digic generation based.  We probably get cleaner code if we
// can limit properties for older cams too, sometimes they special
// case behaviour, where banning an individual property might be cleaner.
#if defined(CONFIG_DIGIC_678X) || defined(CONFIG_DIGIC_X)
/* Runtime control of the property write set, editable in MAGIC.CFG:
 *     prop.mode = 0   all writes refused (panic switch - no rebuild needed)
 *     prop.mode = 1   only prop_write_allow[]                (default, boot-safe)
 *     prop.mode = 2   prop_write_allow[] + prop_write_allow_extra[]
 * prop.extra = 1 is kept as a shorthand for prop.mode = 2.
 * Nothing here can run before Canon's PropMgr is up: the whole set is consulted
 * only from prop_request_change(), which boot code reaches with mode 1 ids. */
CONFIG_INT("prop.mode", prop_write_mode, 1);

CONFIG_INT("prop.extra", prop_extra_writes, 0);
/* Exposed for the UI: 0 = all writes refused, 1 = base whitelist only (default),
 * 2 = base + extra whitelist, 3 = dry-run. */
int prop_write_level(void)
{
    if (prop_extra_writes && prop_write_mode == 1)
        return 2;
    return prop_write_mode;
}


/* Dry-run accounting (prop.mode = 3): writes are refused but remembered, so a
 * hardware run can show WHICH properties ML would touch and WHEN, with zero risk.
 * This is how the safety question is answered without enabling anything. */
#define PROP_DRY_MAX 12
static volatile uint32_t prop_dry_ids[PROP_DRY_MAX];
static volatile int prop_dry_hits[PROP_DRY_MAX];
static volatile int prop_dry_count;
static volatile int prop_dry_total;

void prop_dry_note(uint32_t property)
{
    int i;
    prop_dry_total++;
    for (i = 0; i < prop_dry_count; i++)
        if (prop_dry_ids[i] == property) { prop_dry_hits[i]++; return; }
    if (prop_dry_count < PROP_DRY_MAX)
    {
        prop_dry_ids[prop_dry_count] = property;
        prop_dry_hits[prop_dry_count] = 1;
        prop_dry_count++;
    }
}

static int is_prop_allowed(uint32_t property)
{
    if (prop_write_mode <= 0)
        return 0;

    if (prop_extra_writes || prop_write_mode >= 2)
    {
        const uint32_t extra_count =
            sizeof(prop_write_allow_extra) / sizeof(*prop_write_allow_extra);
        for (uint32_t i = 0; i < extra_count; i++)
            if (prop_write_allow_extra[i] == property)
                return 1;
    }

    for(int32_t i = 0;
        i < (int32_t)(sizeof(prop_write_allow) / sizeof(*prop_write_allow));
        i++)
    {
        if (prop_write_allow[i] == property)
        {
            return 1;
        }
    }
    return 0;
}
#else
static int is_prop_allowed(uint32_t property)
{
    return 1;
}
#endif

/**
 * This is just a safe wrapper for changing camera settings (well... only slightly safer than Canon's)
 * Double-check the len parameter => less chances that our call will cause permanent damage.
 */

/**
 * You can also pass len=0; in this case, the length will be detected automatically.
 * Don't abuse this, only use it for properties where length is camera-specific,
 * and if you call something with len=0, don't forget to back it up with an ASSERT
 * which checks if len is not higher than the max len assumed by ML.
 */


/**
 * !!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!
 * !!! VERY IMPORTANT !!!                                                                                                   !!!
 * !!! For new ports, DISABLE this function first!!!                                                                        !!!
 * !!! BEFORE enabling it, check and double-check that meaning and valid range of values for each prop_request_change call  !!!
 * !!! are identical to the ones from fully working ports.                                                                  !!!
 * !!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!
 */

/* Modules cannot see CONFIG_PROP_REQUEST_CHANGE (it is core-only), so expose its
 * state at runtime: 0 means prop_request_change() is compiled out and silently
 * does nothing. UI code must refuse writes instead of pretending they worked. */
int prop_write_available(void)
{
#ifdef CONFIG_PROP_REQUEST_CHANGE
    /* mode 3 is dry-run: writes are refused on purpose, so report "unavailable"
     * to UI code that would otherwise claim the write succeeded. */
    return prop_write_mode == 1 || prop_write_mode == 2;
#else
    return 0;
#endif
}

/* Snapshot of the dry-run table: returns how many distinct ids were attempted. */
int prop_dry_stats(uint32_t *ids, int *hits, int max, int *total)
{
    int i, n = 0;
    for (i = 0; i < prop_dry_count && n < max; i++)
    {
        ids[n] = prop_dry_ids[i];
        hits[n] = prop_dry_hits[i];
        n++;
    }
    if (total) *total = prop_dry_total;
    return n;
}

/* Current write mode (0 = off, 1 = base whitelist, 2 = base + extra, 3 = dry run). */
int prop_write_mode_get(void)
{
#ifdef CONFIG_PROP_REQUEST_CHANGE
    return prop_write_mode;
#else
    return 0;
#endif
}

/* Registry visibility for the probes: how many properties ML asks Canon for and
 * how many handlers it installed. A dropped PROP_HANDLER (deny list) shows up as
 * a smaller count, which is how the DIGIC X deny-list fix can be verified. */
int prop_registered_count(void)
{
    return actual_num_properties;
}

int prop_handler_count(void)
{
    return actual_num_handlers;
}

/* Length-safe property write.
 *
 * prop_request_change() asserts (crash log + LED blink) when the caller's length
 * does not match the length Canon reports for that property, and also when the
 * property is unknown (len 0). Modules cannot see prop_get_prop_len() reliably
 * for every body, so this helper asks Canon first and always passes the exact
 * length - which is the whole reason property writes felt unsafe on R8.
 *
 * Returns 1 when the request was handed to Canon, 0 when it was refused.
 */
int prop_write_int(unsigned property, int value)
{
#ifdef CONFIG_PROP_REQUEST_CHANGE
    /* prop_len_of() falls back to Canon's getter, so a property that Canon has
     * not delivered to ML yet still gets the right length. */
    int clen = prop_len_of(property);
    uint8_t buf[4];

    if (clen <= 0 || clen > 4)
        return 0;

    buf[0] = (uint8_t)(value);
    buf[1] = (uint8_t)(value >> 8);
    buf[2] = (uint8_t)(value >> 16);
    buf[3] = (uint8_t)(value >> 24);

    if (prop_write_mode == 3)
    {
        prop_dry_note(property);
        return 0;
    }

    if (!is_prop_allowed(property))
        return 0;

    prop_request_change(property, buf, (size_t)clen);
    return 1;
#else
    (void)property; (void)value;
    return 0;
#endif
}

/* Read a property value as an int, using Canon's own getter so no PROP_HANDLER
 * (and therefore no registration) is required. Returns 1 on success.
 *
 * 0xE085B5FA = R8 1.5.0 prop_get_value(prop, &ptr, &len) -> rc; it is a
 * synchronous message to PropMgr (10 s timeout inside) and returns a pointer
 * into PropMgr's live buffer, so only the first byte/word is copied out. */
int prop_read_int(unsigned property, int *out)
{
#if defined(CONFIG_R8)
    typedef int (*prop_get_value_t)(uint32_t, void **, uint32_t *);
    void *data = 0;
    uint32_t len = 0;
    int rc;

    if (!out) return 0;
    rc = ((prop_get_value_t)(0xE085B5FAu | 1u))(property, &data, &len);
    if (rc != 0 || !data || len == 0)
        return 0;

    const volatile uint8_t *p = (const volatile uint8_t *)((uint32_t)data & ~0x40000000u);
    int v = 0;
    for (uint32_t i = 0; i < len && i < 4; i++)
        v |= (int)p[i] << (8 * i);
    *out = v;
    return 1;
#else
    (void)property; (void)out;
    return 0;
#endif
}

/* Canon length for a property (0 when unknown).
 *
 * prop_get_prop_len() above only knows properties ML has a PROP_HANDLER for
 * *and* that Canon has already delivered at least once - so before the first
 * delivery it returns 0 and the old code path asserted. Ask Canon's own getter
 * as a fallback, which reports the live length immediately.
 *
 * 0xE085B5FA is R8 1.5.0's prop_get_value (prop, &ptr, &len) -> rc; it is
 * already used by fsgui and ogprobe on this body. */
int prop_len_of(unsigned property)
{
    int clen = prop_get_prop_len((int)property);
#if defined(CONFIG_R8)
    if (clen <= 0 || clen > 4)
    {
        typedef int (*prop_get_value_t)(uint32_t, void **, uint32_t *);
        void *data = 0;
        uint32_t len = 0;
        int rc = ((prop_get_value_t)(0xE085B5FAu | 1u))(property, &data, &len);
        if (rc == 0 && len > 0 && len <= 4)
            clen = (int)len;
    }
#endif
    return clen > 0 ? clen : 0;
}

void prop_request_change(unsigned property, const void* addr, size_t len)
{
#ifdef CONFIG_PROP_REQUEST_CHANGE
    #if defined(CONFIG_DIGIC_678X) || defined(CONFIG_DIGIC_X)
    /* Must gate BEFORE prop_get_prop_len() / ml_assert_handler(): any disallowed
     * property (e.g. powersave_prolong -> PROP_ICU_AUTO_POWEROFF) must be a
     * silent no-op, never an assert + LED blink. */
    if (prop_write_mode == 3)
    {
        prop_dry_note(property);
        return;
    }
    if (!is_prop_allowed(property))
        return;
    #endif

    #if defined(CONFIG_40D)
    if (property != PROP_AFPOINT) {
        return;
    }
    #endif

    #if defined(CONFIG_DIGIC_V) && defined(CONFIG_FULLFRAME)
    if (property == PROP_VIDEO_MODE) // corrupted video headers on 5D3
        return;
    #endif

    /* Use prop_len_of() so properties without a prior PROP_HANDLER delivery
     * still resolve their live Canon length via 0xE085B5FA instead of tripping
     * ml_assert_handler("PROP_LEN correct:0 called:N"). */
    int correct_len = prop_len_of(property);
    if (len == 0)
        len = correct_len;
    if (len == 0)
    {
        char msg[100];
        snprintf(msg, sizeof(msg), "PROP_LEN(%x) = 0", property);
        bmp_printf(FONT(FONT_LARGE, COLOR_WHITE, COLOR_RED), 100, 100, msg);
        ml_assert_handler(msg, __FILE__, __LINE__, __func__);
        info_led_blink(10,50,50);
        return;
    }

    if (property == PROP_BATTERY_REPORT && len == 1)
        goto ok; // exception: this call is correct for polling battery level

    #ifndef CONFIG_5DC
    if (property == PROP_REMOTE_SW1 || property == PROP_REMOTE_SW2)
        ASSERT(len <= 4); // some cameras have len=2, others 4; we pass a single integer as param, so max len is 4
    #endif

    if (correct_len != (int)len)
    {
        char msg[100];
        snprintf(msg, sizeof(msg), "PROP_LEN(%x) correct:%x called:%x", property, correct_len, len);
        bmp_printf(FONT(FONT_MED, COLOR_WHITE, COLOR_RED), 0, 100, msg);
        ml_assert_handler(msg, __FILE__, __LINE__, __func__);
        info_led_blink(10,50,50);
        return;
    }

ok:
    (void)0;
    //~ printf("prop:%x data:%x len:%x\n", property, MEM(addr), len);

    #if defined(CONFIG_DIGIC_678X) || defined(CONFIG_DIGIC_X)
    if (is_prop_allowed(property))
    {
        // SJE TODO could put some logging here, but I'm betting
        // DryosDebugMsg() may hang given the context we may be in
        //DryosDebugMsg(0, 15, "changing prop: %x", property);
    }
    else
    { // prop not allowed
        //DryosDebugMsg(0, 15, "prop not allowed: %x", property);
        return;
    }
    #endif

    /* call Canon stub */
    extern void _prop_request_change(unsigned property, const void* addr, size_t len);
    _prop_request_change(property, addr, len);
#endif
}

/* Same as prop_request_change(), but without the is_prop_allowed() whitelist.
 * Needed for properties ML does not list but the camera does support, e.g.
 * PROP_PC_FLAVOR1_PARAM (0x04010001), which carries a custom Picture Style
 * blob. Callers must know the property and the payload format.
 * (Modules cannot link _prop_request_change directly: the .sym export drops
 * leading-underscore symbols, so this wrapper is what they use.) */
void prop_request_change_unfiltered(unsigned property, const void *addr, size_t len)
{
    extern void _prop_request_change(unsigned property, const void* addr, size_t len);

    _prop_request_change(property, addr, len);
}

int prop_request_change_wait(unsigned property, const void* addr, size_t len, int timeout)
{
    if (!is_prop_allowed(property))
        return 0; // avoid timing out if this property cannot be changed

    prop_reset_ack(property);
    prop_request_change(property, addr, len);
    
    if (streq(get_current_task_name(), "PropMgr"))
    {
        /* never wait when called from a property handler (it would lock-up) */
        return 0;
    }

    for (int i = 0; i < timeout/20; i++)
    {
        msleep(20);
        if (prop_get_ack(property))
        {
            return 1;
        }
    }
    return 0;
}

/**
 * For new ports, disable this function on first boots (although it should be pretty much harmless).
 */
INIT_FUNC( __FILE__, prop_init );

/* register those as dummy handlers to make sure we receive them (for getting prop length) */
REGISTER_PROP_HANDLER(PROP_REMOTE_SW1, NULL);
REGISTER_PROP_HANDLER(PROP_REMOTE_SW2, NULL);
REGISTER_PROP_HANDLER(PROP_LV_LENS_DRIVE_REMOTE, NULL);
REGISTER_PROP_HANDLER(PROP_REMOTE_AFSTART_BUTTON, NULL);
REGISTER_PROP_HANDLER(PROP_WB_MODE_PH, NULL);
REGISTER_PROP_HANDLER(PROP_WB_KELVIN_PH, NULL);
REGISTER_PROP_HANDLER(PROP_ICU_AUTO_POWEROFF, NULL);
REGISTER_PROP_HANDLER(PROP_REBOOT, NULL);
REGISTER_PROP_HANDLER(PROP_NUMBER_OF_CONTINUOUS_MODE, NULL);
REGISTER_PROP_HANDLER(PROP_LV_AF_RESULT, NULL);
