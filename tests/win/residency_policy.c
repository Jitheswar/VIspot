/* Texture residency policy (shims/d3d12_xs/residency.h): tile pools and the
 * eviction choice. Pure logic; runs under the launcher like the other tests. */
#include <stdio.h>
#include "../../shims/d3d12_xs/residency.h"

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static void pools(void) {
    rz_pool p;
    CHECK(rz_pool_init(&p, 200, NULL));
    uint32_t a = rz_pool_alloc(&p, 64), b = rz_pool_alloc(&p, 70), c = rz_pool_alloc(&p, 66);
    CHECK(a == 0 && b == 64 && c == 134 && p.used == 200);
    CHECK(rz_pool_alloc(&p, 1) == UINT32_MAX);   /* full */
    rz_pool_release(&p, b, 70);
    CHECK(p.used == 130);
    CHECK(rz_pool_alloc(&p, 71) == UINT32_MAX);  /* hole is 70 */
    CHECK(rz_pool_alloc(&p, 30) == 64);           /* first fit inside the hole */
    CHECK(rz_pool_alloc(&p, 40) == 94);
    CHECK(rz_pool_alloc(&p, 1) == UINT32_MAX);
    rz_pool_release(&p, 0, 64);
    rz_pool_release(&p, 134, 66);
    CHECK(rz_pool_alloc(&p, 66) == 134);          /* the 64-tile hole at 0 is too small */
    CHECK(rz_pool_alloc(&p, 64) == 0);
    CHECK(p.used == 200);
    CHECK(rz_pool_alloc(&p, 0) == UINT32_MAX);
    rz_pool_free(&p);
}

static void evictions(void) {
    /* resident tiles = 10+20+30+40+50+60 = 210 */
    rz_entry e[6] = {
        {.last_used = 5, .tiles = 10, .resident = 1},
        {.last_used = 1, .tiles = 20, .resident = 1, .pinned = 1},     /* GPU-written: never */
        {.last_used = 2, .tiles = 30, .resident = 1},
        {.last_used = 2, .tiles = 40, .resident = 1, .reachable = 1},  /* bound now: never */
        {.last_used = 9, .tiles = 50, .resident = 1},                  /* too recent */
        {.last_used = 3, .tiles = 60, .resident = 0},                  /* not resident */
    };
    CHECK(rz_choose_evictions(e, 6, 150, 200, 10, 2) == 0);           /* under target */
    uint64_t freed = rz_choose_evictions(e, 6, 210, 180, 10, 2);
    CHECK(freed == 30 && e[2].evict && !e[0].evict);                  /* oldest first, stop when enough */
    freed = rz_choose_evictions(e, 6, 210, 100, 10, 2);
    CHECK(freed == 40 && e[2].evict && e[0].evict);                   /* all candidates; still over */
    CHECK(!e[1].evict && !e[3].evict && !e[4].evict && !e[5].evict);
    rz_entry tie[2] = {{.last_used = 1, .tiles = 5, .resident = 1}, {.last_used = 1, .tiles = 9, .resident = 1}};
    CHECK(rz_choose_evictions(tie, 2, 14, 6, 5, 1) == 9 && tie[1].evict && !tie[0].evict);
}

int main(void) {
    pools();
    evictions();
    if (!failures) printf("PASS residency policy\n");
    return failures != 0;
}
