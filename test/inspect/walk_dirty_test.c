/* heap_walk_hist 遇到「半成品堆」时的取证（§6：walker 遇脏即 break）。
 *
 * 夹具里造不出「arena 里只有半个对象」——正常执行的 actor 的堆永远是完整
 * 对象序列。所以这里在 C 层直接摆一个 Proc：先正常分配三个 string 并走一遍
 * 干净堆（拿对象真实的 offset/size），再把 p->heap_ptr 砍进对象中间
 * （off+sz > heap_ptr）、或把某个对象的 type 写成越界值，看 walker 是不是
 *
 *   - 只数到脏点之前的那一段（不读越界、不改 heap_ptr），
 *   - 置 *out_truncated（不报错：崩溃现场本来就只有半截堆），
 *   - 预算（max_objs / max_bytes）任一到就停，同样置 truncated。
 *
 * 这几个判据就是 heap.objects 的 truncated:true 与 gc_heap_report 的
 * 「arena walk」在同一份 walker 上的出口 —— 薄壳不另写一份循环。
 *
 * 期望值全部来自干净堆那一趟的实测（不假设分配顺序、不写死对象大小）。
 *
 * Build（在仓库根，tavm 的对象已经编好；run_inspect_tests.sh 就是这么跑的）:
 *   cc -Wall -Wextra -std=c99 -O2 -I. -o /tmp/walk_dirty_test \
 *      test/inspect/walk_dirty_test.c src/[a-z]*.o -lpthread
 * 少 openssl 的平台再加 -lssl -lcrypto。
 *
 * Expect: exit 0 + "walk-dirty ok"（任一判据不符 → exit 1 + 明细）。
 */
#include "ta.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_bad = 0;

static void check(const char *what, int ok, long long got, long long want) {
    if (!ok) {
        printf("FAIL %s: got %lld want %lld\n", what, got, want);
        g_bad++;
    }
}

/* 干净堆那一趟抓下来的对象（off 升序的下标不重要：判据只用 off/size）。 */
#define MAXROW 8
static HeapTop g_rows[MAXROW];
static int g_n = 0;

/* 整段落在 limit 以下（off + size <= limit）的对象数 / 字节数。 */
static void below(long long limit, int *cnt, long long *bytes) {
    *cnt = 0;
    *bytes = 0;
    for (int i = 0; i < g_n; i++) {
        if ((long long)g_rows[i].off + g_rows[i].size <= limit) {
            (*cnt)++;
            *bytes += g_rows[i].size;
        }
    }
}

/* 起点在 off 以下的对象数 / 字节数（脏对象自己不算）。 */
static void starting_below(int off, int *cnt, long long *bytes) {
    *cnt = 0;
    *bytes = 0;
    for (int i = 0; i < g_n; i++) {
        if (g_rows[i].off < off) {
            (*cnt)++;
            *bytes += g_rows[i].size;
        }
    }
}

/* 堆里最小（下标最小）的对象的 offset。 */
static int first_off(void) {
    int m = g_rows[0].off;
    for (int i = 1; i < g_n; i++)
        if (g_rows[i].off < m)
            m = g_rows[i].off;
    return m;
}

