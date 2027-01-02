/* Browser and player for CRM and CRX MLV RAW clips, EOS R8 firmware 1.5.0. Canon's own player cannot open them: its develop step is
 * missing from this firmware. */

#include <module.h>
#include <dryos.h>
#include <string.h>
#include <config.h>
#include <menu.h>
#include <bmp.h>
#include <timer.h>
#include <powersave.h>
#include <propvalues.h>
#include <fio-ml.h>
#include <gui-common.h>
#include "crmplay.h"

#define SCREEN_PLAYBACK 0x2002      /* GUIMODE_PLAY in platform/R8.150/consts.h, not visible to modules */
#define MAX_CLIPS       512
#define NAME_BYTES      13
#define COLUMNS         3
#define ROWS            2
#define PAGE            (COLUMNS * ROWS)
#define GRID_TOP        46
#define CELL_W          (SCREEN_W / COLUMNS)
#define CELL_H          254
#define THUMB_W         276
#define THUMB_H         184
#define BORDER          4
#define IDLE_MS         (3 * 60 * 1000)

enum { KEY_NONE, KEY_SET, KEY_LEFT, KEY_RIGHT, KEY_UP, KEY_DOWN, KEY_BACK, KEY_EXIT };

struct entry { uint64_t timestamp; char name[NAME_BYTES]; };

static int available = 0, running = 0;
static volatile int on_screen = 0;
static volatile int key_event = KEY_NONE;
static char status[48] = "";
static struct entry *entries = 0;
static int clips = 0, selected = 0;

static int take_key(void)
{
    int key = key_event;
    key_event = KEY_NONE;
    return key;
}

static int newer(const struct entry *a, const struct entry *b)
{
    return a->timestamp != b->timestamp ? a->timestamp > b->timestamp : strcmp(a->name, b->name) > 0;
}

/* Newest first */
static void find_clips(void)
{
    struct fio_file *file = alloc_fio_file();
    int found = 0;
    clips = 0;
    if (!file) return;
    struct fio_dirent *dir = FIO_FindFirstEx(get_dcim_dir(), file);
    if (!IS_ERROR(dir))
    {
        do
        {
            struct file_info info = convert_fio_file_info(file);
            int length = strlen(info.name);
            if (length != NAME_BYTES - 1 || (strcmp(info.name + length - 4, ".CRM") && strcmp(info.name + length - 4, ".MLV"))) continue;
            struct entry one = { .timestamp = info.timestamp };
            memcpy(one.name, info.name, NAME_BYTES);
            int at = MIN(found, MAX_CLIPS);
            for (; at > 0 && newer(&one, &entries[at - 1]); at--)
                if (at < MAX_CLIPS) entries[at] = entries[at - 1];
            if (at < MAX_CLIPS) entries[at] = one;
            found++;
        }
        while (FIO_FindNextEx(dir, file) == 0);
        FIO_FindClose(dir);
    }
    free(file);
    clips = MIN(found, MAX_CLIPS);
    if (selected >= clips) selected = 0;
}

static const char *open_clip(struct crm_clip *clip, int index)
{
    char path[48];
    snprintf(path, sizeof(path), "%s/%s", get_dcim_dir(), entries[index].name);
    return clip_open(clip, path);
}

static uint32_t clip_ms(const struct crm_clip *clip, uint32_t frames)
{
    return (uint64_t) frames * clip->ticks_per_frame * 1000 / clip->timescale;
}

