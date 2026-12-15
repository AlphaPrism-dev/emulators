/* fifo_test.c: random push/get/remove/reset sequences on the original and the counted PL330 MFIFO;
 * the logical contents (bytes + tags from head) and every return value must stay identical. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define g_malloc0(n) calloc(1, n)
#define PL330_FIFO_OK 0
#define PL330_FIFO_STALL 1
#define PL330_FIFO_ERR (-1)
#define PL330_FIFO_SELFTEST
#define PL330Fifo OldFifo
#define pl330_fifo_init o_init
#define pl330_fifo_inc o_inc
#define pl330_fifo_num_free o_free
#define pl330_fifo_push o_push
#define pl330_fifo_get o_get
#define pl330_fifo_reset o_reset
#define pl330_fifo_tag_count o_count
#define pl330_fifo_tagged_remove o_remove
#define pl330_fifo_tag o_tag
#define pl330_fifo_has_tag o_has
#include "old_fifo.inc"
#undef PL330Fifo
#undef pl330_fifo_init
#undef pl330_fifo_inc
#undef pl330_fifo_num_free
#undef pl330_fifo_push
#undef pl330_fifo_get
#undef pl330_fifo_reset
#undef pl330_fifo_tag_count
#undef pl330_fifo_tagged_remove
#include "new_fifo.inc"
static void same(OldFifo *a, PL330Fifo *b)
{
    assert(a->num == b->num);
    for (uint32_t i = 0; i < a->num; i++) {
        uint32_t x = (a->head + i) % a->buf_size, y = (b->head + i) % b->buf_size;
        assert(a->buf[x] == b->buf[y] && a->tag[x] == b->tag[y]);
    }
}
int main(void)
{
    OldFifo a = {0}; PL330Fifo b = {0}; uint8_t in[128], o1[128], o2[128];
    o_init(&a, 4096); pl330_fifo_init(&b, 4096); srand(1);
    for (long it = 0; it < 2000000; it++) {
        int op = rand() % 100, len = 1 << (rand() % 5), tag = rand() % (it % 3 ? 2 : 8);
        for (int i = 0; i < len; i++) in[i] = rand();
        if (op < 48) assert(o_push(&a, in, len, tag) == pl330_fifo_push(&b, in, len, tag));
        else if (op < 97) { int r = o_get(&a, o1, len, tag); assert(r == pl330_fifo_get(&b, o2, len, tag));
                            if (r == PL330_FIFO_OK) assert(!memcmp(o1, o2, len)); }
        else if (op < 99) { o_remove(&a, tag); pl330_fifo_tagged_remove(&b, tag); }
        else if (!(rand() % 50)) { o_reset(&a); pl330_fifo_reset(&b); }
        same(&a, &b);
        if (!(it % 9973)) { pl330_fifo_post_load(&b, 1); for (int t = 0; t < 8; t++) assert(pl330_fifo_tag_count(&b, t) == o_count(&a, t)); }
    }
    puts("fifo_test: 2000000 random operations, identical");
    return 0;
}
