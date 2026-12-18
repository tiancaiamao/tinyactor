/* vm_oom_report_*（'oom 报告缓冲，§5.8）的直证：按整行截断。
 *
 * 夹具里造不出 > 8 KiB 的报告 —— 真写进缓冲的两段文本在最坏情况下也只有
 * 5.3 KiB 左右（崩溃行缓冲 4 KiB + 堆直方图 1 header + 6 类型 + 5 最大对象），
 * 所以 TA 层看不到 truncated:true。这里直接调薄入口，把「写满 8 KiB 按行截、
 * 绝不截在半行里、截过之后不再拼」这三条摆出来。
 *
 * 判据全部是 vm_oom_report_read 的返回值与固定字节串，不依赖任何环境。
 *
 * Build（在仓库根，tavm 的对象已经编好；run_inspect_tests.sh 就是这么跑的）:
 *   cc -Wall -Wextra -std=c99 -O2 -I. -o /tmp/oom_report_test \
 *      test/inspect/oom_report_test.c src/[a-z]*.o -lpthread -ldl -lm
 *
 * Expect: exit 0 + "oom-report ok"（任一判据不符 → exit 1 + 明细）。
 */
#include "ta.h"
#include <stdio.h>
#include <string.h>
#include <time.h>

static int g_bad = 0;

static void check(const char *what, long long got, long long want) {
    if (got != want) {
        printf("FAIL %s: got %lld want %lld\n", what, got, want);
        g_bad++;
    }
}

/* 造 lines 行、每行恰好 width 字节（末字节是换行）的文本。 */
static void fill_lines(char *buf, int lines, int width) {
    for (int i = 0; i < lines; i++) {
        int off = i * width;
        memset(buf + off, 'a' + (i % 26), (size_t)(width - 1));
        buf[off + width - 1] = '\n';
    }
}