/* Returns the key that ended the clip, KEY_NONE at its end */
static int play_frames(struct crm_clip *clip, const char *name, const char **error)
{
    uint32_t drawn = 0, draw_us = 0, paused_ms = 0, frame = 0;
    uint32_t start_ms = get_ms_clock();
    int paused = 0, still = 0, key = KEY_NONE;
    char line[80];
    decoder_read_us = decoder_decode_us = 0;

    while (frame < clip->frames)
    {
        key = take_key();
        if (key == KEY_SET) paused = !paused;
        else if (key != KEY_NONE && key != KEY_UP && key != KEY_DOWN) break;
        key = KEY_NONE;
        if (paused)
        {
            if (drawn && (!still || screen_lost()))
            {
                screen_draw(decoder_pixels, 1, frame, clip->frames);
                snprintf(line, sizeof(line), "%s   paused   SET: play   MENU: clips", name);
                draw_text(0, 12, SCREEN_H - 36, COLOR_TEXT, line);
            }
            still = 1;
            screen_keep();
            msleep(10);
            paused_ms = get_ms_clock() - start_ms - clip_ms(clip, frame);
            continue;
        }
        *error = decoder_frame(clip, frame);
        if (*error && drawn && clip->is_mlv && strcmp(*error, "end") == 0)
        {
            *error = 0;
            break;
        }
        if (*error) break;
        uint32_t before_us = (uint32_t) get_us_clock();
        screen_draw(decoder_pixels, still, frame + 1, clip->frames);
        draw_us += (uint32_t) get_us_clock() - before_us;
        still = 0;
        drawn++;
        snprintf(status, sizeof(status), "%s %d of %d", name, frame + 1, clip->frames);

        uint32_t next_ms = clip_ms(clip, frame + 1);
        uint32_t now_ms = get_ms_clock() - start_ms - paused_ms;
        if (now_ms < next_ms) msleep(next_ms - now_ms);
        /* Real time first: frames that are already late are left out */
        uint32_t due = (uint32_t)((uint64_t) now_ms * clip->timescale / 1000 / clip->ticks_per_frame);
        frame = MAX(frame + 1, due);
    }
    uint32_t total_ms = MAX(get_ms_clock() - start_ms, 1);
    if (drawn && !*error) snprintf(status, sizeof(status), "%d fps, %d/%d/%d ms", (drawn * 1000 + total_ms / 2) / total_ms,
        decoder_read_us / drawn / 1000, decoder_decode_us / drawn / 1000, draw_us / drawn / 1000);
    return key;
}

/* Opens the clip and shows it: the whole clip on the screen, or its first picture in an area of the canvas */
static int show_clip(int index, const struct area *thumb, struct crm_clip *clip, const char **error)
{
    int key = KEY_NONE;
    *error = decoder_open(clip);
    if (*error) return key;
    *error = screen_open(clip, thumb);
    if (!*error)
    {
        if (!thumb) key = play_frames(clip, entries[index].name, error);
        else if (!(*error = decoder_frame(clip, 0))) screen_draw(decoder_pixels, 1, 0, 0);
        screen_close();
    }
    decoder_close();
    return key;
}

/* Plays the selected clip, left and right change it. Returns KEY_EXIT to leave the browser. */
static int play_selected(void)
{
    static struct crm_clip clip;
    for (;;)
    {
        const char *name = entries[selected].name;
        const char *error = open_clip(&clip, selected);
        int key = KEY_NONE;
        if (!error)
        {
            key = show_clip(selected, 0, &clip, &error);
            clip_close(&clip);
        }
        if (error)
        {
            snprintf(status, sizeof(status), "%s: %s", name, error);
            return KEY_NONE;
        }
        int next = selected + (key == KEY_RIGHT) - (key == KEY_LEFT);
        if (next == selected || next < 0 || next >= clips) return key;
        selected = next;
    }
}

static struct area thumb_area(int index)
{
    int cell = index % PAGE;
    return (struct area) { cell % COLUMNS * CELL_W + (CELL_W - THUMB_W) / 2, GRID_TOP + cell / COLUMNS * CELL_H + BORDER, THUMB_W, THUMB_H };
}

static void draw_mark(int index, uint32_t color)
{
    struct area a = thumb_area(index);
    canvas_fill((struct area) { a.x - BORDER, a.y - BORDER, a.w + 2 * BORDER, BORDER }, color);
    canvas_fill((struct area) { a.x - BORDER, a.y + a.h, a.w + 2 * BORDER, BORDER }, color);
    canvas_fill((struct area) { a.x - BORDER, a.y, BORDER, a.h }, color);
    canvas_fill((struct area) { a.x + a.w, a.y, BORDER, a.h }, color);
}

static void draw_header(void)
{
    char line[80];
    canvas_fill((struct area) { 0, 0, SCREEN_W, GRID_TOP - BORDER }, COLOR_BACK);
    snprintf(line, sizeof(line), "RAW clips   %d / %d", clips ? selected + 1 : 0, clips);
    draw_text(1, 12, 10, COLOR_TEXT, line);
    if (status[0]) draw_text(1, 330, 10, COLOR_MARK, status);
}

