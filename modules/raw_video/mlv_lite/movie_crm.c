/** Canon's movie CRM encoder (codec 16), see movie_crm.h.
 *
 * It runs in algsmgr's movie mode (0x2000) on a sub-core that is off in LiveView. Canon's reference
 * counted pair 0xE05B7608(0, 1, 0) / 0xE05B77B0(0) switches it on and off. Don't start it with its own
 * log on (SitterInit words 4..6): the camera froze at the first frame in 2 of 2 tests.
 *
 * Output buffer: the first StartEncode in movie mode runs StartQEncode (0xE05E2A46). With
 * [mgr+0x2A4] == 0 it asks for WorkMem 97, which has no entry in the R8 area table, and waits for it
 * without a timeout (0xE05E2B14). With a handle there it skips that. So we take two neighbouring
 * areas ourselves, with a timeout, put a handle for both there, and do what 0xE05E2B3A..0xE05E2BB2
 * does with it. Event 10 frees one area, we free the other. No ROM patch.
 */

#include "movie_crm.h"

#include <dryos.h>
#include <string.h>

extern WEAK_FUNC(ret_0) void WorkMem_Alloc(uint32_t id, void (*cbr)(void *ctx, void *handle), void *ctx);
extern WEAK_FUNC(ret_0) void WorkMem_Free(void *handle, void (*cbr)(void *ctx), void *ctx);

#define RD32(a) (*(volatile uint32_t *)(uintptr_t)(a))

#define ALG_MGR_GLOBAL      0x00012938u
#define SITTER_INIT_GLOBAL  0x00012404u     /* parameters of the sub-core, 0 = not set up at boot */

#define FN_SET_NOTIFY       (0xE0A2D02Eu | 1)
#define FN_CLEAR_NOTIFY     (0xE0A2D08Eu | 1)
#define FN_CHANGE_MODE      (0xE0A2D946u | 1)   /* event 11 */
#define FN_END_MOVIE        (0xE0A2D78Eu | 1)   /* event 10 */
#define FN_VCODEC_START     (0xE05B7608u | 1)
#define FN_VCODEC_STOP      (0xE05B77B0u | 1)
#define FN_ADD_BUFFER       (0xE05E142Cu | 1)
#define FN_WORKMEM_IBUS     (0xE084C7D4u | 1)
#define FN_WORKMEM_SIZE     (0xE084C7E0u | 1)

/* algsmgr */
#define MGR_STATE           0x0Cu           /* state machine object, state at +0x1C */
#define MGR_MODE            0x30u           /* 0x1001 still, 0x2000 movie */
#define MGR_LAST_BUFFER     0x118u          /* list of output buffers; empty: points to itself */
#define MGR_FIRST_BUFFER    0x11Cu
#define MGR_READY_BUFFERS   0x190u
#define MGR_HOLD            0x220u          /* not 0: StartEncode only queues the frame (0xE05E2CD8) */
#define MGR_WORKMEM         0x2A4u          /* handle of the output buffer */
#define MGR_TEARDOWN        0x3B4u          /* set by event 10, cleared by StartQEncode */

#define CODEC_MOVIE_CRM     16
#define MODE_MOVIE          0x2000u
#define STATE_IDLE          1
#define BUFFER_READY        1
#define BUFFER_PARTS        40              /* asserted at 0xE088387E */

/* Two 44.6 MB areas on DRAM Ch1, one after the other. One of them on Ch3 (0xE7): no frame ever came
 * back. RscMgr does not refuse an area that is in use, it answers when it is free (0xE0122D4E). */
#define AREA_1              0xDCu
#define AREA_2              0xDDu
#define AREA_1_IBUS         0x119EFB000ull
#define AREA_SIZE           0x02A94000u
#define AREA_WAIT_MS        500

static int on;
static int stuck;                           /* until power off */

enum { AREA_IDLE, AREA_WAIT, AREA_GOT, AREA_LATE };
static volatile int area_state;
static void * volatile area_handle;
static struct semaphore *area_sem;
static void *area[2];
static uint32_t both_areas[8];              /* a handle with one part, like Canon's: +0x10 address, +0x18 size */

int movie_crm_stuck(void)
{
    return stuck;
}

/* Canon calls it an error callback, but it also comes once for each good frame. */
static void notify_cb(void *ctx, uint32_t a, uint32_t b)
{
}

/* ---- output buffer ------------------------------------------------------- */

static void area_cb(void *ctx, void *handle)
{
    uint32_t fl = cli();
    int late = area_state == AREA_LATE;
    area_handle = handle;
    area_state = late ? AREA_IDLE : AREA_GOT;
    sei(fl);
    if (!late) give_semaphore(area_sem);
    else if (handle) WorkMem_Free(handle, 0, 0);
}

/* Without an answer in time the request stays queued: the callback then gives the area back. */
static void *take_area(uint32_t id, uint64_t ibus)
{
    if (!area_sem) area_sem = create_named_semaphore("movie_crm", SEM_CREATE_LOCKED);
    if (!area_sem || area_state != AREA_IDLE) return 0;

    while (take_semaphore_now(area_sem) == 0);
    area_state = AREA_WAIT;
    WorkMem_Alloc(id, area_cb, 0);
    take_semaphore(area_sem, AREA_WAIT_MS);

    uint32_t fl = cli();
    void *h = area_state == AREA_GOT ? area_handle : 0;
    area_state = area_state == AREA_GOT ? AREA_IDLE : AREA_LATE;
    sei(fl);

    if (h && (((uint32_t (*)(void *, uint32_t)) FN_WORKMEM_SIZE)(h, 0) != AREA_SIZE ||
              ((uint64_t (*)(void *, uint32_t, uint32_t)) FN_WORKMEM_IBUS)(h, 0, AREA_SIZE) != ibus))
    {
        WorkMem_Free(h, 0, 0);
        h = 0;
    }
    return h;
}

