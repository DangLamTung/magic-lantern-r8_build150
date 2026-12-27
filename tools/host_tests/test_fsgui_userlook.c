/* Host test for the user's white balance around films (modules/fsgui/fsg_userlook.h).
 * gcc -O1 -Wall -Wextra -fsanitize=address,undefined tools/host_tests/test_fsgui_userlook.c */
#include <assert.h>
#include <stdio.h>
#include "../../modules/fsgui/fsg_userlook.h"

static fsg_userlook_t u;
static fsg_cam_wb_t cam;            /* what the camera holds */

static int cam_is(int mode, int kelvin, int ba, int gm)
{
    return cam.mode == mode && (mode != 9 || cam.kelvin == kelvin) && cam.ba == ba && cam.gm == gm;
}

static void film(int no_rec, int mode, int kelvin, int ba, int gm)
{
    fsg_cam_wb_t w;
    fsg_userlook_before(&u, &cam);
    w = fsg_userlook_film(&u, no_rec, mode, kelvin, ba, gm);
    if (w.known) cam = w;
}

static void off(void)
{
    if (fsg_userlook_off(&u, &cam)) cam = u.user;
}

int main(void)
{
    cam = (fsg_cam_wb_t) { 1, 8, 0, 3, 0 };             /* the user: Shade, A3 */

    film(0, 9, 5500, 0, 0);     assert(cam_is(9, 5500, 0, 0));
    film(0, 3, 0, -1, 2);       assert(cam_is(3, 0, -1, 2));
    film(0, -1, 0, 1, 0);       assert(cam_is(8, 0, 1, 0));     /* no WB in the .REC */
    film(1, -1, 0, 0, 0);       assert(cam_is(8, 0, 3, 0));     /* no .REC at all */
    film(0, 9, 3200, 0, 0);
    off();                      assert(cam_is(8, 0, 3, 0));
    off();                      assert(cam_is(8, 0, 3, 0));

    film(0, 9, 5500, 0, 0);     /* then the user picks Cloudy in Canon's menu */
    cam = (fsg_cam_wb_t) { 1, 2, 5500, 0, 0 };
    off();                      assert(cam_is(2, 0, 0, 0));
    film(0, 9, 5500, 0, 0);
    off();                      assert(cam_is(2, 0, 0, 0));

    film(0, 9, 5500, 0, 0);     /* a change on the film's WB tab belongs to the film */
    cam = u.film = (fsg_cam_wb_t) { 1, 9, 6000, 2, 0 };
    film(0, 3, 0, 0, 0);
    off();                      assert(cam_is(2, 0, 0, 0));

    cam = (fsg_cam_wb_t) { 1, 6, 0, 0, 0 };             /* custom WB comes back too */
    film(0, 1, 0, 0, 0);
    off();                      assert(cam_is(6, 0, 0, 0));

    u = (fsg_userlook_t) { 0 }; /* the camera could not be read: only the film's own */
    cam.known = 0;
    film(0, 9, 5500, 1, 1);     assert(cam_is(9, 5500, 1, 1));

    printf("film white balance: ok\n");
    return 0;
}