static void draw_page(void)
{
    int first = selected / PAGE * PAGE;
    canvas_fill((struct area) { 0, 0, SCREEN_W, SCREEN_H }, COLOR_BACK);
    draw_header();
    for (int i = first; i < MIN(first + PAGE, clips); i++)
    {
        struct area a = thumb_area(i);
        canvas_fill(a, 0xFF202020);
        draw_text(1, a.x, a.y + a.h + BORDER + 2, COLOR_TEXT, entries[i].name);
    }
    if (clips) draw_mark(selected, COLOR_MARK);
    else draw_text(1, 12, 280, COLOR_TEXT, "No CRM or MLV clips in this folder");
    draw_text(1, 12, SCREEN_H - 36, COLOR_DIM, clips ? "SET: play   Arrows: choose   MENU: live view" : "MENU: live view");
}

static void draw_thumb(int index)
{
    static struct crm_clip clip;
    struct area a = thumb_area(index);
    char line[48];
    const char *error = open_clip(&clip, index);
    if (!error)
    {
        uint32_t seconds = clip_ms(&clip, clip.frames) / 1000;
        snprintf(line, sizeof(line), "%dx%d  %dp  %d:%02d", clip.width, clip.height,
            (clip.timescale + clip.ticks_per_frame / 2) / clip.ticks_per_frame, seconds / 60, seconds % 60);
        draw_text(1, a.x, a.y + a.h + BORDER + 26, COLOR_DIM, line);
        show_clip(index, &a, &clip, &error);
        clip_close(&clip);
    }
    if (error) draw_text(1, a.x + 12, a.y + a.h / 2 - 12, COLOR_DIM, error);
}

static void browse(void)
{
    int page = -1, loaded = 0;
    uint32_t last_key_ms = get_ms_clock();
    status[0] = 0;
    while (get_ms_clock() - last_key_ms < IDLE_MS)
    {
        if (page != selected / PAGE)
        {
            page = selected / PAGE;
            loaded = 0;
            draw_page();
            canvas_show();
        }
        int key = take_key(), before = selected;
        if (key != KEY_NONE) last_key_ms = get_ms_clock();
        switch (key)
        {
            case KEY_BACK:
            case KEY_EXIT:
                return;
            case KEY_SET:
                if (!clips) break;
                key = play_selected();
                if (key == KEY_EXIT) return;
                last_key_ms = get_ms_clock();
                break;
            case KEY_LEFT:
                selected = MAX(selected - 1, 0);
                break;
            case KEY_RIGHT:
                selected = MAX(MIN(selected + 1, clips - 1), 0);
                break;
            case KEY_UP:
                if (selected >= COLUMNS) selected -= COLUMNS;
                break;
            case KEY_DOWN:
                if (selected + COLUMNS < clips) selected += COLUMNS;
                else if (clips) selected = clips - 1;
                break;
            case KEY_NONE:
                if (page * PAGE + loaded < clips && loaded < PAGE)
                {
                    draw_thumb(page * PAGE + loaded++);
                    canvas_show();
                }
                else
                {
                    screen_keep();
                    if (screen_lost()) canvas_show();
                    msleep(10);
                }
                continue;
        }
        if (page == selected / PAGE && clips)
        {
            draw_mark(before, COLOR_BACK);
            draw_mark(selected, COLOR_MARK);
            draw_header();
            canvas_show();
        }
    }
}

/* The decoder is only free while live view is off */
static int leave_live_view(void)
{
    enter_play_mode();
    for (int i = 0; i < 60 && (lv || !decoder_free()); i++) msleep(50);
    msleep(300);
    return !lv && decoder_free();
}

