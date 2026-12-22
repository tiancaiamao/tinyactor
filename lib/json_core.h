/* json_core.h — JSON 转义 + UTF-8 序列长度的单一来源（issue #672）。
 *
 * 转义语义全项目只此一份：lib/json.c（json.write 的 escape）、src/prof.c
 *（speedscope 帧名）、lib/inspect.c（服务回包）都 include 本头文件，static
 * 函数直接编进各消费方 —— 不设独立 dylib：inspect.dylib 与 json.dylib 都是
 * 懒加载，前者的符号解析不等后者装载，独立库会引入装载顺序 hazard。
 * 头文件 + static 与 ta_inline.h / lib/io_fd.h 同款。
 *
 * 转义策略（§5.5）：`"` `\` 出转义；\n \r \t \b \f 出短形式；其余 < 0x20
 * 出 \u00XX；非法 UTF-8 字节换 '?'，合法非 ASCII 序列原样透传。
 * 非法 UTF-8 的 '?' 是三处共用的语义（prof.c 原先只转 " \ 的弱版本因此
 * 被替换；json.write 原先不验证直接透传，统一后改为 '?' —— 唯一的可见
 * 语义变化，见 lib/json.ta 头注释）。
 *
 * 约束：无模块级状态；输出经回调 sink，各消费方配自己的落地函数
 *（InspectBuf / FILE* / json.c 的增长缓冲）。 */

#ifndef TA_JSON_CORE_H
#define TA_JSON_CORE_H

#include <stddef.h>

/* 合法 UTF-8 序列长度（1..4），非法返回 0。用于输出端的「非法 UTF-8 换 ?」，
 * 保证 JSON 永远不用把半截序列原样吐出去。 */
static int jc_utf8_seq_len(const unsigned char *s, int n) {
    if (n <= 0)
        return 0;
    unsigned char c = s[0];
    if (c < 0x80)
        return 1;
    int need;
    unsigned char lo = 0x80, hi = 0xBF;
    if (c >= 0xC2 && c <= 0xDF) {
        need = 2;
    } else if (c == 0xE0) {
        need = 3;
        lo = 0xA0;
    } else if (c >= 0xE1 && c <= 0xEC) {
        need = 3;
    } else if (c == 0xED) {
        need = 3;
        hi = 0x9F;
    } else if (c >= 0xEE && c <= 0xEF) {
        need = 3;
    } else if (c == 0xF0) {
        need = 4;
        lo = 0x90;
    } else if (c >= 0xF1 && c <= 0xF3) {
        need = 4;
    } else if (c == 0xF4) {
        need = 4;
        hi = 0x8F;
    } else {
        return 0;
    }
    if (n < need)
        return 0;
    if (s[1] < lo || s[1] > hi)
        return 0;
    for (int i = 2; i < need; i++)
        if (s[i] < 0x80 || s[i] > 0xBF)
            return 0;
    return need;
}

/* 输出落地：向 ctx 追加 s 的前 n 字节。失败由 ctx 自记（如 InspectBuf.bad），
 * 本层不回报 —— 边界处调用方统一查一次。 */
typedef void (*jc_sink)(void *ctx, const char *s, int n);

/* JSON 字符串转义（含首尾引号）。 */
static void jc_json_string(jc_sink put, void *ctx, const char *s, int n) {
    static const char hex[] = "0123456789abcdef";
    put(ctx, "\"", 1);
    for (int i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
        case '"':
            put(ctx, "\\\"", 2);
            break;
        case '\\':
            put(ctx, "\\\\", 2);
            break;
        case '\n':
            put(ctx, "\\n", 2);
            break;
        case '\r':
            put(ctx, "\\r", 2);
            break;
        case '\t':
            put(ctx, "\\t", 2);
            break;
        case '\b':
            put(ctx, "\\b", 2);
            break;
        case '\f':
            put(ctx, "\\f", 2);
            break;
        default:
            if (c < 0x20) {
                char esc[6] = {'\\', 'u', '0', '0', 0, 0};
                esc[4] = hex[(c >> 4) & 0xf];
                esc[5] = hex[c & 0xf];
                put(ctx, esc, 6);
            } else if (c < 0x80) {
                put(ctx, (const char *)&c, 1);
            } else {
                int k = jc_utf8_seq_len((const unsigned char *)s + i, n - i);
                if (k > 0) {
                    put(ctx, s + i, k);
                    i += k - 1;
                } else {
                    put(ctx, "?", 1);
                }
            }
            break;
        }
    }
    put(ctx, "\"", 1);
}

#endif /* TA_JSON_CORE_H */
