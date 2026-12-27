/* fsg_order.h - which group a film belongs to, and the order of the shelf.
 *
 * FIO_FindFirstEx returns the films in the order of the card's directory, so
 * they used to be mixed. The shelf now goes group by group and, inside a group,
 * by name with numbers compared as numbers (Ektar 25 before Ektar 100).
 *
 * The group comes from the film's name and the BRAND= line of its .REC file.
 * A GROUP=<number> line in the .REC file overrides it. No ML calls in here:
 * tools/host_tests/test_fsgui_order.c runs this file on a computer.
 */
#ifndef FSG_ORDER_H
#define FSG_ORDER_H

enum {
    FSG_GRP_KODAK_NEG = 0,
    FSG_GRP_KODAK_SLIDE,
    FSG_GRP_FUJI_NEG,
    FSG_GRP_FUJI_SLIDE,
    FSG_GRP_FUJI_SIM,
    FSG_GRP_CINE,
    FSG_GRP_BW,
    FSG_GRP_LOOK,
    FSG_GRP_COUNT
};

static const char *const fsg_group_names[FSG_GRP_COUNT] = {
    "KODAK NEGATIVE", "KODAK SLIDE", "FUJI NEGATIVE", "FUJI SLIDE",
    "FUJI DIGITAL", "CINEMA", "BLACK & WHITE", "CUSTOM LOOKS",
};

static inline char fsg_lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
}

/* 1 if `hay` contains one of the words in `list` ("a|b|c", lower case). */
static inline int fsg_has_any(const char *hay, const char *list)
{
    while (*list)
    {
        int n = 0, i, j;
        while (list[n] && list[n] != '|') n++;
        for (i = 0; hay[i]; i++)
        {
            for (j = 0; j < n && hay[i + j] && fsg_lower(hay[i + j]) == list[j]; j++) { }
            if (n && j == n) return 1;
        }
        list += n;
        if (*list == '|') list++;
    }
    return 0;
}

static inline int fsg_film_group(const char *name, const char *brand)
{
    if (fsg_has_any(brand, "ilford") ||
        fsg_has_any(name, "acros|hp5|xp2|fp4|delta|tri-x|plus-x|double-x|t-max|tmax|b&w|mono"))
        return FSG_GRP_BW;
    if (fsg_has_any(brand, "cinestill") ||
        fsg_has_any(name, "cinestill|vision3|tungsten|50d|250d|200t|500t|800t|64t"))
        return FSG_GRP_CINE;
    if (fsg_has_any(brand, "fuji") || fsg_has_any(name, "fuji"))
    {
        if (fsg_has_any(name, "classic|nostalgic|eterna|reala ace|velvia vivid|pro neg|astia soft"))
            return FSG_GRP_FUJI_SIM;
        return fsg_has_any(name, "velvia|provia|astia") ? FSG_GRP_FUJI_SLIDE
                                                        : FSG_GRP_FUJI_NEG;
    }
    if (fsg_has_any(brand, "kodak") || fsg_has_any(name, "kodak|kodachrome"))
        return fsg_has_any(name, "ektachrome|kodachrome|elite chrome")
                   ? FSG_GRP_KODAK_SLIDE : FSG_GRP_KODAK_NEG;
    return FSG_GRP_LOOK;
}

/* Like strcmp without case, but digits count as one number. */
static inline int fsg_name_cmp(const char *a, const char *b)
{
    while (*a && *b)
    {
        if (*a >= '0' && *a <= '9' && *b >= '0' && *b <= '9')
        {
            unsigned na = 0, nb = 0;
            while (*a >= '0' && *a <= '9') na = na * 10u + (unsigned)(*a++ - '0');
            while (*b >= '0' && *b <= '9') nb = nb * 10u + (unsigned)(*b++ - '0');
            if (na != nb) return (na < nb) ? -1 : 1;
            continue;
        }
        if (fsg_lower(*a) != fsg_lower(*b))
            return (fsg_lower(*a) < fsg_lower(*b)) ? -1 : 1;
        a++;
        b++;
    }
    return *a ? 1 : *b ? -1 : 0;
}

/* First film of the next (dir > 0) or previous (dir < 0) group, with wrap.
 * `grp` holds the group of each of the `count` films, already in shelf order. */
static inline int fsg_group_step(const unsigned char *grp, int count, int cur, int dir)
{
    int i = cur, n;
    if (count <= 0 || cur < 0 || cur >= count) return 0;
    for (n = 0; n < count && grp[i] == grp[cur]; n++)
        i = (dir > 0) ? (i + 1) % count : (i + count - 1) % count;
    if (n == count) return cur;                 /* only one group */
    while (i > 0 && grp[i - 1] == grp[i]) i--;  /* to the group's first film */
    return i;
}

/* `step` cards on from `cur` on a ring of n cards. */
static inline int fsg_ring_step(int cur, int step, int n)
{
    if (n <= 0) return 0;
    cur = (cur + step) % n;
    return (cur < 0) ? cur + n : cur;
}

/* The place on the ring that is the same card as `pos` but nearest to `target`
 * (both in 1/65536 card), so that the strip takes the short way round. */
static inline int fsg_ring_near(int pos, int target, int n)
{
    int ring = n * 65536;
    if (n <= 0) return target;
    while (pos - target > ring / 2) pos -= ring;
    while (target - pos > ring / 2) pos += ring;
    return pos;
}

#endif /* FSG_ORDER_H */