/* algsmgr must be idle in movie mode: Canon changes this list from the algsmgr task only, and there
 * is no lock. Both halves end up in one buffer: the first call adds it, the second completes it. */
static const char *give_buffer(uint32_t mgr)
{
    uint32_t list = mgr + MGR_LAST_BUFFER;
    uint32_t sm = RD32(mgr + MGR_STATE);
    if (!sm || RD32(sm + 0x1C) != STATE_IDLE) return "algsmgr not idle";
    /* StartQEncode would use the first one, not ours (0xE088406E) */
    if (RD32(mgr + MGR_FIRST_BUFFER) != list) return "encoder has other buffers";

    area[0] = take_area(AREA_1, AREA_1_IBUS);
    area[1] = area[0] ? take_area(AREA_2, AREA_1_IBUS + AREA_SIZE) : 0;
    if (!area[1])
    {
        if (area[0]) WorkMem_Free(area[0], 0, 0);
        area[0] = 0;
        return "encoder memory in use";
    }

    memset(both_areas, 0, sizeof(both_areas));
    both_areas[0] = AREA_1;
    both_areas[1] = 1;
    both_areas[4] = (uint32_t) AREA_1_IBUS;
    both_areas[5] = (uint32_t)(AREA_1_IBUS >> 32);
    both_areas[6] = 2 * AREA_SIZE;
    RD32(mgr + MGR_WORKMEM) = (uint32_t) both_areas;

    int failed = 0;
    for (int i = 0; i < 2; i++)
    {
        failed |= ((uint32_t (*)(uint32_t, uint32_t, uint64_t, uint32_t, uint32_t, uint32_t, uint32_t)) FN_ADD_BUFFER)
                    (mgr, 0, AREA_1_IBUS + i * AREA_SIZE, AREA_SIZE, 1, 1, 0) & 1;
    }
    uint32_t buf = RD32(mgr + MGR_FIRST_BUFFER);
    if (failed || buf == list || buf != RD32(list) || RD32(buf + 8) != BUFFER_READY ||
        RD32(buf + 52) != BUFFER_PARTS || RD32(mgr + MGR_READY_BUFFERS) != 1)
    {
        stuck = 1;      /* event 10 only frees complete buffers, so this can't be undone */
        return "buffer setup failed, remove the battery";
    }

    RD32(mgr + MGR_TEARDOWN) = 0;
    RD32(mgr + MGR_HOLD) = 0;
    return 0;
}

/* ---- on / off ------------------------------------------------------------ */

const char *movie_crm_on(void)
{
    uint32_t mgr = RD32(ALG_MGR_GLOBAL);
    if (stuck) return "encoder stuck, remove the battery";
    if (!RD32(SITTER_INIT_GLOBAL)) return "sub-core not set up";
    if (on || RD32(mgr + MGR_WORKMEM)) return "movie encoder busy";

    on = 1;
    ((void (*)(uint32_t, uint32_t, uint32_t)) FN_VCODEC_START)(0, 1, 0);
    ((void (*)(void (*)(void *, uint32_t, uint32_t), void *)) FN_SET_NOTIFY)(notify_cb, 0);

    /* as in EncDrvWrapperRaw: algsmgrChangeMode(16) -> CRawCreate(0x2000) */
    const char *why = 0;
    if (((uint32_t (*)(uint32_t)) FN_CHANGE_MODE)(CODEC_MOVIE_CRM) & 1)
    {
        why = "movie mode refused";
    }
    else
    {
        for (int i = 0; i < 50 && RD32(mgr + MGR_MODE) != MODE_MOVIE; i++) msleep(10);
        if (RD32(mgr + MGR_MODE) != MODE_MOVIE)
        {
            stuck = 1;      /* still queued: the mode could change after the sub-core is off */
            why = "no movie mode, remove the battery";
        }
        else
        {
            why = give_buffer(mgr);
        }
    }
    if (why) movie_crm_off(1);
    return why;
}

void movie_crm_off(int idle)
{
    if (!on) return;
    on = 0;

    uint32_t mgr = RD32(ALG_MGR_GLOBAL);
    /* While a frame is in the encoder, event 10 waits without a timeout (0xE0A2D912) and would
     * hang this task too. */
    if (!idle) stuck = 1;
    if (!stuck && RD32(mgr + MGR_MODE) == MODE_MOVIE)
    {
        /* Event 10: back to still mode (0x1001), then it removes the buffer and frees [mgr+0x2A4]. */
        if (area[0]) RD32(mgr + MGR_WORKMEM) = (uint32_t) area[0];
        ((void (*)(void)) FN_END_MOVIE)();
        for (int i = 0; i < 20 && (RD32(mgr + MGR_WORKMEM) || RD32(mgr + MGR_MODE) == MODE_MOVIE); i++) msleep(10);
        if (RD32(mgr + MGR_WORKMEM) || RD32(mgr + MGR_MODE) == MODE_MOVIE) stuck = 1;
    }
    if (stuck)
    {
        /* movie mode, sub-core and memory stay on until power off */
        NotifyBox(10000, "Movie CRM encoder stuck\nRemove the battery");
        return;
    }

    if (area[1]) WorkMem_Free(area[1], 0, 0);
    area[0] = area[1] = 0;
    ((void (*)(void)) FN_CLEAR_NOTIFY)();
    ((void (*)(uint32_t)) FN_VCODEC_STOP)(0);
}
