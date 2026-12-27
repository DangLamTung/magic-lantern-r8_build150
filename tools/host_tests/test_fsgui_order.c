/* Host test for the order of the film shelf (modules/fsgui/fsg_order.h).
 * gcc -O1 -Wall -Wextra -fsanitize=address,undefined tools/host_tests/test_fsgui_order.c */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../../modules/fsgui/fsg_order.h"

static const struct { const char *name, *brand; int group; } film[] = {
    { "Kodak Portra 400", "KODAK", FSG_GRP_KODAK_NEG },
    { "Kodak Aerocolor IV 125", "KODAK", FSG_GRP_KODAK_NEG },
    { "Kodak Ektar 25", "KODAK", FSG_GRP_KODAK_NEG },
    { "Kodak Ektachrome E100", "KODAK", FSG_GRP_KODAK_SLIDE },
    { "Kodachrome 64", "KODAK", FSG_GRP_KODAK_SLIDE },
    { "Kodak Double-X 5222", "KODAK", FSG_GRP_BW },
    { "Kodak Plus-X 125", "KODAK", FSG_GRP_BW },
    { "Kodak Tri-X B&W", "KODAK", FSG_GRP_BW },
    { "Ilford XP2 Super 400", "ILFORD", FSG_GRP_BW },
    { "Fujifilm Acros 100", "FUJIFILM", FSG_GRP_BW },
    { "Fujicolor C200", "FUJIFILM", FSG_GRP_FUJI_NEG },
    { "Fuji Superia 400", "FUJIFILM", FSG_GRP_FUJI_NEG },
    { "Fujifilm Provia 100F", "FUJIFILM", FSG_GRP_FUJI_SLIDE },
    { "Fuji Velvia 50", "FUJIFILM", FSG_GRP_FUJI_SLIDE },
    { "Fuji Velvia Vivid", "FUJIFILM", FSG_GRP_FUJI_SIM },
    { "Fuji Classic Chrome", "FUJIFILM", FSG_GRP_FUJI_SIM },
    { "Fuji Reala ACE", "FUJIFILM", FSG_GRP_FUJI_SIM },
    { "CineStill 800T", "CINESTILL", FSG_GRP_CINE },
    { "Tungsten 64T", "KODAK", FSG_GRP_CINE },
    { "OM CC TEAL", "ML", FSG_GRP_LOOK },
    { "My preset", "", FSG_GRP_LOOK },
    { "Portra 400", "", FSG_GRP_LOOK },     /* no maker given anywhere */
};

int main(void)
{
    unsigned i;
    for (i = 0; i < sizeof film / sizeof film[0]; i++)
    {
        int g = fsg_film_group(film[i].name, film[i].brand);
        if (g != film[i].group)
            printf("%s: %s, expected %s\n", film[i].name, fsg_group_names[g],
                   fsg_group_names[film[i].group]);
        assert(g == film[i].group);
    }

    assert(fsg_name_cmp("Kodak Ektar 25", "Kodak Ektar 100") < 0);
    assert(fsg_name_cmp("Kodak Portra 160", "Kodak Portra 160NC") < 0);
    assert(fsg_name_cmp("Kodak Portra 160VC", "Kodak Portra 400") < 0);
    assert(fsg_name_cmp("kodak gold 200", "Kodak Gold 200") == 0);

    {
        const unsigned char g[] = { 0, 0, 0, 1, 2, 2, 7 };
        const unsigned char one[] = { 3, 3, 3 };
        assert(fsg_group_step(g, 7, 1, 1) == 3);
        assert(fsg_group_step(g, 7, 3, 1) == 4);
        assert(fsg_group_step(g, 7, 6, 1) == 0);
        assert(fsg_group_step(g, 7, 5, -1) == 3);
        assert(fsg_group_step(g, 7, 6, -1) == 4);
        assert(fsg_group_step(g, 7, 2, -1) == 6);
        assert(fsg_group_step(one, 3, 1, 1) == 1);
        assert(fsg_group_step(g, 0, 0, 1) == 0);

        /* the film bar's ring */
        assert(fsg_ring_step(0, -1, 43) == 42 && fsg_ring_step(42, 1, 43) == 0);
        assert(fsg_ring_step(5, 0, 43) == 5 && fsg_ring_step(1, -4, 2) == 1);
        assert(fsg_ring_step(0, -1, 0) == 0);
        /* from card 0 to card 42 is one step to the left, not 42 to the right */
        assert(fsg_ring_near(0, 42 * 65536, 43) == 43 * 65536);
        assert(fsg_ring_near(42 * 65536, 0, 43) == -65536);
        assert(fsg_ring_near(5 * 65536, 7 * 65536, 43) == 5 * 65536);
    }
    printf("film order: ok\n");
    return 0;
}