static void browse_task(void *unused)
{
    powersave_prohibit();
    if (gui_menu_shown())
    {
        gui_stop_menu();
        for (int i = 0; i < 40 && gui_menu_shown(); i++) msleep(50);
        msleep(200);
    }
    int from_lv = lv;
    const char *error = 0;
    if (from_lv && !leave_live_view()) error = "Live view stays on";
    else if (!canvas_open()) error = "Not enough memory";
    else
    {
        find_clips();
        on_screen = 1;
        browse();
        on_screen = 0;
        screen_clear();
    }
    canvas_close();
    /* Magic Lantern's menu does not open in the playback screen, trash would be Canon's delete button there */
    if (from_lv && get_gui_mode() == SCREEN_PLAYBACK) exit_play_qr_menu_mode();
    if (error)
    {
        snprintf(status, sizeof(status), "%s", error);
        NotifyBox(4000, "%s", error);
    }
    powersave_permit();
    running = 0;
}

static MENU_SELECT_FUNC(browse_select)
{
    if (running)
    {
        key_event = KEY_EXIT;
        return;
    }
    if (!available || RECORDING) return;
    running = 1;
    key_event = KEY_NONE;
    task_create("crm_play", 0x1c, 0x4000, browse_task, 0);
}

static MENU_UPDATE_FUNC(browse_update)
{
    MENU_SET_VALUE("%s", status);
    if (!available) MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Needs EOS R8 firmware 1.5.0.");
    else if (RECORDING) MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Stop recording first.");
}

static struct menu_entry crm_menu[] = {
    {
        .name   = "RAW clips",
        .priv   = &running,
        .select = browse_select,
        .update = browse_update,
        .max    = 1,
        .help   = "Thumbnails of the CRM and MLV clips on the card.",
        .help2  = "SET: play, pause. Left/right: other clip. MENU: back.",
    },
};

/* Every button is taken while the browser runs. Trash would otherwise open Canon's delete question. */
static unsigned int crm_keypress(unsigned int key)
{
    if (!running) return 1;
    switch (key)
    {
        case MODULE_KEY_PRESS_SET:
            key_event = KEY_SET;
            return 0;
        case MODULE_KEY_PRESS_LEFT:
        case MODULE_KEY_WHEEL_LEFT:
        case MODULE_KEY_WHEEL_UP:
            key_event = KEY_LEFT;
            return 0;
        case MODULE_KEY_PRESS_RIGHT:
        case MODULE_KEY_WHEEL_RIGHT:
        case MODULE_KEY_WHEEL_DOWN:
            key_event = KEY_RIGHT;
            return 0;
        case MODULE_KEY_PRESS_UP:
            key_event = KEY_UP;
            return 0;
        case MODULE_KEY_PRESS_DOWN:
            key_event = KEY_DOWN;
            return 0;
        case MODULE_KEY_MENU:
            key_event = KEY_BACK;
            return 0;
        case MODULE_KEY_PLAY:
        case MODULE_KEY_REC:
        case MODULE_KEY_LV:
        case MODULE_KEY_PRESS_HALFSHUTTER:
            key_event = KEY_EXIT;
            return 0;
        case MODULE_KEY_TRASH:
        case MODULE_KEY_INFO:
        case MODULE_KEY_Q:
        case MODULE_KEY_RATE:
        case MODULE_KEY_PRESS_ZOOMIN:
        case MODULE_KEY_UNPRESS_SET:
        case MODULE_KEY_UNPRESS_UDLR:
        case MODULE_KEY_TOUCH_1_FINGER:
        case MODULE_KEY_UNTOUCH_1_FINGER:
        case MODULE_KEY_TOUCH_2_FINGER:
        case MODULE_KEY_UNTOUCH_2_FINGER:
            return 0;
    }
    return 1;
}

/* Other modules redraw once per second, for example the battery display. That would blank the picture for a moment. */
static unsigned int crm_clock(unsigned int unused)
{
    if (on_screen) screen_keep();
    return 0;
}

static unsigned int crm_init(void)
{
    entries = malloc(MAX_CLIPS * sizeof(*entries));
    available = entries && decoder_init();
    if (entries) menu_add("Playback", crm_menu, COUNT(crm_menu));
    return 0;
}

static unsigned int crm_deinit(void)
{
    return 0;
}

MODULE_INFO_START()
    MODULE_INIT(crm_init)
    MODULE_DEINIT(crm_deinit)
MODULE_INFO_END()

MODULE_CBRS_START()
    MODULE_CBR(CBR_KEYPRESS, crm_keypress, 0)
    MODULE_CBR(CBR_SECONDS_CLOCK, crm_clock, 0)
MODULE_CBRS_END()