int main(void) {
    VM *vm = vm_new();
    Proc *p = proc_new(vm);
    /* 1 MiB 的 arena：三个小对象离 GC 差得远 ⇒ 整段没有搬运，偏移稳定。
     * 值一律 proc_push 到 p->sp（GC 只追那条栈）—— 不 root 的话前一个对象
     * 会被当成垃圾收走。 */
    uint8_t *mem = calloc(1, 1 << 20);
    if (mem == NULL)
        return 1;
    proc_set_mem(p, mem, 1 << 20);

    const char *body[3] = {"aaaa", "bbbbbbbb", "cccc"};
    for (int i = 0; i < 3; i++)
        proc_push(p, val_string(p, body[i], (int)strlen(body[i])));

    HeapBucket hist[HEAP_TUPLE];
    HeapTop top[MAXROW];
    int trunc = -1;
    const int tail = p->heap_ptr; /* 三个对象的分配大小之和 */

    /* 1) 干净堆：三个对象全数到，字节数就是 heap_ptr，榜里有它们三个。 */
    int n = heap_walk_hist(p, hist, MAXROW, top, 0, 0, &trunc);
    g_n = n;
    for (int i = 0; i < n && i < MAXROW; i++)
        g_rows[i] = top[i];
    long long sum = 0;
    for (int i = 0; i < n; i++)
        sum += top[i].size;
    check("clean.truncated", trunc == 0, trunc, 0);
    check("clean.objects", hist[HEAP_STRING - 1].objs == 3, hist[HEAP_STRING - 1].objs, 3);
    check("clean.bytes", hist[HEAP_STRING - 1].bytes == tail, hist[HEAP_STRING - 1].bytes, tail);
    check("clean.top_n", n == 3, n, 3);
    check("clean.top_sum", sum == tail, sum, tail);
    /* 榜是降序的：每一格都不比后一格小。 */
    for (int i = 1; i < n; i++)
        check("clean.top_desc", top[i - 1].size >= top[i].size, top[i - 1].size, top[i].size);
    /* preview 是某一个对象的正文前缀（这里三个正文都可打印）。 */
    int pv = 0;
    for (int i = 0; i < n; i++)
        for (int j = 0; j < 3; j++)
            if (strcmp(top[i].preview, body[j]) == 0)
                pv++;
    check("clean.preview", pv > 0, pv, 1);

    /* 2) heap_ptr 停在最后一个对象中间 ⇒ 只数到整段落在它以下的那几个。 */
    const int cut = tail - 5;
    int cut_n = 0;
    long long cut_b = 0;
    below(cut, &cut_n, &cut_b);
    check("cut.sanity", cut_n == 2, cut_n, 2); /* 夹具前提：真砍在中间 */
    p->heap_ptr = cut;
    n = heap_walk_hist(p, hist, MAXROW, top, 0, 0, &trunc);
    check("cut.truncated", trunc == 1, trunc, 1);
    check("cut.objects", hist[HEAP_STRING - 1].objs == cut_n, hist[HEAP_STRING - 1].objs, cut_n);
    check("cut.bytes", hist[HEAP_STRING - 1].bytes == cut_b, hist[HEAP_STRING - 1].bytes, cut_b);
    check("cut.heap_ptr_untouched", p->heap_ptr == cut, p->heap_ptr, cut);

    /* 3) type 越界（堆已经乱了）：把「起点最小的对象之后那个」的 type 写成
     * 0 ⇒ 只数到它前面的那些。 */
    p->heap_ptr = tail;
    const int first = first_off();
    int dirty_off = -1;
    for (int i = 0; i < g_n; i++)
        if (g_rows[i].off != first && (dirty_off < 0 || g_rows[i].off < dirty_off))
            dirty_off = g_rows[i].off;
    HeapHeader *dh = (HeapHeader *)(p->mem + dirty_off);
    uint8_t saved_type = dh->type;
    dh->type = 0;
    int dirty_n = 0;
    long long dirty_b = 0;
    starting_below(dirty_off, &dirty_n, &dirty_b);
    n = heap_walk_hist(p, hist, MAXROW, top, 0, 0, &trunc);
    check("dirty.truncated", trunc == 1, trunc, 1);
    check("dirty.objects", hist[HEAP_STRING - 1].objs == dirty_n, hist[HEAP_STRING - 1].objs,
          dirty_n);
    check("dirty.bytes", hist[HEAP_STRING - 1].bytes == dirty_b, hist[HEAP_STRING - 1].bytes,
          dirty_b);
    dh->type = saved_type;

    /* 4) 预算：对象数 / 字节数任一到就停，同样置 truncated（§5.8 的两条闸）。 */
    int one_n = 0;
    long long one_b = 0;
    starting_below(dirty_off, &one_n, &one_b); /* 预算 1 = 只看得到第一个 */
    n = heap_walk_hist(p, hist, MAXROW, top, 1, 0, &trunc);
    check("budget_objs.truncated", trunc == 1, trunc, 1);
    check("budget_objs.objects", hist[HEAP_STRING - 1].objs == one_n, hist[HEAP_STRING - 1].objs,
          one_n);
    n = heap_walk_hist(p, hist, MAXROW, top, 0, 1, &trunc);
    check("budget_bytes.truncated", trunc == 1, trunc, 1);
    check("budget_bytes.objects", hist[HEAP_STRING - 1].objs == one_n, hist[HEAP_STRING - 1].objs,
          one_n);
    /* 预算够用时不能误报。 */
    n = heap_walk_hist(p, hist, MAXROW, top, 3, tail, &trunc);
    check("budget_fits.truncated", trunc == 0, trunc, 0);
    check("budget_fits.objects", hist[HEAP_STRING - 1].objs == 3, hist[HEAP_STRING - 1].objs, 3);

    /* 5) 空 arena：不报错也不是 truncated（actor 还没分配过东西）。 */
    p->heap_ptr = 0;
    n = heap_walk_hist(p, hist, MAXROW, top, 0, 0, &trunc);
    check("empty.truncated", trunc == 0, trunc, 0);
    check("empty.objects", hist[HEAP_STRING - 1].objs == 0, hist[HEAP_STRING - 1].objs, 0);
    check("empty.top_n", n == 0, n, 0);

    if (g_bad == 0)
        printf("walk-dirty ok\n");
    free(mem);
    return g_bad == 0 ? 0 : 1;
}