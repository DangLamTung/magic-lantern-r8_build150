/* fsg_userlook.h - the white balance the user had before a film changed it.
 *
 * A film sets the Picture Style and, by its .REC, the white balance. Both stay in the
 * camera after a restart. These rules decide whose white balance the camera shows and
 * what to send. No ML calls in here: tools/host_tests/test_fsgui_userlook.c runs this
 * file on a computer.
 */
#ifndef FSG_USERLOOK_H
#define FSG_USERLOOK_H

#define FSG_CANON_WB_KELVIN 9

/* A white balance as the camera's properties hold it. */
typedef struct {
    int known;
    int mode;       /* Canon's WB_* number */
    int kelvin;
    int ba;
    int gm;
} fsg_cam_wb_t;

typedef struct {
    fsg_cam_wb_t user;      /* without a film */
    fsg_cam_wb_t film;      /* what the film (or the user, for this film) set */
    int          style;     /* Picture Style without a film, 0 = not known */
} fsg_userlook_t;

static inline int fsg_same_wb(const fsg_cam_wb_t *a, const fsg_cam_wb_t *b)
{
    return a->known && b->known && a->mode == b->mode && a->ba == b->ba && a->gm == b->gm &&
           (a->mode != FSG_CANON_WB_KELVIN || a->kelvin == b->kelvin);
}

/* Before a film is applied: a white balance that no film has set is the user's. */
static inline void fsg_userlook_before(fsg_userlook_t *u, const fsg_cam_wb_t *now)
{
    if (now->known && !fsg_same_wb(now, &u->film)) u->user = *now;
}

/* What a film sends. mode < 0: its .REC has no white balance, so it gets the user's and
 * not the one of the film before it. no_rec: not even a shift. */
static inline fsg_cam_wb_t fsg_userlook_film(fsg_userlook_t *u, int no_rec, int mode,
                                             int kelvin, int ba, int gm)
{
    fsg_cam_wb_t w = u->user;
    if (mode >= 0)
    {
        w.known = 1;
        w.mode = mode;
        w.kelvin = kelvin;
    }
    if (!no_rec || !w.known)
    {
        w.ba = ba;
        w.gm = gm;
    }
    u->film = w;
    return w;
}

/* No film any more. Returns 1 if u->user has to be sent: not when the user has chosen
 * another white balance after the film. */
static inline int fsg_userlook_off(fsg_userlook_t *u, const fsg_cam_wb_t *now)
{
    int send = u->user.known && (!now->known || fsg_same_wb(now, &u->film));
    u->film.known = 0;
    return send;
}

#endif /* FSG_USERLOOK_H */