int main(void) {
    VM *vm = vm_new();
    if (vm == NULL) {
        printf("FAIL vm_new\n");
        return 1;
    }
    static char out[TA_OOM_REPORT_MAX + 64];
    static char big[TA_OOM_REPORT_MAX + 256];
    const int cap = (int)sizeof out;
    int64_t ts = -1;
    int tr = -1;
    const int W = 16; /* 一行 16 字节 */

    /* 1) 全新 VM：还没写过 ⇒ 0 字节、ts 0、未截断（读点靠 0 判「没发生过」）。 */
    int n = vm_oom_report_read(vm, out, cap, &ts, &tr);
    check("fresh.len", n, 0);
    check("fresh.ts", (long long)ts, 0);
    check("fresh.truncated", tr, 0);

    /* 2) reset + 三段 append（'oom 收场就是「reset 一次、每段 append 一次」）：
     *    读回逐字节相同；ts 是墙上钟毫秒（与 time() 同源）。 */
    const char *a1 = "** CRASH pid 1 (x): 'oom\n";
    const char *a2 = "arena walk: 1.0 KiB in 2 objects\n";
    const char *a3 = "  string 1234 B 1 obj\n";
    vm_oom_report_reset(vm);
    vm_oom_report_append(vm, a1, (int)strlen(a1));
    vm_oom_report_append(vm, a2, (int)strlen(a2));
    vm_oom_report_append(vm, a3, (int)strlen(a3));
    char exp[256];
    int elen = snprintf(exp, sizeof exp, "%s%s%s", a1, a2, a3);
    n = vm_oom_report_read(vm, out, cap, &ts, &tr);
    check("join.len", n, elen);
    check("join.bytes", memcmp(out, exp, (size_t)elen) == 0, 1);
    check("join.truncated", tr, 0);
    long long now_ms = (long long)time(NULL) * 1000;
    check("join.ts_sane", ts > 0 && ts <= now_ms + 1000 && ts > now_ms - 60000, 1);

    /* 3) 满容量但不超：恰好 TA_OOM_REPORT_MAX 字节的整行文本 ⇒ 不算截断
     *    （off-by-one：`len > room` 而不是 `>=`）。 */
    vm_oom_report_reset(vm);
    const int L = TA_OOM_REPORT_MAX / W;
    fill_lines(big, L, W);
    vm_oom_report_append(vm, big, TA_OOM_REPORT_MAX);
    n = vm_oom_report_read(vm, out, cap, &ts, &tr);
    check("full.len", n, TA_OOM_REPORT_MAX);
    check("full.truncated", tr, 0);
    check("full.bytes", memcmp(out, big, (size_t)TA_OOM_REPORT_MAX) == 0, 1);

    /* 4) room = 0：装不下任何一行 ⇒ 只标截断，已存的文本一个字节不动。 */
    vm_oom_report_append(vm, "tail line\n", 10);
    n = vm_oom_report_read(vm, out, cap, &ts, &tr);
    check("noroom.len", n, TA_OOM_REPORT_MAX);
    check("noroom.truncated", tr, 1);
    check("noroom.bytes", memcmp(out, big, (size_t)TA_OOM_REPORT_MAX) == 0, 1);

    /* 5) 截过之后的一切 append 一律丢掉（中间缺一段的拼接比干脆截断更难解释）。 */
    vm_oom_report_append(vm, "another line\n", 13);
    n = vm_oom_report_read(vm, out, cap, &ts, &tr);
    check("after.len", n, TA_OOM_REPORT_MAX);
    check("after.bytes", memcmp(out, big, (size_t)TA_OOM_REPORT_MAX) == 0, 1);

    /* 6) 按行截：room 里只有半行 ⇒ 退到 room 内最后一个 '\n'，报告以整行结尾。 */
    vm_oom_report_reset(vm);
    const int A = TA_OOM_REPORT_MAX - W; /* 8176 = 511 整行，room 剩 16 */
    fill_lines(big, A / W, W);
    vm_oom_report_append(vm, big, A);
    fill_lines(big + A, 5, 12); /* 第二段行宽 12：16 字节的 room 只装得下 1 整行 */
    vm_oom_report_append(vm, big + A, 60);
    n = vm_oom_report_read(vm, out, cap, &ts, &tr);
    check("cut.len", n, A + 12);
    check("cut.truncated", tr, 1);
    check("cut.ends_line", out[n - 1] == '\n', 1);
    check("cut.bytes", memcmp(out, big, (size_t)(A + 12)) == 0, 1);

    /* 7) room 里一个 '\n' 都没有：只标截断，之前那份文本原样留着（不许截在半行）。 */
    vm_oom_report_reset(vm);
    fill_lines(big, 500, W); /* 8000 B 整行 */
    vm_oom_report_append(vm, big, 8000);
    memset(big + 8000, 'x', 400); /* room 只剩 192，且这 400 B 里没有换行 */
    vm_oom_report_append(vm, big + 8000, 400);
    n = vm_oom_report_read(vm, out, cap, &ts, &tr);
    check("nonl.len", n, 8000);
    check("nonl.truncated", tr, 1);
    check("nonl.bytes", memcmp(out, big, 8000) == 0, 1);
    vm_oom_report_append(vm, "late\n", 5);
    n = vm_oom_report_read(vm, out, cap, &ts, &tr);
    check("nonl.late_len", n, 8000);

    /* 8) 读的 cap 生效：调用者的缓冲比自己要的短时只给 cap 字节。 */
    n = vm_oom_report_read(vm, out, 100, &ts, &tr);
    check("cap.len", n, 100);

    /* 9) 下一位死者：reset 清掉上一份（只留最近一份，truncated 也跟着复位）。 */
    vm_oom_report_reset(vm);
    vm_oom_report_append(vm, "second\n", 7);
    n = vm_oom_report_read(vm, out, cap, &ts, &tr);
    check("second.len", n, 7);
    check("second.truncated", tr, 0);
    check("second.bytes", memcmp(out, "second\n", 7) == 0, 1);

    vm_free(vm);
    if (g_bad == 0)
        printf("oom-report ok\n");
    return g_bad == 0 ? 0 : 1;
}