/*
 * inspect — 运行时内省的懒 dylib 模块（JSON-RPC 2.0，一行一条）。
 *
 * 定位（docs/inspect-design.md §5.1.1）：VM 只出「拿得到数据」的函数与一个
 * 收场钩子；线程、socket、协议、JSON 编解码、TA 值与全部命令都在本模块。
 * 首次 inspect.* 引用时宿主 dlopen 并调 vm_load_self，注册下列 cfunc：
 *   inspect.serve(fd)       接管已连接 fd（清 O_NONBLOCK），0 / -1
 *   inspect.serve_unix(path) 同步建监听 socket 并起服务线程，0 / -1
 *   inspect.stop()           停服务线程并清理，永远 0（幂等）
 *   inspect.name(pid, s)    给 actor 起名（≤32 B，覆盖；无此 pid → -1）
 *   inspect.procs(off, lim) 槽下标分页枚举 pid → List(Int)（必须带页）
 *   inspect.proc_info(pid)  单个 actor 的元数据 alist；无此 pid → nil
 *   inspect.proc_stack(pid) 单个 actor 的调用栈 alist；无此 pid → nil
 * 后四个把 proc.list / proc.info / proc.stack 用的同一批 VM 层快照函数变成 TA 值。
 * serve / serve_unix 成功时向 VM 登记收场钩子（ta.h 的 inspect_stop_hook）；
 * 进程退出时 main.c 与 vm_free 各调一次，本模块的 stop 幂等所以安全。
 *
 * prof 四件套（§5.5/§5.6，P2-T5）：prof.start / prof.dump / prof.stop /
 * prof.status 只在 JSON-RPC 面，没有新的 cfunc。只有 prof.start 投请求
 * （vm->inspect_prof_req，fire-and-forget：回包不等于已武装，真状态用
 * prof.status 查）；prof.dump 与 prof.stop 由服务线程同步跑 ta.h 的
 * prof_dump_kinds（files 与 top 同一份快照）；prof.stop 是「停采」不是
 * 「终局」—— 不调 prof_finish，ProfState 留在 VM 里等进程自己收场。会话
 * 记账（kinds / 夹完的 alloc_sample_bytes / dir / base / 最近一轮 dump）
 * 是服务线程私有的，就住在 InspectState 里，别的线程不碰。
 *
 * 线程模型：一条专用 pthread 负责 accept / 读行 / 派发 / 写行（监听 fd 由
 * serve_unix 在自己的 cfunc 里同步建好：socket/unlink/bind/listen 都不是
 * 等待，返回值必须说真话）。
 * 它不是调度器池线程（tls_worker_slot == -1），进程退出漏斗不等它，所以
 * join 必须由收场钩子保证。服务线程不碰 Proc、不分配 GC 堆，只读 VM 的
 * 启动后不变字段（nworkers）与原子 stop。
 *
 * 协议（§5.5）：请求是一行 JSON-RPC 2.0 对象；`describe` 从方法表生成。
 * 错误码：未知方法 -32601、参数非法 -32602、畸形请求 -32603、运行时拒绝
 * -32000；VM 收场中（vm->stop != 0）拒绝表外的方法回 -32002，白名单只有
 * describe 与 oom.last（后者正是「人没了才 attach 上来的人」要问的）。通知
 * （无 id）不回包；id 原样回显（整数或字符串）。日志、trace、GC 记忆一律
 * 不碰（D9）。
 *
 * 状态只有一张按 VM* 查找的键表（照 lib/timer.c 的 g_timer_states 范式）：
 * 每个 VM 至多一个 InspectState——已有服务再 serve / serve_unix 返回 -1，
 * 不替换旧服务。
 */

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

#include "ta.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

/* 版本串与 `tavm --version` 同源：Makefile 的 inspect 规则从 TOOLCHAIN_VERSION
 * 注入；没注入（例如手工编译）时兜底 unknown，describe 仍返回非空字符串。 */
#ifndef TA_TOOLCHAIN_VERSION
#define TA_TOOLCHAIN_VERSION "unknown"
#endif

/* 一行请求的上限（§5.5）：1 MiB 缓冲，超长且无换行回 -32603 并断连接。 */
#define INSPECT_LINE_MAX (1024 * 1024)
/* JSON 嵌套深度上限：防御病态输入把 C 栈打穿（解析与摘要都只读请求信封）。 */
#define INSPECT_JSON_DEPTH_MAX 64

/* ---------------------------------------------------------------- 字节缓冲 */

/* 追加式输出缓冲。bad 一旦置位后续写入全是 no-op，调用方只在边界查一次。 */
typedef struct {
    char *data;
    int len;
    int cap;
    int bad;
} InspectBuf;

static void ibuf_put(InspectBuf *b, const char *s, int n) {
    if (b->bad || n <= 0)
        return;
    if (b->len + n + 1 > b->cap) {
        int cap = b->cap ? b->cap : 256;
        while (cap < b->len + n + 1)
            cap *= 2;
        char *nd = realloc(b->data, (size_t)cap);
        if (!nd) {
            b->bad = 1;
            return;
        }
        b->data = nd;
        b->cap = cap;
    }
    memcpy(b->data + b->len, s, (size_t)n);
    b->len += n;
    b->data[b->len] = '\0';
}

static void ibuf_puts(InspectBuf *b, const char *s) { ibuf_put(b, s, (int)strlen(s)); }

static void ibuf_free(InspectBuf *b) {
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
    b->bad = 0;
}

/* 合法 UTF-8 序列长度（1..4），非法返回 0。用于输出端的「非法 UTF-8 换 ?」，
 * 保证 JSON 永远不用把半截序列原样吐出去。 */
static int utf8_seq_len(const unsigned char *s, int n) {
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

/* JSON 字符串转义（§5.5）：`"` `\` 与控制字符转义；< 0x20 出 `\uXXXX`；
 * 坏 UTF-8 字节换成 `?`。summary 是中文，所以非 ASCII 合法序列原样透传。 */
static void ibuf_json_string(InspectBuf *b, const char *s, int n) {
    static const char hex[] = "0123456789abcdef";
    ibuf_put(b, "\"", 1);
    for (int i = 0; i < n && !b->bad; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
        case '"':
            ibuf_put(b, "\\\"", 2);
            break;
        case '\\':
            ibuf_put(b, "\\\\", 2);
            break;
        case '\n':
            ibuf_put(b, "\\n", 2);
            break;
        case '\r':
            ibuf_put(b, "\\r", 2);
            break;
        case '\t':
            ibuf_put(b, "\\t", 2);
            break;
        case '\b':
            ibuf_put(b, "\\b", 2);
            break;
        case '\f':
            ibuf_put(b, "\\f", 2);
            break;
        default:
            if (c < 0x20) {
                char esc[6] = {'\\', 'u', '0', '0', 0, 0};
                esc[4] = hex[(c >> 4) & 0xf];
                esc[5] = hex[c & 0xf];
                ibuf_put(b, esc, 6);
            } else if (c < 0x80) {
                ibuf_put(b, (const char *)&c, 1);
            } else {
                int k = utf8_seq_len((const unsigned char *)s + i, n - i);
                if (k > 0) {
                    ibuf_put(b, s + i, k);
                    i += k - 1;
                } else {
                    ibuf_put(b, "?", 1);
                }
            }
            break;
        }
    }
    ibuf_put(b, "\"", 1);
}

/* ------------------------------------------------------------ JSON 请求扫描 */

/* 只做「请求信封」这一侧的解码：完整扫描并校验 JSON 语法（字符串转义、
 * 数字语法、UTF-8、嵌套深度），捕获顶层 id / method / params 的原文 span。
 * params 的语义留给各方法 handler——P1-T1 只提前判它是不是对象（§5.5 边界）。 */
typedef struct {
    const char *s;
    int n;
    int pos;
} JParser;

static void jp_ws(JParser *p) {
    while (p->pos < p->n) {
        char c = p->s[p->pos];
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r')
            break;
        p->pos++;
    }
}

static int jp_hex4(JParser *p, unsigned *out) {
    if (p->pos + 4 > p->n)
        return -1;
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
        unsigned char c = (unsigned char)p->s[p->pos + i];
        v <<= 4;
        if (c >= '0' && c <= '9')
            v |= (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f')
            v |= (unsigned)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F')
            v |= (unsigned)(c - 'A' + 10);
        else
            return -1;
    }
    p->pos += 4;
    *out = v;
    return 0;
}

/* 校验一段原始字符串字面量（p->pos 指向开头引号），返回 1 表示成功（已含
 * JSON 转义合法性、控制字符拒绝、UTF-8 合法性）。 */
static int jp_scan_string(JParser *p) {
    if (p->pos >= p->n || p->s[p->pos] != '"')
        return -1;
    p->pos++;
    while (p->pos < p->n) {
        unsigned char c = (unsigned char)p->s[p->pos];
        if (c == '"') {
            p->pos++;
            return 0;
        }
        if (c < 0x20)
            return -1; /* 裸控制字符非法 */
        if (c == '\\') {
            p->pos++;
            if (p->pos >= p->n)
                return -1;
            char e = p->s[p->pos++];
            switch (e) {
            case '"':
            case '\\':
            case '/':
            case 'b':
            case 'f':
            case 'n':
            case 'r':
            case 't':
                break;
            case 'u': {
                unsigned u;
                if (jp_hex4(p, &u) != 0)
                    return -1;
                /* 高代理必须成对；孤立代理在编码端才变 ?，但请求里拒绝更严 */
                if (u >= 0xD800 && u <= 0xDBFF) {
                    if (p->pos + 2 > p->n || p->s[p->pos] != '\\' || p->s[p->pos + 1] != 'u')
                        return -1;
                    p->pos += 2;
                    unsigned lo;
                    if (jp_hex4(p, &lo) != 0 || lo < 0xDC00 || lo > 0xDFFF)
                        return -1;
                } else if (u >= 0xDC00 && u <= 0xDFFF) {
                    return -1;
                }
                break;
            }
            default:
                return -1;
            }
        } else if (c < 0x80) {
            p->pos++;
        } else {
            int k = utf8_seq_len((const unsigned char *)p->s + p->pos, p->n - p->pos);
            if (k <= 0)
                return -1;
            p->pos += k;
        }
    }
    return -1; /* 未闭合 */
}

static int jp_scan_number(JParser *p) {
    int start = p->pos;
    if (p->pos < p->n && p->s[p->pos] == '-')
        p->pos++;
    if (p->pos >= p->n)
        return -1;
    if (p->s[p->pos] == '0') {
        p->pos++;
    } else if (p->s[p->pos] >= '1' && p->s[p->pos] <= '9') {
        while (p->pos < p->n && p->s[p->pos] >= '0' && p->s[p->pos] <= '9')
            p->pos++;
    } else {
        return -1;
    }
    if (p->pos < p->n && p->s[p->pos] == '.') {
        p->pos++;
        if (p->pos >= p->n || p->s[p->pos] < '0' || p->s[p->pos] > '9')
            return -1;
        while (p->pos < p->n && p->s[p->pos] >= '0' && p->s[p->pos] <= '9')
            p->pos++;
    }
    if (p->pos < p->n && (p->s[p->pos] == 'e' || p->s[p->pos] == 'E')) {
        p->pos++;
        if (p->pos < p->n && (p->s[p->pos] == '+' || p->s[p->pos] == '-'))
            p->pos++;
        if (p->pos >= p->n || p->s[p->pos] < '0' || p->s[p->pos] > '9')
            return -1;
        while (p->pos < p->n && p->s[p->pos] >= '0' && p->s[p->pos] <= '9')
            p->pos++;
    }
    return p->pos > start ? 0 : -1;
}

static int jp_scan_literal(JParser *p, const char *lit) {
    int n = (int)strlen(lit);
    if (p->pos + n > p->n || memcmp(p->s + p->pos, lit, (size_t)n) != 0)
        return -1;
    p->pos += n;
    return 0;
}

static int jp_scan_value(JParser *p, int depth) {
    if (depth > INSPECT_JSON_DEPTH_MAX)
        return -1;
    jp_ws(p);
    if (p->pos >= p->n)
        return -1;
    char c = p->s[p->pos];
    if (c == '"')
        return jp_scan_string(p);
    if (c == '-' || (c >= '0' && c <= '9'))
        return jp_scan_number(p);
    if (c == 't')
        return jp_scan_literal(p, "true");
    if (c == 'f')
        return jp_scan_literal(p, "false");
    if (c == 'n')
        return jp_scan_literal(p, "null");
    if (c == '[') {
        p->pos++;
        jp_ws(p);
        if (p->pos < p->n && p->s[p->pos] == ']') {
            p->pos++;
            return 0;
        }
        for (;;) {
            if (jp_scan_value(p, depth + 1) != 0)
                return -1;
            jp_ws(p);
            if (p->pos >= p->n)
                return -1;
            if (p->s[p->pos] == ',') {
                p->pos++;
                continue;
            }
            if (p->s[p->pos] == ']') {
                p->pos++;
                return 0;
            }
            return -1;
        }
    }
    if (c == '{') {
        p->pos++;
        jp_ws(p);
        if (p->pos < p->n && p->s[p->pos] == '}') {
            p->pos++;
            return 0;
        }
        for (;;) {
            jp_ws(p);
            if (jp_scan_string(p) != 0)
                return -1;
            jp_ws(p);
            if (p->pos >= p->n || p->s[p->pos] != ':')
                return -1;
            p->pos++;
            if (jp_scan_value(p, depth + 1) != 0)
                return -1;
            jp_ws(p);
            if (p->pos >= p->n)
                return -1;
            if (p->s[p->pos] == ',') {
                p->pos++;
                continue;
            }
            if (p->s[p->pos] == '}') {
                p->pos++;
                return 0;
            }
            return -1;
        }
    }
    return -1;
}

static int hex_digit(unsigned char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

/* 把一段已通过扫描的字符串字面量解码进 dst（容量 cap，调用方留 NUL 位）。
 * 返回写入字节数（可能超过 cap 时返回 -1，表示「放不下」）；src[0] 是引号。
 * `\uXXXX` 编码成 UTF-8，代理对合并；结果里可以包含 NUL（由长度定界）。 */
static int json_decode_string(const char *src, int n, char *dst, int cap) {
    if (n < 2 || src[0] != '"' || src[n - 1] != '"')
        return -1;
    int i = 1, end = n - 1, out = 0;
    while (i < end) {
        unsigned char c = (unsigned char)src[i];
        unsigned unit = 0;
        if (c != '\\') {
            int k = utf8_seq_len((const unsigned char *)src + i, end - i);
            if (k <= 0)
                return -1;
            for (int j = 0; j < k; j++) {
                if (out >= cap)
                    return -1;
                dst[out++] = src[i + j];
            }
            i += k;
            continue;
        }
        i++;
        if (i >= end)
            return -1;
        char e = src[i++];
        switch (e) {
        case '"':
            unit = '"';
            break;
        case '\\':
            unit = '\\';
            break;
        case '/':
            unit = '/';
            break;
        case 'b':
            unit = '\b';
            break;
        case 'f':
            unit = '\f';
            break;
        case 'n':
            unit = '\n';
            break;
        case 'r':
            unit = '\r';
            break;
        case 't':
            unit = '\t';
            break;
        case 'u': {
            if (i + 4 > end)
                return -1;
            unsigned u = 0;
            for (int j = 0; j < 4; j++) {
                int h = hex_digit((unsigned char)src[i + j]);
                if (h < 0)
                    return -1;
                u = (u << 4) | (unsigned)h;
            }
            i += 4;
            if (u >= 0xDC00 && u <= 0xDFFF) {
                u = '?'; /* 孤立低代理：替换，不中断请求 */
            } else if (u >= 0xD800 && u <= 0xDBFF) {
                unsigned lo = 0;
                if (i + 6 <= end && src[i] == '\\' && src[i + 1] == 'u') {
                    for (int j = 0; j < 4; j++) {
                        int h = hex_digit((unsigned char)src[i + 2 + j]);
                        if (h < 0) {
                            lo = 0;
                            break;
                        }
                        lo = (lo << 4) | (unsigned)h;
                    }
                    if (lo >= 0xDC00 && lo <= 0xDFFF) {
                        i += 6;
                        u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
                    } else {
                        u = 0xFFFD;
                    }
                } else {
                    u = 0xFFFD;
                }
            }
            unit = u;
            break;
        }
        default:
            return -1;
        }
        if (e == 'u') {
            /* 编码成 UTF-8 */
            char enc[4];
            int k;
            if (unit >= 0xD800 && unit <= 0xDFFF) {
                enc[0] = (char)0xEF;
                enc[1] = (char)0xBF;
                enc[2] = (char)0xBD;
                k = 3;
            } else if (unit < 0x80) {
                enc[0] = (char)unit;
                k = 1;
            } else if (unit < 0x800) {
                enc[0] = (char)(0xC0 | (unit >> 6));
                enc[1] = (char)(0x80 | (unit & 0x3F));
                k = 2;
            } else if (unit < 0x10000) {
                enc[0] = (char)(0xE0 | (unit >> 12));
                enc[1] = (char)(0x80 | ((unit >> 6) & 0x3F));
                enc[2] = (char)(0x80 | (unit & 0x3F));
                k = 3;
            } else {
                enc[0] = (char)(0xF0 | (unit >> 18));
                enc[1] = (char)(0x80 | ((unit >> 12) & 0x3F));
                enc[2] = (char)(0x80 | ((unit >> 6) & 0x3F));
                enc[3] = (char)(0x80 | (unit & 0x3F));
                k = 4;
            }
            for (int j = 0; j < k; j++) {
                if (out >= cap)
                    return -1;
                dst[out++] = enc[j];
            }
        } else {
            if (out >= cap)
                return -1;
            dst[out++] = (char)unit;
        }
    }
    if (out < cap)
        dst[out] = '\0';
    return out;
}

/* -------------------------------------------------------------- 请求信封 */

typedef struct {
    int has_id;
    int id_bad;         /* id 存在但既不是整数也不是字符串 */
    const char *id_ptr; /* 原文 span（含引号或数字原文）：回显用 */
    int id_len;
    int has_method;
    int method_len; /* 解码后的名字长度；-1 = 缺字段/太长/解码失败（按未知方法） */
    char method[64];
    int has_params;
    const char *params_ptr;
    int params_len;
    int params_is_obj;
} InspectRequest;

/* 解析一行顶层 JSON 对象为请求信封。成功返回 0；语法错误/非对象返回 -1。 */
static int parse_request(const char *line, int n, InspectRequest *req) {
    memset(req, 0, sizeof *req);
    req->method_len = -1;
    req->params_ptr = line;
    JParser p = {line, n, 0};
    jp_ws(&p);
    if (p.pos >= p.n || p.s[p.pos] != '{')
        return -1;
    p.pos++;
    jp_ws(&p);
    if (p.pos < p.n && p.s[p.pos] == '}') {
        p.pos++;
    } else {
        for (;;) {
            jp_ws(&p);
            int kstart = p.pos;
            if (jp_scan_string(&p) != 0)
                return -1;
            int klen = p.pos - kstart;
            char key[16];
            int kl = json_decode_string(p.s + kstart, klen, key, (int)sizeof key - 1);
            jp_ws(&p);
            if (p.pos >= p.n || p.s[p.pos] != ':')
                return -1;
            p.pos++;
            jp_ws(&p);
            int vstart = p.pos;
            if (jp_scan_value(&p, 1) != 0)
                return -1;
            int vlen = p.pos - vstart;
            const char *v = p.s + vstart;
            if (kl == 2 && memcmp(key, "id", 2) == 0) {
                if (vlen >= 2 && v[0] == '"') {
                    req->has_id = 1;
                    req->id_bad = 0;
                    req->id_ptr = v;
                    req->id_len = vlen;
                } else if (v[0] == '-' || (v[0] >= '0' && v[0] <= '9')) {
                    int is_int = 1;
                    for (int i = 0; i < vlen; i++)
                        if (v[i] == '.' || v[i] == 'e' || v[i] == 'E')
                            is_int = 0;
                    if (is_int) {
                        req->has_id = 1;
                        req->id_bad = 0;
                        req->id_ptr = v;
                        req->id_len = vlen;
                    } else {
                        req->has_id = 1;
                        req->id_bad = 1;
                    }
                } else {
                    req->has_id = 1;
                    req->id_bad = 1;
                }
            } else if (kl == 6 && memcmp(key, "method", 6) == 0) {
                if (vlen >= 2 && v[0] == '"') {
                    req->has_method = 1;
                    int ml = json_decode_string(v, vlen, req->method, (int)sizeof req->method - 1);
                    if (ml >= 0)
                        req->method_len = ml;
                }
            } else if (kl == 6 && memcmp(key, "params", 6) == 0) {
                req->has_params = 1;
                req->params_ptr = v;
                req->params_len = vlen;
                req->params_is_obj = (v[0] == '{');
            }
            jp_ws(&p);
            if (p.pos >= p.n)
                return -1;
            if (p.s[p.pos] == ',') {
                p.pos++;
                continue;
            }
            if (p.s[p.pos] == '}') {
                p.pos++;
                break;
            }
            return -1;
        }
    }
    jp_ws(&p);
    return p.pos == p.n ? 0 : -1;
}

static int json_object_is_empty(const char *s, int n) {
    for (int i = 0; i < n; i++) {
        char c = s[i];
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r' && c != '{' && c != '}')
            return 0;
    }
    return 1;
}

/* params 的键名缓冲（params_find 用）。必须装得下最长的参数名
 * （"alloc_sample_bytes" = 18）。装不下的键名**不是**「没这个字段」：那种
 * params 由派发层的 params_keys_fit 整条 -32602 挡在 handler 之外，所以进到
 * 这里的 params 一定每个键名都解得开（下一个更长的参数名只要改这个数，
 * 漏改的症状是用户看得见的 -32602，不再是静默取缺省）。 */
#define INSPECT_PARAM_KEY_MAX 32

/* 从 params 对象里定位一个字段（§5.5 的参数都是扁平的）。返回 1 = 找到
 * （*val / *val_len 是值的原始 span），0 = 没这个字段（params 缺失/空对象），
 * -1 不用：调用方只在成功时看 span，信封语法已由 parse_request 校验过。 */
static int params_find(const char *s, int n, const char *key, const char **val, int *val_len) {
    if (n <= 0 || s[0] != '{')
        return 0;
    int klen = (int)strlen(key);
    JParser p = {s, n, 1};
    for (;;) {
        jp_ws(&p);
        if (p.pos >= p.n || p.s[p.pos] == '}')
            return 0;
        int kstart = p.pos;
        if (jp_scan_string(&p) != 0)
            return 0;
        /* 键名在派发层已经验过解得开（params_keys_fit）；这里 kl < 0 不可达，
         * 真发生了也只是 kl != klen ⇒ 不匹配，不会认错字段。 */
        char kname[INSPECT_PARAM_KEY_MAX];
        int kl = json_decode_string(p.s + kstart, p.pos - kstart, kname, (int)sizeof kname - 1);
        jp_ws(&p);
        if (p.pos >= p.n || p.s[p.pos] != ':')
            return 0;
        p.pos++;
        jp_ws(&p);
        int vstart = p.pos;
        if (jp_scan_value(&p, 1) != 0)
            return 0;
        if (kl == klen && memcmp(kname, key, (size_t)klen) == 0) {
            *val = p.s + vstart;
            *val_len = p.pos - vstart;
            return 1;
        }
        jp_ws(&p);
        if (p.pos >= p.n)
            return 0;
        if (p.s[p.pos] == ',') {
            p.pos++;
            continue;
        }
        return 0; /* '}'：信封语法已由 parse_request 校验过，这里只管找字段 */
    }
}

/* params 的键名都得解得开（§5.5 拒绝表）。params_find 按定长缓冲解键名，
 * 装不下的键它无从判断「这个键是不是我要的那个」—— 当「没这个字段」会让可选
 * 参数静默取缺省、必填参数回一条指错方向的 -32602（"alloc_sample_bytes" 就踩
 * 过一次）。所以派发层进来先把整份 params 的键名过一遍，有一个装不下就整条
 * -32602，不进 handler。语法（含转义合法性、UTF-8）已由 parse_request 校验过，
 * 这里只管键名长度。返回 1 = 所有键名都装得下（params 不是对象也算过）；0 = 有
 * 装不下的键。 */
static int params_keys_fit(const char *s, int n) {
    if (n <= 0 || s[0] != '{')
        return 1;
    JParser p = {s, n, 1};
    for (;;) {
        jp_ws(&p);
        if (p.pos >= p.n || p.s[p.pos] == '}')
            return 1;
        int kstart = p.pos;
        if (jp_scan_string(&p) != 0)
            return 1;
        char kname[INSPECT_PARAM_KEY_MAX];
        if (json_decode_string(p.s + kstart, p.pos - kstart, kname, (int)sizeof kname - 1) < 0)
            return 0;
        jp_ws(&p);
        if (p.pos >= p.n || p.s[p.pos] != ':')
            return 1;
        p.pos++;
        jp_ws(&p);
        if (jp_scan_value(&p, 1) != 0)
            return 1;
        jp_ws(&p);
        if (p.pos >= p.n)
            return 1;
        if (p.s[p.pos] == ',') {
            p.pos++;
            continue;
        }
        return 1; /* '}'（信封语法已由 parse_request 校验过，别的字节不会出现） */
    }
}

/* 取一个平坦整数字段。返回 1 = 取到；0 = 没有这个字段；-1 = 字段存在但不
 * 是整数（调用方回 -32602）。JSON 里 1.5 / 1e3 是 number 却不是整数，按 -1。 */
static int params_get_int(const char *s, int n, const char *key, int64_t *out) {
    const char *v = NULL;
    int vlen = 0;
    if (params_find(s, n, key, &v, &vlen) != 1)
        return 0;
    char num[24];
    if (vlen <= 0 || vlen >= (int)sizeof num)
        return -1;
    for (int i = 0; i < vlen; i++) {
        char c = v[i];
        if (i == 0 && c == '-')
            continue;
        if (c < '0' || c > '9')
            return -1;
    }
    memcpy(num, v, (size_t)vlen);
    num[vlen] = '\0';
    *out = strtoll(num, NULL, 10);
    return 1;
}

/* 取字符串字段，解码进 out（cap 含 NUL 位）。返回 1 = 取到；0 = 没这个字段；
 * -1 = 不是字符串或放不下（→ -32602）。 */
static int params_get_string(const char *s, int n, const char *key, char *out, int cap) {
    const char *v = NULL;
    int vlen = 0;
    if (params_find(s, n, key, &v, &vlen) != 1)
        return 0;
    if (vlen < 2 || v[0] != '"')
        return -1;
    return json_decode_string(v, vlen, out, cap - 1) < 0 ? -1 : 1;
}

/* 取布尔字段。返回 1 = 取到；0 = 没这个字段；-1 = 不是 true/false。 */
static int params_get_bool(const char *s, int n, const char *key, int *out) {
    const char *v = NULL;
    int vlen = 0;
    if (params_find(s, n, key, &v, &vlen) != 1)
        return 0;
    if (vlen == 4 && memcmp(v, "true", 4) == 0) {
        *out = 1;
        return 1;
    }
    if (vlen == 5 && memcmp(v, "false", 5) == 0) {
        *out = 0;
        return 1;
    }
    return -1;
}

/* 取一个「名字数组」字段 → 位图：每个元素过 lookup（词表只有一份，在各自
 * 的模块里），有不认得的名字整条 -1；空数组合法（mask = 0）。返回 1 = 取到；
 * 0 = 没这个字段；-1 = 不是数组 / 有不认得的名字（→ -32602）。
 * trace.groups 与 prof.start/prof.dump 的 kinds 共用这一个解析器（§5.5）。 */
static int params_get_name_mask(const char *s, int n, const char *key,
                                int (*lookup)(const char *, unsigned *), unsigned *mask) {
    const char *v = NULL;
    int vlen = 0;
    if (params_find(s, n, key, &v, &vlen) != 1)
        return 0;
    if (vlen < 2 || v[0] != '[')
        return -1;
    JParser p = {v, vlen, 0};
    jp_ws(&p);
    if (p.pos >= p.n || p.s[p.pos] != '[')
        return -1;
    p.pos++;
    unsigned m = 0;
    for (;;) {
        jp_ws(&p);
        if (p.pos >= p.n)
            return -1;
        if (p.s[p.pos] == ']') {
            p.pos++;
            break; /* 空数组：合法，mask 就是 0 */
        }
        int sstart = p.pos;
        if (jp_scan_string(&p) != 0)
            return -1;
        char name[32];
        if (json_decode_string(p.s + sstart, p.pos - sstart, name, (int)sizeof name - 1) < 0)
            return -1;
        unsigned bit = 0;
        if (!lookup(name, &bit))
            return -1;
        m |= bit;
        jp_ws(&p);
        if (p.pos >= p.n)
            return -1;
        if (p.s[p.pos] == ',') {
            p.pos++;
            continue;
        }
        if (p.s[p.pos] == ']') {
            p.pos++;
            break;
        }
        return -1;
    }
    *mask = m;
    return 1;
}

/* trace 的组名数组（§5.5）。词表只有一份（trace.c 的 trace_group_lookup）：
 * C 层 selector 对未知名返回 0 且被当成功（「业务事件名」），所以校验必须
 * 在这边做，否则 ["bogus"] 会静默通过（§5.5、场景 14）。 */
static int params_get_group_mask(const char *s, int n, const char *key, unsigned *mask) {
    return params_get_name_mask(s, n, key, trace_group_lookup, mask);
}

/* ------------------------------------------------- 服务状态（一个 VM 一份） */

/* 服务线程私有的记账（§5.6）。定义放在方法表前面：handler 的第一个参数就是
 * 它 —— prof 四件套要用它记的会话状态（kinds / dir / base / last_dump）。
 * 除了 vm 与两个 fd，全部字段只在服务线程上读写，不需要锁。 */
typedef struct InspectState {
    VM *vm;
    pthread_mutex_t lock;
    pthread_t thread;
    int thread_started;
    int stopping;
    int listen_fd;   /* serve_unix 在 cfunc 里建好的监听 fd；-1 = 无 */
    int conn_fd;     /* 当前连接 fd（accept 得到或 serve 接管）；-1 = 无 */
    char *sock_path; /* serve_unix 的路径；NULL = serve(fd) */
    /* prof 会话（§5.6）：只有 prof.* 四个方法读写，全在服务线程上。
     * prof_kinds == 0 = 还没有过 prof.start 会话（--profile / USR2 武装的进程）。 */
    int prof_kinds;
    int prof_sample_bytes; /* 上一次 prof.start 夹完并回显的那个值 */
    char *prof_dir;        /* prof.start 给的 dir 原文 */
    char *prof_base;       /* "<dir>/prof-live" */
    char *prof_last_dump;  /* 最近一轮 dump 的 {files,top} 原文（JSON 字面量） */
    struct InspectState *next;
} InspectState;

/* --------------------------------------------------------------- 方法表 */

/* 方法描述表是数据表（§5.5）：describe 的结果从这张表生成，加命令只加一行；
 * handler 负责方法本身的语义，信封/参数边界由派发层统一判。 */
typedef struct {
    const char *name;    /* JSON 里的方法名 */
    const char *side;    /* readonly / mutating / debug */
    const char *params;  /* 参数形状摘要（"{}" = 必须为空对象） */
    const char *summary; /* 给模型看的一句话说明（中文） */
    int (*handle)(InspectState *st, const char *params, int params_len, InspectBuf *out,
                  const char **err);
    int max_limit; /* 分页上限；0 = 不分页（describe 里只在 >0 时才出现这个字段） */
} InspectMethod;

static int inspect_method_describe(InspectState *st, const char *params, int params_len,
                                   InspectBuf *out, const char **err);
static int inspect_method_proc_list(InspectState *st, const char *params, int params_len,
                                    InspectBuf *out, const char **err);
static int inspect_method_proc_info(InspectState *st, const char *params, int params_len,
                                    InspectBuf *out, const char **err);
static int inspect_method_proc_stack(InspectState *st, const char *params, int params_len,
                                     InspectBuf *out, const char **err);
static int inspect_method_vm_dump(InspectState *st, const char *params, int params_len,
                                  InspectBuf *out, const char **err);
static int inspect_method_vm_stats(InspectState *st, const char *params, int params_len,
                                   InspectBuf *out, const char **err);
static int inspect_method_heap_stats(InspectState *st, const char *params, int params_len,
                                     InspectBuf *out, const char **err);
static int inspect_method_heap_objects(InspectState *st, const char *params, int params_len,
                                       InspectBuf *out, const char **err);
static int inspect_method_oom_last(InspectState *st, const char *params, int params_len,
                                   InspectBuf *out, const char **err);
static int inspect_method_trace_set(InspectState *st, const char *params, int params_len,
                                    InspectBuf *out, const char **err);
static int inspect_method_trace_groups(InspectState *st, const char *params, int params_len,
                                       InspectBuf *out, const char **err);
static int inspect_method_trace_status(InspectState *st, const char *params, int params_len,
                                       InspectBuf *out, const char **err);
static int inspect_method_prof_start(InspectState *st, const char *params, int params_len,
                                     InspectBuf *out, const char **err);
static int inspect_method_prof_dump(InspectState *st, const char *params, int params_len,
                                    InspectBuf *out, const char **err);
static int inspect_method_prof_stop(InspectState *st, const char *params, int params_len,
                                    InspectBuf *out, const char **err);
static int inspect_method_prof_status(InspectState *st, const char *params, int params_len,
                                      InspectBuf *out, const char **err);

/* proc.list 的分页口径（§5.5）：默认 100 行、上限 1000 行/页。上限存在的理由
 * 是锁：一页最多 1000 行 ⇒ 每行一次 p->mbox_lock 进出的上限也就是 1000。 */
#define INSPECT_PAGE_DEFAULT 100
#define INSPECT_PAGE_MAX 1000
/* vm.dump 每行还要多走一次栈（两次进锁 + 至多 64 帧），页上限压到 100：
 * 默认 20、上限 100（§5.5 的「vm.dump 带栈」那条）。 */
#define INSPECT_DUMP_DEFAULT 20
#define INSPECT_DUMP_MAX 100
/* heap.stats 的 top：默认 10、上限 100（§5.8）。heap.objects 的 top：默认 8，
 * 上限 32 = VM 层快照缓冲容量（ProcHeap.top）—— 夹住它才能「要 32 条就真有
 * 32 条」且不越界。 */
#define INSPECT_HEAP_STATS_TOP_DEFAULT 10
#define INSPECT_HEAP_STATS_TOP_MAX 100
#define INSPECT_HEAP_OBJECTS_TOP_DEFAULT 8
#define INSPECT_HEAP_OBJECTS_TOP_MAX VM_PROC_HEAP_TOP_MAX

static const InspectMethod inspect_methods[] = {
    {"describe", "readonly", "{}", "命令表（协议握手 + 自描述）", inspect_method_describe, 0},
    {"proc.list", "readonly", "{\"offset\":\"int?\",\"limit\":\"int?\"}",
     "按槽下标分页列出 actor（best-effort，不是一致快照；含 dead）", inspect_method_proc_list,
     INSPECT_PAGE_MAX},
    {"proc.info", "readonly", "{\"pid\":\"int\"}",
     "单个 actor 的元数据全量（best-effort；pin 不到的字段回 null）", inspect_method_proc_info, 0},
    {"proc.stack", "readonly", "{\"pid\":\"int\"}",
     "单个 actor 的调用栈（best-effort；只有 pin 得住的状态给帧，其余 exact:false + 空帧）",
     inspect_method_proc_stack, 0},
    {"vm.dump", "readonly", "{\"offset\":\"int?\",\"limit\":\"int?\"}",
     "分页列出 actor 并带各自的调用栈（best-effort，不是一致快照；limit 默认 20、上限 100）",
     inspect_method_vm_dump, INSPECT_DUMP_MAX},
    {"vm.stats", "readonly", "{}",
     "进程级计数：actor 数 / worker 忙闲 / 队列长度 / 邮箱字节总和（best-effort 快照）",
     inspect_method_vm_stats, 0},
    {"heap.stats", "readonly", "{\"top\":\"int?\"}",
     "全表内存账：arena/heap 已用/邮箱字节的汇总 + 最大的几个 actor（best-effort 汇总，"
     "跨页中间有生灭；arena 只在 pin 得住的 actor 上可测，其余记进 actors_total）",
     inspect_method_heap_stats, INSPECT_HEAP_STATS_TOP_MAX},
    {"heap.objects", "readonly", "{\"pid\":\"int\",\"top\":\"int?\"}",
     "单个 actor 的堆直方图 + 最大的几个对象（只有 pin 得住的状态 WAIT_RECV/DEAD 才走堆，"
     "其余 exact:false；top 默认 8、上限 32）",
     inspect_method_heap_objects, INSPECT_HEAP_OBJECTS_TOP_MAX},
    {"oom.last", "readonly", "{}",
     "最近一份 'oom 报告原文（多行文本，含崩溃行 + 堆直方图）；没发生过 → report:null、"
     "ts_ms:null、truncated:false。唯一在收场窗口（-32002 门）里除 describe 之外还能答的命令",
     inspect_method_oom_last, 0},
    {"trace.set", "mutating", "{\"dir\":\"string\",\"count\":\"int?\",\"size\":\"int?\"}",
     "建事件流 trace sink（一进程一次）→ {sink_dir}；已有 sink → -32000；dir 不存在/不是目录、"
     "或调度器队列未建（vm_run 未起）→ -32602",
     inspect_method_trace_set, 0},
    {"trace.groups", "mutating", "{\"groups\":[\"string\"],\"on\":\"bool?\"}",
     "拨组（sched/gc/all，未知名 -32602；on 缺省 true）→ 同 trace.status 的快照；没有 sink → "
     "-32000",
     inspect_method_trace_groups, 0},
    {"trace.status", "readonly", "{}",
     "trace sink 现状：{sink_dir,groups,dropped,bytes}（groups 是此刻开着的组名）；"
     "没有 sink → {sink_dir:null,groups:[],dropped:0,bytes:0}",
     inspect_method_trace_status, 0},
    {"prof.start", "mutating",
     "{\"dir\":\"string\",\"kinds?\":[\"string\"],\"alloc_sample_bytes\":\"int?\"}",
     "开一轮采样（fire-and-forget：回包 ≠ 已武装，真状态看 prof.status）。kinds 缺省 [\"cpu\"]、"
     "空数组 -32602；alloc_sample_bytes 缺省 262144、四舍五入到 2 的幂再夹到 [4096,16777216]；"
     "正在采 → -32000；dir 不是目录 → -32602。alloc 空图提醒：每个 GC epoch 的分配量要 > "
     "alloc_sample_bytes（没到就整轮一个样本都不采），否则把 alloc_sample_bytes 降到 4096",
     inspect_method_prof_start, 0},
    {"prof.dump", "mutating", "{\"dir\":\"string?\",\"kinds?\":[\"string\"]}",
     "当场写一轮火焰图文件（prof-<n>.json/.folded、alloc-<n>.json/.folded 同号）并出 top 10："
     "{files,top:{cpu:[{stack,weight_us,pct}],alloc:[{stack,bytes,pct}]}}，并记为 last_dump；"
     "dir/kinds 缺省取本次会话的；要了没武装的 kind → -32602；从没武装 → -32000",
     inspect_method_prof_dump, 0},
    {"prof.stop", "mutating", "{\"dir\":\"string?\"}",
     "停采并当场做最后一轮 dump → {armed:false,last_dump}；已停再调幂等（原样回上一次 "
     "last_dump、不再 dump）；还躺在槽里没被 worker 认领的 prof.start 会被撤销（不 dump、"
     "不报错 —— 那一次本来就没武装）；不是 prof_finish（不写终局报告、不删 ProfState）；"
     "从没武装 → -32000",
     inspect_method_prof_stop, 0},
    {"prof.status", "readonly", "{}",
     "profiler 现状：{cpu_armed,alloc_armed,alloc_sample_bytes,has_state,out_base,live_dir,"
     "last_dump}（只读两个原子门与 vm->prof 指针，不碰 ps->lock）。alloc 空图提醒：每个 GC "
     "epoch 的分配量要 > alloc_sample_bytes（没到就整轮一个样本都不采），否则把 "
     "alloc_sample_bytes 降到 4096",
     inspect_method_prof_status, 0},
    {NULL, NULL, NULL, NULL, NULL, 0},
};

static int inspect_method_describe(InspectState *st, const char *params, int params_len,
                                   InspectBuf *out, const char **err) {
    VM *vm = st->vm;
    (void)params;
    (void)params_len;
    ibuf_puts(out, "{\"protocol\":1,\"runtime\":\"tinyactor\",\"version\":");
    ibuf_json_string(out, TA_TOOLCHAIN_VERSION, (int)strlen(TA_TOOLCHAIN_VERSION));
    char head[96];
    snprintf(head, sizeof head, ",\"pid\":%ld,\"workers\":%d,\"methods\":[", (long)getpid(),
             vm->nworkers);
    ibuf_puts(out, head);
    for (const InspectMethod *m = inspect_methods; m->name; m++) {
        if (m != inspect_methods)
            ibuf_put(out, ",", 1);
        ibuf_puts(out, "{\"name\":");
        ibuf_json_string(out, m->name, (int)strlen(m->name));
        ibuf_puts(out, ",\"side\":");
        ibuf_json_string(out, m->side, (int)strlen(m->side));
        ibuf_puts(out, ",\"params\":");
        ibuf_puts(out, m->params);
        if (m->max_limit > 0) {
            char ml[32];
            snprintf(ml, sizeof ml, ",\"max_limit\":%d", m->max_limit);
            ibuf_puts(out, ml);
        }
        ibuf_puts(out, ",\"summary\":");
        ibuf_json_string(out, m->summary, (int)strlen(m->summary));
        ibuf_put(out, "}", 1);
    }
    ibuf_puts(out, "]}");
    if (out->bad) {
        *err = "out of memory";
        return -32603;
    }
    return 0;
}

/* ------------------------------------------------------ proc.* 行与字段 */

static const char *proc_state_name(int st) {
    switch (st) {
    case PROC_RUNNING:
        return "running";
    case PROC_WAIT_RECV:
        return "wait_recv";
    case PROC_WAIT_IO:
        return "wait_io";
    case PROC_DEAD:
        return "dead";
    default:
        return "unknown";
    }
}

/* 有值出数、没值出 null —— 「没值」的判据在 VM 层（ProcMeta 的 has_*），这里
 * 只负责照 §5.5 的可读性表把它写成一个合法的 JSON 值。 */
static void ibuf_int_or_null(InspectBuf *b, int has, long long v) {
    char tmp[32];
    if (!has) {
        ibuf_puts(b, "null");
        return;
    }
    snprintf(tmp, sizeof tmp, "%lld", v);
    ibuf_puts(b, tmp);
}

static void ibuf_long(InspectBuf *b, long long v) {
    char tmp[32];
    snprintf(tmp, sizeof tmp, "%lld", v);
    ibuf_puts(b, tmp);
}

static void ibuf_bool(InspectBuf *b, int v) { ibuf_puts(b, v ? "true" : "false"); }

/* proc.list / proc.info 共有的那几个字段（§5.5）：调用方负责外面的 {}。
 * name 无 ← null；arena/heap_used pin 不到 ← null（客户端看到 null 就知道
 * 这个 actor 正在跑，那份读数是 it 的切面不是一致的）。 */
static void ibuf_proc_fields(InspectBuf *b, const ProcMeta *m) {
    ibuf_puts(b, "\"pid\":");
    ibuf_long(b, m->pid);
    ibuf_puts(b, ",\"name\":");
    if (m->name[0])
        ibuf_json_string(b, m->name, (int)strlen(m->name));
    else
        ibuf_puts(b, "null");
    const char *st = proc_state_name(m->state);
    ibuf_puts(b, ",\"state\":");
    ibuf_json_string(b, st, (int)strlen(st));
    ibuf_puts(b, ",\"claimed\":");
    ibuf_bool(b, m->claimed);
    ibuf_puts(b, ",\"mbox_count\":");
    ibuf_long(b, m->mbox_count);
    ibuf_puts(b, ",\"mbox_bytes\":");
    ibuf_long(b, m->mbox_bytes);
    ibuf_puts(b, ",\"arena\":");
    ibuf_int_or_null(b, m->has_heap, m->arena);
    ibuf_puts(b, ",\"heap_used\":");
    ibuf_int_or_null(b, m->has_heap, m->heap_used);
}

/* proc.info 比 proc.list 多出来的那几个字段（§5.5）：wait_fd 只对 WAIT_IO
 * 有值，gc_trigger/gc_pending/stack_depth 只对 pin 住的状态有值。 */
static void ibuf_proc_extra_fields(InspectBuf *b, const ProcMeta *m) {
    ibuf_puts(b, ",\"wait_fd\":");
    ibuf_int_or_null(b, m->has_wait_fd, m->wait_fd);
    ibuf_puts(b, ",\"watchers\":[");
    for (int i = 0; i < m->watcher_count; i++) {
        if (i > 0)
            ibuf_put(b, ",", 1);
        ibuf_long(b, m->watchers[i]);
    }
    ibuf_puts(b, "],\"watchers_truncated\":");
    ibuf_bool(b, m->watchers_truncated);
    ibuf_puts(b, ",\"wait_deadline_ms\":");
    ibuf_long(b, m->wait_deadline_ms);
    ibuf_puts(b, ",\"recv_deadline_ms\":");
    ibuf_long(b, m->recv_deadline_ms);
    ibuf_puts(b, ",\"gc_trigger\":");
    ibuf_int_or_null(b, m->has_heap, m->gc_trigger);
    ibuf_puts(b, ",\"gc_pending\":");
    ibuf_int_or_null(b, m->has_heap, m->gc_pending);
    ibuf_puts(b, ",\"stack_depth\":");
    ibuf_int_or_null(b, m->has_heap, m->stack_depth);
}

/* 取一个分页命令的两个整数参数（offset / limit）。两者都是槽下标语义。
 * 出界一律夹住而不是报错（§5.5 只把「参数不是整数」算参数错）：limit 夹进
 * 1..max_limit（0/负数没有「什么都不返回」的用处），offset 夹到 >= 0。
 * 默认值与上限是每个命令自己的口径（proc.list 100/1000、vm.dump 20/100）。 */
static int page_params(const char *params, int params_len, int def_limit, int max_limit,
                       int64_t *off, int64_t *lim, const char **err) {
    *off = 0;
    *lim = def_limit;
    if (params_get_int(params, params_len, "offset", off) < 0) {
        *err = "offset must be an integer";
        return -32602;
    }
    if (params_get_int(params, params_len, "limit", lim) < 0) {
        *err = "limit must be an integer";
        return -32602;
    }
    if (*off < 0)
        *off = 0;
    if (*off > 0x7fffffff)
        *off = 0x7fffffff;
    if (*lim < 1)
        *lim = 1;
    if (*lim > max_limit)
        *lim = max_limit;
    return 0;
}

/* 帧名：图内名字表（vm_fn_name）在装载期写一次、运行期只读 ⇒ 解析不需要
 * 锁，放在出锁之后做（§5.4 的「响应出锁再拼」）。名字表缺失（v1 镜像）就是
 * NULL，退成 fn#<id>（与 prof.c 同款，不另造规则）。fallback 由调用方给缓冲。 */
static const char *inspect_fn_name(const VM *vm, int fid, char *fallback, size_t cap) {
    const char *nm = vm_fn_name(vm, fid);
    if (nm)
        return nm;
    snprintf(fallback, cap, "fn#%d", fid);
    return fallback;
}

/* 栈帧数组（§5.5 的形状）：叶在前，depth 帧（≤ VM_PROC_STACK_MAX）。 */
static void ibuf_frames(InspectBuf *b, const VM *vm, const ProcStack *st) {
    ibuf_puts(b, ",\"frames\":[");
    for (int i = 0; i < st->depth; i++) {
        if (i > 0)
            ibuf_put(b, ",", 1);
        char fb[32];
        const char *nm = inspect_fn_name(vm, st->frames[i], fb, sizeof fb);
        ibuf_json_string(b, nm, (int)strlen(nm));
    }
    ibuf_put(b, "]", 1);
}

/* 一页的公共骨架（proc.list / vm.dump 共用同一份字段表）：扫槽 → 每行
 * proc 元数据，want_stack 时再拼上 exact/frames（vm.dump）。行的字段表只有
 * ibuf_proc_fields 那一份，不许在这里抄第二遍。
 * *next_out 交给调用方写 next_offset；*stack_truncated = 这一页里有 actor 的
 * 栈撞了 64 帧上限（vm.dump 的 truncated 口径之一）。返回 0 或 RPC 错误码。 */
static int inspect_proc_page(VM *vm, InspectBuf *out, int64_t off, int64_t lim, int want_stack,
                             int *next_out, int *stack_truncated, const char **err) {
    int cur = (int)off;
    int budget = (int)lim;
    int next = -1;
    int first = 1;
    while (budget > 0) {
        int pids[VM_PROC_SCAN_BATCH];
        int want = budget < VM_PROC_SCAN_BATCH ? budget : VM_PROC_SCAN_BATCH;
        int n = vm_proc_scan(vm, cur, want, pids, &next);
        for (int i = 0; i < n; i++) {
            ProcMeta m;
            /* 扫到快照之间被清槽（actor 死了）：这一行跳过 —— 分页不是一致
             * 快照（§7-11），少一行比出一行假数据好。 */
            if (!vm_proc_meta(vm, pids[i], &m))
                continue;
            ProcStack st;
            int have_st = 0;
            if (want_stack) {
                /* 快照函数自己取锁（§5.1.1 的分工）：lib 这边不碰锁。两个快照
                 * 之间死透了 → 与上面 meta 跳行同口径。 */
                if (!vm_proc_stack(vm, pids[i], &st))
                    continue;
                have_st = 1;
                if (st.truncated)
                    *stack_truncated = 1;
            }
            if (!first)
                ibuf_put(out, ",", 1);
            first = 0;
            ibuf_put(out, "{", 1);
            ibuf_proc_fields(out, &m);
            if (have_st) {
                ibuf_puts(out, ",\"exact\":");
                ibuf_bool(out, st.exact);
                ibuf_frames(out, vm, &st);
            }
            ibuf_put(out, "}", 1);
        }
        budget -= n;
        if (next < 0)
            break;
        cur = next;
    }
    *next_out = next;
    if (out->bad) {
        *err = "out of memory";
        return -32603;
    }
    return 0;
}

/* -------------------------------------------------- heap.*：全表累加与 top-N */

/* heap.stats / vm.stats 共用的那一趟全表扫（§5.8）：按 proc.list 的槽分页
 * （内部翻页，页大小不对外暴露；锁都在 VM 层快照函数里取，lib 不碰锁）。
 *   mbox_bytes 是原子 ⇒ 每个 actor 都累加（mbox_bytes_total 覆盖全部）；
 *   mem_size / heap_ptr 只对 pin 得住的 actor 有值 ⇒ 它是 vm_proc_meta 的
 *   has_heap，也就是 proc.info 的 arena/heap_used 那个判断（同一个来源，
 *   不另写一份「什么时候能读」）⇒ 只有它们进 arena_sum / heap_used_sum。
 * 因此 actors_measured + 未测到的 == actors_total，不完整的和不冒充总数。
 * top_n > 0 时同一趟里维护降序榜（排序键见 heap_actor_before）。 */
typedef struct {
    int64_t arena_sum;
    int64_t heap_used_sum;
    int64_t mbox_bytes_total;
    int actors_measured;
    int actors_total;
} HeapTotals;

typedef struct {
    int pid;
    char name[VM_PROC_NAME_MAX + 1]; /* vm_proc_meta 在锁内拷好的副本 */
    int has_arena;
    int arena;
    int heap_used;
    int64_t mbox_bytes;
} HeapActor;

/* 排序键（§5.8）：降序键 arena；arena 为 null（pin 不到）的排后面，那个子
 * 序列再按 mbox_bytes 降序。返回 1 = a 该排在 b 前面。 */
static int heap_actor_before(const HeapActor *a, const HeapActor *b) {
    if (a->has_arena != b->has_arena)
        return a->has_arena;
    if (a->has_arena && a->arena != b->arena)
        return a->arena > b->arena;
    return a->mbox_bytes > b->mbox_bytes;
}

/* 榜是定长数组（top_n 格）的插入排序。1M 个 actor 时不重建榜、不做堆：
 * 「比不过最后一格」的一次比较挡掉绝大多数 actor（§6-26 的量级考量）。 */
static void heap_actor_insert(HeapActor *top, int top_n, int *count, const HeapActor *a) {
    if (top_n <= 0)
        return;
    if (*count == top_n && !heap_actor_before(a, &top[top_n - 1]))
        return;
    int i = *count < top_n ? *count : top_n - 1;
    while (i > 0 && heap_actor_before(a, &top[i - 1])) {
        top[i] = top[i - 1];
        i--;
    }
    top[i] = *a;
    if (*count < top_n)
        (*count)++;
}

/* 扫到底（槽下标分页，每页 ≤ VM_PROC_SCAN_BATCH 槽/批）。top_n <= 0 ⇒ 不维榜。 */
static void inspect_heap_scan(VM *vm, HeapTotals *tot, int top_n, HeapActor *top, int *top_count) {
    memset(tot, 0, sizeof *tot);
    if (top_count)
        *top_count = 0;
    int cur = 0;
    for (;;) {
        int pids[VM_PROC_SCAN_BATCH];
        int next = -1;
        int n = vm_proc_scan(vm, cur, VM_PROC_SCAN_BATCH, pids, &next);
        for (int i = 0; i < n; i++) {
            ProcMeta m;
            /* 扫到快照之间被清槽（actor 死了）：这一行跳过 —— 与 proc.list
             * 同一个口径（分页不是一致快照，§7-11）。 */
            if (!vm_proc_meta(vm, pids[i], &m))
                continue;
            tot->actors_total++;
            tot->mbox_bytes_total += m.mbox_bytes;
            if (m.has_heap) {
                tot->actors_measured++;
                tot->arena_sum += m.arena;
                tot->heap_used_sum += m.heap_used;
            }
            if (top_n > 0) {
                HeapActor a;
                memset(&a, 0, sizeof a);
                a.pid = m.pid;
                memcpy(a.name, m.name, sizeof a.name);
                a.has_arena = m.has_heap;
                a.arena = m.arena;
                a.heap_used = m.heap_used;
                a.mbox_bytes = m.mbox_bytes;
                heap_actor_insert(top, top_n, top_count, &a);
            }
        }
        if (next < 0)
            break;
        cur = next;
    }
}

/* 峰值 RSS：只有峰值，没有「当前 RSS」（§5.8）—— 拿不到就 null，别瞎算。
 * macOS 的 ru_maxrss 单位是字节、Linux 是 KiB，归一成字节。 */
static int64_t peak_rss_bytes(void) {
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) != 0)
        return -1;
#ifdef __APPLE__
    return (int64_t)ru.ru_maxrss;
#else
    return (int64_t)ru.ru_maxrss * 1024; /* Linux：KiB → B */
#endif
}

static void ibuf_peak_rss(InspectBuf *b) {
    int64_t v = peak_rss_bytes();
    if (v < 0)
        ibuf_puts(b, "null");
    else
        ibuf_long(b, v);
}

/* heap.stats 的 top 一行（§5.5）：arena/heap_used pin 不到 ← null。 */
static void ibuf_heap_actor(InspectBuf *b, const HeapActor *a) {
    ibuf_puts(b, "{\"pid\":");
    ibuf_long(b, a->pid);
    ibuf_puts(b, ",\"name\":");
    if (a->name[0])
        ibuf_json_string(b, a->name, (int)strlen(a->name));
    else
        ibuf_puts(b, "null");
    ibuf_puts(b, ",\"arena\":");
    ibuf_int_or_null(b, a->has_arena, a->arena);
    ibuf_puts(b, ",\"heap_used\":");
    ibuf_int_or_null(b, a->has_arena, a->heap_used);
    ibuf_puts(b, ",\"mbox_bytes\":");
    ibuf_long(b, a->mbox_bytes);
    ibuf_put(b, "}", 1);
}

/* 取一个可选的 top 参数：默认 def，夹进 1..max（同 page_params 的口径 ——
 * 只有「不是整数」才算参数错）。 */
static int top_param(const char *params, int params_len, int def, int max, int *out,
                     const char **err) {
    int64_t v = def;
    if (params_get_int(params, params_len, "top", &v) < 0) {
        *err = "top must be an integer";
        return -32602;
    }
    if (v < 1)
        v = 1;
    if (v > max)
        v = max;
    *out = (int)v;
    return 0;
}

static int inspect_method_proc_list(InspectState *st, const char *params, int params_len,
                                    InspectBuf *out, const char **err) {
    VM *vm = st->vm;
    int64_t off, lim;
    int rc =
        page_params(params, params_len, INSPECT_PAGE_DEFAULT, INSPECT_PAGE_MAX, &off, &lim, err);
    if (rc != 0)
        return rc;

    ibuf_puts(out, "{\"procs\":[");
    int next = -1;
    int stack_truncated = 0;
    rc = inspect_proc_page(vm, out, off, lim, 0, &next, &stack_truncated, err);
    if (rc != 0)
        return rc;
    /* next_offset 是「下一条要扫的槽下标」，扫到底 = null（§5.5）：这样既不用
     * 为了 total 扫全表，也不假装是一致快照。 */
    ibuf_puts(out, "],\"next_offset\":");
    if (next < 0)
        ibuf_puts(out, "null");
    else
        ibuf_long(out, next);
    /* 分页本身不是截断（客户端拿 next_offset 续扫就行），proc.list 也不读栈，
     * 所以恒 false —— 字段留着只是为了每个响应形状统一。 */
    ibuf_puts(out, ",\"truncated\":false}");
    if (out->bad) {
        *err = "out of memory";
        return -32603;
    }
    return 0;
}

static int inspect_method_proc_stack(InspectState *st, const char *params, int params_len,
                                     InspectBuf *out, const char **err) {
    VM *vm = st->vm;
    int64_t pid = -1;
    if (params_get_int(params, params_len, "pid", &pid) != 1) {
        *err = "pid is required and must be an integer";
        return -32602;
    }
    ProcStack pst;
    /* 槽为空才是 -32602（§7-2）；槽还在但 state 是 dead → 照常给 state + 栈。 */
    if (pid < 0 || pid > 0x7fffffff || !vm_proc_stack(vm, (int)pid, &pst)) {
        *err = "no such pid";
        return -32602;
    }
    ibuf_puts(out, "{\"pid\":");
    ibuf_long(out, pst.pid);
    const char *s = proc_state_name(pst.state);
    ibuf_puts(out, ",\"state\":");
    ibuf_json_string(out, s, (int)strlen(s));
    /* exact:false（RUNNING / WAIT_IO / pin 复核失败）不是错误：帧就是空，
     * state 给真值，客户端照 §5.3 的表知道这条栈不能信。 */
    ibuf_puts(out, ",\"exact\":");
    ibuf_bool(out, pst.exact);
    ibuf_puts(out, ",\"depth\":");
    ibuf_long(out, pst.depth);
    ibuf_puts(out, ",\"truncated\":");
    ibuf_bool(out, pst.truncated);
    ibuf_frames(out, vm, &pst);
    ibuf_put(out, "}", 1);
    if (out->bad) {
        *err = "out of memory";
        return -32603;
    }
    return 0;
}

static int inspect_method_vm_dump(InspectState *st, const char *params, int params_len,
                                  InspectBuf *out, const char **err) {
    VM *vm = st->vm;
    int64_t off, lim;
    int rc =
        page_params(params, params_len, INSPECT_DUMP_DEFAULT, INSPECT_DUMP_MAX, &off, &lim, err);
    if (rc != 0)
        return rc;

    ibuf_puts(out, "{\"procs\":[");
    int next = -1;
    int stack_truncated = 0;
    rc = inspect_proc_page(vm, out, off, lim, 1, &next, &stack_truncated, err);
    if (rc != 0)
        return rc;
    ibuf_puts(out, "],\"next_offset\":");
    if (next < 0)
        ibuf_puts(out, "null");
    else
        ibuf_long(out, next);
    /* truncated 的口径（§7-11 + §6-8）：页没扫完（next_offset 非 null，与
     * proc.list 的续页信号同一个）**或**这一页里有栈撞了 64 帧上限 —— 两种都
     * 是「你看到的东西不全」，都不是错误。 */
    ibuf_puts(out, ",\"truncated\":");
    ibuf_bool(out, next >= 0 || stack_truncated);
    ibuf_put(out, "}", 1);
    if (out->bad) {
        *err = "out of memory";
        return -32603;
    }
    return 0;
}

static int inspect_method_proc_info(InspectState *st, const char *params, int params_len,
                                    InspectBuf *out, const char **err) {
    VM *vm = st->vm;
    int64_t pid = -1;
    if (params_get_int(params, params_len, "pid", &pid) != 1) {
        *err = "pid is required and must be an integer";
        return -32602;
    }
    ProcMeta m;
    /* 槽为空（从来没有 / 已清槽）→ -32602：这是「参数错」里唯一的一种（§7-9），
     * 别的读不到都回 null，不回错误。 */
    if (pid < 0 || pid > 0x7fffffff || !vm_proc_meta(vm, (int)pid, &m)) {
        *err = "no such pid";
        return -32602;
    }
    ibuf_put(out, "{", 1);
    ibuf_proc_fields(out, &m);
    ibuf_proc_extra_fields(out, &m);
    ibuf_put(out, "}", 1);
    if (out->bad) {
        *err = "out of memory";
        return -32603;
    }
    return 0;
}

static int inspect_method_heap_stats(InspectState *st, const char *params, int params_len,
                                     InspectBuf *out, const char **err) {
    VM *vm = st->vm;
    int top_n = INSPECT_HEAP_STATS_TOP_DEFAULT;
    int rc = top_param(params, params_len, INSPECT_HEAP_STATS_TOP_DEFAULT,
                       INSPECT_HEAP_STATS_TOP_MAX, &top_n, err);
    if (rc != 0)
        return rc;

    HeapActor top[INSPECT_HEAP_STATS_TOP_MAX];
    int top_count = 0;
    HeapTotals tot;
    inspect_heap_scan(vm, &tot, top_n, top, &top_count);

    ibuf_puts(out, "{\"peak_rss_bytes\":");
    ibuf_peak_rss(out);
    ibuf_puts(out, ",\"arena_sum\":");
    ibuf_long(out, tot.arena_sum);
    ibuf_puts(out, ",\"heap_used_sum\":");
    ibuf_long(out, tot.heap_used_sum);
    ibuf_puts(out, ",\"mbox_bytes_total\":");
    ibuf_long(out, tot.mbox_bytes_total);
    ibuf_puts(out, ",\"actors_measured\":");
    ibuf_long(out, tot.actors_measured);
    ibuf_puts(out, ",\"actors_total\":");
    ibuf_long(out, tot.actors_total);
    ibuf_puts(out, ",\"top\":[");
    for (int i = 0; i < top_count; i++) {
        if (i > 0)
            ibuf_put(out, ",", 1);
        ibuf_heap_actor(out, &top[i]);
    }
    ibuf_puts(out, "]}");
    if (out->bad) {
        *err = "out of memory";
        return -32603;
    }
    return 0;
}

static int inspect_method_vm_stats(InspectState *st, const char *params, int params_len,
                                   InspectBuf *out, const char **err) {
    VM *vm = st->vm;
    (void)params;
    (void)params_len;
    VmStats vs;
    vm_stats(vm, &vs);
    /* mbox_bytes_total 没有 VM 级字段，与 heap.stats 同一趟累加（同一个数、
     * 同一个函数）—— 少写一个数就会和 heap.stats 对不上（§5.8）。 */
    HeapTotals tot;
    inspect_heap_scan(vm, &tot, 0, NULL, NULL);

    ibuf_puts(out, "{\"active_procs\":");
    ibuf_long(out, vs.active_procs);
    ibuf_puts(out, ",\"procs_count\":");
    ibuf_long(out, vs.procs_count);
    ibuf_puts(out, ",\"procs_cap\":");
    ibuf_long(out, vs.procs_cap);
    ibuf_puts(out, ",\"busy_workers\":");
    ibuf_long(out, vs.busy_workers);
    ibuf_puts(out, ",\"nworkers\":");
    ibuf_long(out, vs.nworkers);
    ibuf_puts(out, ",\"rq_count\":");
    ibuf_long(out, vs.rq_count);
    ibuf_puts(out, ",\"wait_count\":");
    ibuf_long(out, vs.wait_count);
    ibuf_puts(out, ",\"mbox_bytes_total\":");
    ibuf_long(out, tot.mbox_bytes_total);
    ibuf_put(out, "}", 1);
    if (out->bad) {
        *err = "out of memory";
        return -32603;
    }
    return 0;
}

static int inspect_method_heap_objects(InspectState *st, const char *params, int params_len,
                                       InspectBuf *out, const char **err) {
    VM *vm = st->vm;
    int64_t pid = -1;
    if (params_get_int(params, params_len, "pid", &pid) != 1) {
        *err = "pid is required and must be an integer";
        return -32602;
    }
    int top_n = INSPECT_HEAP_OBJECTS_TOP_DEFAULT;
    int rc = top_param(params, params_len, INSPECT_HEAP_OBJECTS_TOP_DEFAULT,
                       INSPECT_HEAP_OBJECTS_TOP_MAX, &top_n, err);
    if (rc != 0)
        return rc;
    ProcHeap hp;
    /* 槽为空 → -32602（§7-2）；槽还在但状态 pin 不住 → exact:false，不算错。 */
    if (pid < 0 || pid > 0x7fffffff || !vm_proc_heap(vm, (int)pid, &hp)) {
        *err = "no such pid";
        return -32602;
    }

    ibuf_puts(out, "{\"pid\":");
    ibuf_long(out, hp.pid);
    ibuf_puts(out, ",\"exact\":");
    ibuf_bool(out, hp.exact);
    ibuf_puts(out, ",\"by_type\":[");
    int total_objs = 0, total_bytes = 0;
    int first = 1;
    for (int k = 0; k < HEAP_TUPLE; k++) {
        const HeapBucket *bk = &hp.by_type[k];
        total_objs += bk->objs;
        total_bytes += bk->bytes;
        /* 只列 objs>0 的类型（avg 不许除零，§5.5）；type 就是 heap_type_name
         * 那六个串 —— 不另造短名。 */
        if (bk->objs <= 0)
            continue;
        if (!first)
            ibuf_put(out, ",", 1);
        first = 0;
        const char *tn = heap_type_name(k + 1);
        ibuf_puts(out, "{\"type\":");
        ibuf_json_string(out, tn, (int)strlen(tn));
        ibuf_puts(out, ",\"objs\":");
        ibuf_long(out, bk->objs);
        ibuf_puts(out, ",\"bytes\":");
        ibuf_long(out, bk->bytes);
        ibuf_puts(out, ",\"avg\":");
        ibuf_long(out, bk->bytes / bk->objs);
        ibuf_put(out, "}", 1);
    }
    ibuf_puts(out, "],\"total_objs\":");
    ibuf_long(out, total_objs);
    ibuf_puts(out, ",\"total_bytes\":");
    ibuf_long(out, total_bytes);
    ibuf_puts(out, ",\"truncated\":");
    ibuf_bool(out, hp.truncated);
    ibuf_puts(out, ",\"top\":[");
    int n = hp.top_count < top_n ? hp.top_count : top_n;
    for (int i = 0; i < n; i++) {
        const HeapTop *t = &hp.top[i];
        if (i > 0)
            ibuf_put(out, ",", 1);
        const char *tn = heap_type_name(t->type);
        ibuf_puts(out, "{\"type\":");
        ibuf_json_string(out, tn, (int)strlen(tn));
        ibuf_puts(out, ",\"size\":");
        ibuf_long(out, t->size);
        ibuf_puts(out, ",\"offset\":");
        ibuf_long(out, t->off);
        ibuf_puts(out, ",\"preview\":");
        /* preview 只有可打印 ASCII（heap_preview 压过），仍然过一遍 JSON 转义：
         * 里头有 `"` 和 `\` 也能把一行 JSON 弄坏（§5.5）。 */
        ibuf_json_string(out, t->preview, (int)strlen(t->preview));
        ibuf_put(out, "}", 1);
    }
    ibuf_puts(out, "]}");
    if (out->bad) {
        *err = "out of memory";
        return -32603;
    }
    return 0;
}

/* ---- oom.last / trace.* ---- */

/* 最近一份 'oom 报告（§5.8）：整段多行文本当一个 JSON 字符串，走的还是
 * ibuf_json_string 那个唯一的转义器 ⇒ 报告里带 " \ 控制字符也破不了一行
 * 一条的 framing（§5.5 四条语义第一条）。 */
static int inspect_method_oom_last(InspectState *st, const char *params, int params_len,
                                   InspectBuf *out, const char **err) {
    VM *vm = st->vm;
    (void)params;
    (void)params_len;
    char text[TA_OOM_REPORT_MAX];
    int64_t ts_ms = 0;
    int truncated = 0;
    int n = vm_oom_report_read(vm, text, (int)sizeof text, &ts_ms, &truncated);
    if (ts_ms == 0) {
        /* 还没有过 'oom：三个字段都写出来，客户端不必猜哪个字段缺了是「没有」。 */
        ibuf_puts(out, "{\"report\":null,\"ts_ms\":null,\"truncated\":false}");
        return 0;
    }
    ibuf_puts(out, "{\"report\":");
    ibuf_json_string(out, text, n);
    ibuf_puts(out, ",\"ts_ms\":");
    ibuf_long(out, (long long)ts_ms);
    ibuf_puts(out, ",\"truncated\":");
    ibuf_bool(out, truncated);
    ibuf_put(out, "}", 1);
    if (out->bad) {
        *err = "out of memory";
        return -32603;
    }
    return 0;
}

/* trace.status 的形状（§5.5）：groups 是此刻开着的组名。trace.groups 成功后
 * 也回这同一个快照 —— 拨完就该看到结果，不必再多打一轮请求。 */
static void ibuf_trace_status(InspectBuf *b, const TraceStatus *st) {
    ibuf_puts(b, "{\"sink_dir\":");
    ibuf_json_string(b, st->dir, (int)strlen(st->dir));
    ibuf_puts(b, ",\"groups\":[");
    const char *sep = "";
    if (st->groups & TRACE_GROUP_SCHED) {
        ibuf_puts(b, "\"sched\"");
        sep = ",";
    }
    if (st->groups & TRACE_GROUP_GC) {
        ibuf_puts(b, sep);
        ibuf_puts(b, "\"gc\"");
    }
    ibuf_puts(b, "],\"dropped\":");
    ibuf_long(b, (long long)st->dropped);
    ibuf_puts(b, ",\"bytes\":");
    ibuf_long(b, (long long)st->bytes);
    ibuf_put(b, "}", 1);
}

/* 建 sink（一进程一次）。@err 两种状态拒绝（-32000）与两种参数错（-32602）
 * 分得开，是 trace_sink_start 的返回码存在的理由。 */
static int inspect_method_trace_set(InspectState *st, const char *params, int params_len,
                                    InspectBuf *out, const char **err) {
    VM *vm = st->vm;
    char dir[TA_TRACE_DIR_MAX];
    if (params_get_string(params, params_len, "dir", dir, (int)sizeof dir) != 1) {
        *err = "params.dir must be a string";
        return -32602;
    }
    int64_t count = 0;
    int64_t size = 0;
    if (params_get_int(params, params_len, "count", &count) < 0) {
        *err = "params.count must be an integer";
        return -32602;
    }
    if (params_get_int(params, params_len, "size", &size) < 0) {
        *err = "params.size must be an integer";
        return -32602;
    }
    if (vm->trace_sink) {
        *err = "trace sink already started";
        return -32000; /* 拒绝表：一进程一次（§5.5） */
    }
    /* dir 必须是已存在的目录：不校验就成了「说好了却什么都没有」（trace.c 的
     * fopen 失败只体现在它的返回码上，事后没人看得见）。与 prof.start 同口径。 */
    struct stat sb;
    if (stat(dir, &sb) != 0 || !S_ISDIR(sb.st_mode)) {
        *err = "params.dir is not a directory";
        return -32602;
    }
    /* trace 队列是 vm_run 起 worker 之前建好的：没有它 = 这个进程没起调度器，
     * sink 建了也收不到任何 emit（§5.6）。参数错而不是状态拒绝（-32000 表里
     * 没有这一条，别自创）。 */
    if (vm->trace_queues_count == 0) {
        *err = "trace queues not created (vm_run not started)";
        return -32602;
    }
    int rc = trace_sink_start(vm, dir, (int)count, size);
    if (rc == TRACE_SINK_EXISTS) {
        *err = "trace sink already started";
        return -32000;
    }
    if (rc != TRACE_SINK_OK) {
        *err = "trace sink start failed";
        return -32602;
    }
    ibuf_puts(out, "{\"sink_dir\":");
    ibuf_json_string(out, dir, (int)strlen(dir));
    ibuf_put(out, "}", 1);
    if (out->bad) {
        *err = "out of memory";
        return -32603;
    }
    return 0;
}

/* 拨组。白名单校验在这里（词表本身只有 trace.c 一份）；on 缺省 true。
 * 没有 sink 时回 -32000：那是状态拒绝（没东西可拨），不是参数错。 */
static int inspect_method_trace_groups(InspectState *st, const char *params, int params_len,
                                       InspectBuf *out, const char **err) {
    VM *vm = st->vm;
    unsigned mask = 0;
    if (params_get_group_mask(params, params_len, "groups", &mask) != 1) {
        *err = "params.groups must be an array of \"sched\"/\"gc\"/\"all\"";
        return -32602;
    }
    int on = 1;
    if (params_get_bool(params, params_len, "on", &on) < 0) {
        *err = "params.on must be a boolean";
        return -32602;
    }
    if (trace_groups_set(vm, mask, on) != 0) {
        *err = "trace sink not started";
        return -32000;
    }
    TraceStatus ts;
    memset(&ts, 0, sizeof ts);
    trace_status_get(vm, &ts);
    ibuf_trace_status(out, &ts);
    if (out->bad) {
        *err = "out of memory";
        return -32603;
    }
    return 0;
}

static int inspect_method_trace_status(InspectState *st, const char *params, int params_len,
                                       InspectBuf *out, const char **err) {
    VM *vm = st->vm;
    (void)params;
    (void)params_len;
    TraceStatus ts;
    memset(&ts, 0, sizeof ts);
    if (!trace_status_get(vm, &ts)) {
        ibuf_puts(out, "{\"sink_dir\":null,\"groups\":[],\"dropped\":0,\"bytes\":0}");
        return 0;
    }
    ibuf_trace_status(out, &ts);
    if (out->bad) {
        *err = "out of memory";
        return -32603;
    }
    return 0;
}

/* ------------------------------------------------------------ prof 四件套 */

/* prof 的口径（§5.5、§5.8.1）：dir 上限、alloc_sample_bytes 的缺省与档位、
 * top 的条数与缓冲。dir 与 ta.h 的 TA_TRACE_DIR_MAX 同量级（256）——
 * "<dir>/prof-live" 与 "<dir>/alloc-<n>.folded" 都装得进 INSPECT_PROF_PATH_MAX。 */
#define INSPECT_PROF_DIR_MAX 256
#define INSPECT_PROF_PATH_MAX (INSPECT_PROF_DIR_MAX + 64)
#define INSPECT_PROF_SAMPLE_DEFAULT 262144LL /* §5.8.1：缺省 256 KiB */
#define INSPECT_PROF_SHIFT_MIN 12            /* 4 KiB */
#define INSPECT_PROF_SHIFT_MAX 24            /* 16 MiB */
#define INSPECT_PROF_TOP_N 10                /* §5.5：top 10 条 */
/* top 缓冲：10 条 × 两张图（cpu/alloc）。一条最坏 = "alloc\t" + 20 位数字 +
 * "\t100.0\t" + 64 帧 ×(32 B 名字 + ';') + '\n' ≈ 2.3 KiB ⇒ 一张图 23 KiB、
 * 两张 46 KiB；64 KiB 装得下（ta.h 保证装不下时截在整行上）。每轮 dump 一次
 * malloc/free，不常驻。 */
#define INSPECT_PROF_TOP_CAP 65536

/* prof 的 kind 词表（§5.5）：只有 cpu / alloc 两个（位 = ta.h 的 PROF_*）。
 * 与 trace_group_lookup 同形状，好让 params_get_name_mask 两边共用。 */
static int prof_kind_lookup(const char *name, unsigned *bit) {
    if (strcmp(name, "cpu") == 0) {
        *bit = PROF_CPU;
        return 1;
    }
    if (strcmp(name, "alloc") == 0) {
        *bit = PROF_ALLOC;
        return 1;
    }
    return 0;
}

/* prof 的 kinds 数组（§5.5）。与 trace.groups 同一套解析（params_get_name_mask），
 * 只有一处不同：**空数组非法** —— 「一种都不采」不是合法请求（-32602）。
 * 返回 1 = 取到；0 = 没这个字段；-1 = 坏（→ -32602）。 */
static int params_get_prof_kinds(const char *s, int n, const char *key, int *kinds) {
    unsigned m = 0;
    int rc = params_get_name_mask(s, n, key, prof_kind_lookup, &m);
    if (rc <= 0)
        return rc;
    if (m == 0)
        return -1;
    *kinds = (int)m;
    return 1;
}

/* alloc_sample_bytes → 档位（log2）。§5.8.1：先四舍五入到最近的 2 的幂
 * （恰好 halfway 向上取大），再把结果夹到 [12,24]（4 KiB..16 MiB）。
 * 先取整再夹：夹完的档位一定是 2 的幂，prof_arm_kinds 里就不会再被夹一次
 * （回包的值必须就是真跑的值）。 */
static int alloc_shift_round(int64_t bytes) {
    int k = 0;
    while (k < 62 && ((int64_t)1 << (k + 1)) <= bytes)
        k++; /* bytes ∈ [2^k, 2^(k+1)) */
    /* halfway = 2^k + 2^(k-1)（k ≥ 1 时才有意义）：恰好在 halfway 向上取。 */
    if (k >= 1 && bytes >= ((int64_t)1 << k) + ((int64_t)1 << (k - 1)))
        k++;
    if (k < INSPECT_PROF_SHIFT_MIN)
        k = INSPECT_PROF_SHIFT_MIN;
    if (k > INSPECT_PROF_SHIFT_MAX)
        k = INSPECT_PROF_SHIFT_MAX;
    return k;
}

/* 两个原子门（§5.5 拒绝表的「正在采」判据）：prof_on != 0 = cpu 在采、
 * alloc_prof_shift != 0 = alloc 在采（0 是「关」，不是「档位 0」）。
 * 返回 1 = 任一在采。**读**全走这一个函数（prof.start/dump/stop/status）；
 * 本文件对这两个门的**写**（store 0）只有 prof.stop 一处 —— 武装是 VM 侧
 * worker 认领请求后做的（src/prof.c:prof_arm_kinds）。 */
static int inspect_prof_gates(VM *vm, int *cpu_armed, int *alloc_shift) {
    *cpu_armed = atomic_load(&vm->prof_on) != 0;
    *alloc_shift = atomic_load(&vm->alloc_prof_shift);
    return *cpu_armed || *alloc_shift != 0;
}

/* 会话 base：<dir>/prof-live。与 src/scheduler.c:inspect_prof_consume 里拼的
 * 是同一个串（那边是 worker 认领时拼，这里是回包/status 用），两处必须一致。
 * 返回 malloc 的串，调用方 free。 */
static char *inspect_prof_base(const char *dir) {
    int n = (int)strlen(dir) + (int)sizeof "/prof-live";
    char *s = malloc((size_t)n);
    if (!s)
        return NULL;
    snprintf(s, (size_t)n, "%s/prof-live", dir);
    return s;
}

/* kinds 位图 → 回包里的数组。§5.5：顺序固定 cpu 在前、alloc 在后。 */
static void ibuf_prof_kinds(InspectBuf *b, int kinds) {
    const char *sep = "";
    ibuf_put(b, "[", 1);
    if (kinds & PROF_CPU) {
        ibuf_puts(b, "\"cpu\"");
        sep = ",";
    }
    if (kinds & PROF_ALLOC) {
        ibuf_puts(b, sep);
        ibuf_puts(b, "\"alloc\"");
    }
    ibuf_put(b, "]", 1);
}

/* prof.stop 的回包壳：{armed:false,last_dump:<d 或 null>}（两个出口同形状）。 */
static int ibuf_prof_stop_reply(InspectBuf *out, const char *d, int dlen) {
    ibuf_puts(out, "{\"armed\":false,\"last_dump\":");
    if (d)
        ibuf_put(out, d, dlen);
    else
        ibuf_puts(out, "null");
    ibuf_put(out, "}", 1);
    return out->bad ? -1 : 0;
}

/* top 文本 → {"cpu":[…],"alloc":[…]}（§5.5 的 top.cpu[].weight_us /
 * top.alloc[].bytes）。每行是 ta.h 的 "<kind>\t<weight>\t<pct>\t<stack>\n"
 * （cpu 块在前、alloc 在后）；pct 已是一位小数，weight 与 pct **原样吐**
 * （它们由渲染器算好，这里再算一遍就是第二份口径）。stack 是应用给的名字，
 * 过 ibuf_json_string。ta.h 保证截在整行上，保险起见见不到三个 tab 就跳过。 */
static int inspect_prof_top_json(InspectBuf *d, const char *top, int len) {
    InspectBuf cpu = {0};
    InspectBuf alloc = {0};
    int i = 0;
    while (i < len) {
        const char *line = top + i;
        const char *nl = memchr(line, '\n', (size_t)(len - i));
        if (!nl)
            break; /* 半行（ta.h 说不会出现）：不认 */
        int ll = (int)(nl - line);
        i += ll + 1;
        const char *t1 = memchr(line, '\t', (size_t)ll);
        if (!t1)
            continue;
        const char *t2 = memchr(t1 + 1, '\t', (size_t)(line + ll - (t1 + 1)));
        if (!t2)
            continue;
        const char *t3 = memchr(t2 + 1, '\t', (size_t)(line + ll - (t2 + 1)));
        if (!t3)
            continue;
        int alloc_kind = (int)(t1 - line) == 5 && memcmp(line, "alloc", 5) == 0;
        InspectBuf *b = alloc_kind ? &alloc : &cpu;
        if (b->len > 0)
            ibuf_put(b, ",", 1);
        ibuf_puts(b, "{\"stack\":");
        ibuf_json_string(b, t3 + 1, (int)(line + ll - (t3 + 1)));
        ibuf_puts(b, alloc_kind ? ",\"bytes\":" : ",\"weight_us\":");
        ibuf_put(b, t1 + 1, (int)(t2 - (t1 + 1)));
        ibuf_puts(b, ",\"pct\":");
        ibuf_put(b, t2 + 1, (int)(t3 - (t2 + 1)));
        ibuf_put(b, "}", 1);
    }
    ibuf_puts(d, "{\"cpu\":[");
    if (cpu.len > 0)
        ibuf_put(d, cpu.data, cpu.len);
    ibuf_puts(d, "],\"alloc\":[");
    if (alloc.len > 0)
        ibuf_put(d, alloc.data, alloc.len);
    ibuf_put(d, "]}", 2);
    int bad = cpu.bad || alloc.bad || d->bad;
    ibuf_free(&cpu);
    ibuf_free(&alloc);
    return bad ? -1 : 0;
}

/* 跑一轮 prof_dump_kinds 并把结果写成 {files:[…],top:{…}}（§5.5 的
 * prof.dump 回包体）。files 与 top 吃 ta.h 的**同一份**快照（同一个 n、
 * 同一个 seq）—— 这是本模块唯一调 prof_dump_kinds 的地方：prof.dump 与
 * prof.stop 的最后一轮都走它，没有第二条导出路径。
 * 返回 0 或 -32603（*err 已填）。 */
static int inspect_prof_dump_body(VM *vm, const char *dir, int kinds, InspectBuf *d,
                                  const char **err) {
    char *top = malloc(INSPECT_PROF_TOP_CAP);
    if (!top) {
        *err = "out of memory";
        return -32603;
    }
    uint64_t seq = 0;
    int mask = prof_dump_kinds(vm, dir, kinds, INSPECT_PROF_TOP_N, top, INSPECT_PROF_TOP_CAP, &seq);
    if (mask < 0) {
        free(top);
        *err = "profiler has no state to dump";
        return -32603;
    }
    /* 只列实际写成的文件（PROF_OUT_* 位掩码）；顺序固定，同一轮共用一个 n。 */
    static const struct {
        int bit;
        const char *prefix;
        const char *ext;
    } fm[] = {
        {PROF_OUT_CPU_JSON, "prof", "json"},
        {PROF_OUT_CPU_FOLDED, "prof", "folded"},
        {PROF_OUT_ALLOC_JSON, "alloc", "json"},
        {PROF_OUT_ALLOC_FOLDED, "alloc", "folded"},
    };
    ibuf_puts(d, "{\"files\":[");
    const char *sep = "";
    for (size_t i = 0; i < sizeof fm / sizeof fm[0]; i++) {
        if ((mask & fm[i].bit) == 0)
            continue;
        char path[INSPECT_PROF_PATH_MAX];
        snprintf(path, sizeof path, "%s/%s-%llu.%s", dir, fm[i].prefix, (unsigned long long)seq,
                 fm[i].ext);
        ibuf_put(d, sep, (int)strlen(sep));
        ibuf_json_string(d, path, (int)strlen(path));
        sep = ",";
    }
    ibuf_puts(d, "],\"top\":");
    int rc = inspect_prof_top_json(d, top, (int)strlen(top));
    free(top);
    if (rc != 0 || d->bad) {
        *err = "out of memory";
        return -32603;
    }
    ibuf_put(d, "}", 1);
    if (d->bad) {
        *err = "out of memory";
        return -32603;
    }
    return 0;
}

/* 记下这一轮的结果原文（prof.status / prof.stop 原样回它）。服务线程私有、
 * 无锁（§5.6）。返回 0 或 -1（OOM：旧值不动）。 */
static int inspect_prof_remember(InspectState *st, const InspectBuf *d) {
    char *copy = strdup(d->data ? d->data : "");
    if (!copy)
        return -1;
    free(st->prof_last_dump);
    st->prof_last_dump = copy;
    return 0;
}

/* 读 params.dir 并确认它是个目录 —— prof.start / prof.dump / prof.stop 共用
 * 这一段（三处的文案因此只有这一份）。required = 「没给就是错」：prof.start
 * 的 dir 就是新会话的目录，无处可回落。
 * 返回 1 = 用了 params.dir（*dir 已填）；0 = 没给且 not required（调用方回落
 * 本次会话记的 dir）；-1 = 坏（*err 已填 → -32602：给了个坏路径不许静默回落
 * 到会话目录 —— 那会写进另一个目录，客户端还以为写的是自己给的那个）。 */
static int prof_dir_param(const char *params, int params_len, char *dir, int cap, int required,
                          const char **err) {
    int got = params_get_string(params, params_len, "dir", dir, cap);
    if (got < 0 || (got == 1 && dir[0] == '\0') || (got == 0 && required)) {
        *err = "params.dir must be a non-empty string";
        return -1;
    }
    if (got == 0)
        return 0;
    struct stat sb;
    if (stat(dir, &sb) != 0 || !S_ISDIR(sb.st_mode)) {
        *err = "params.dir is not a directory";
        return -1;
    }
    return 1;
}

/* prof.dump / prof.stop 这一轮往哪儿写：params.dir 优先，没给就回落本次会话
 * 记的 st->prof_dir（prof.start 才有）。**没有 prof.start 会话** —— --profile /
 * USR2 武装的进程，st->prof_dir 是 NULL —— 目录推不出来，必须由请求显式给
 * （不猜、不拿 cwd 顶、也不跳过 dump）。
 * 返回 0 = 成功（*used 已填，指向 *dir 或 st->prof_dir）；-1 = 坏（*err 已填）。 */
static int prof_used_dir(const InspectState *st, const char *params, int params_len, char *dir,
                         int cap, const char **used, const char **err) {
    int got = prof_dir_param(params, params_len, dir, cap, 0, err);
    if (got < 0)
        return -1;
    if (got == 1) {
        *used = dir;
        return 0;
    }
    /* 没给 → 回落本次会话记的 dir；st->prof_dir == NULL 就是「没有 prof.start
     * 会话」，这时请求必须自己给 dir（上面那句）。 */
    if (st->prof_dir == NULL) {
        *err = "params.dir is required (no prof.start session; --profile process must pass dir)";
        return -1;
    }
    *used = st->prof_dir;
    return 0;
}

/* prof.start（§5.5/§5.6）。校验顺序照契约：① 正在采 → -32000；② 参数坏 →
 * -32602（dir 的读取+stat 与 kinds / alloc_sample_bytes 同类：都是「参数坏」，
 * 三者之间谁先报不影响码，只有两个参数同时坏时文案差一个 —— 没有契约钉这个）。动作只有「构造
 * InspectProfReq 投进 vm->inspect_prof_req 就回包」—— 武装是 worker 在 worker_loop 顶部认领后做
 * 的（src/scheduler.c:inspect_prof_consume → prof_arm_kinds），本文件不调
 * prof_arm_kinds、不调 prof_init：fire-and-forget 没有屏障，回包只说「收下了」。 */
static int inspect_method_prof_start(InspectState *st, const char *params, int params_len,
                                     InspectBuf *out, const char **err) {
    VM *vm = st->vm;
    int cpu_armed = 0;
    int shift_armed = 0;
    if (inspect_prof_gates(vm, &cpu_armed, &shift_armed)) {
        *err = "profiler already armed";
        return -32000; /* 拒绝表：正在采（不分 kinds） */
    }
    char dir[INSPECT_PROF_DIR_MAX];
    if (prof_dir_param(params, params_len, dir, (int)sizeof dir, 1, err) < 0)
        return -32602;    /* dir 必填：这是新会话的目录，无处可回落 */
    int kinds = PROF_CPU; /* §5.5：缺省 ["cpu"] */
    if (params_get_prof_kinds(params, params_len, "kinds", &kinds) < 0) {
        *err = "params.kinds must be a non-empty array of \"cpu\"/\"alloc\"";
        return -32602;
    }
    int64_t bytes = 0;
    int got = params_get_int(params, params_len, "alloc_sample_bytes", &bytes);
    /* kinds 不含 alloc 也照旧校验：坏值不因为「这次用不上」就放过（§5.5）。 */
    if (got < 0 || (got == 1 && bytes <= 0)) {
        *err = "params.alloc_sample_bytes must be a positive integer";
        return -32602;
    }
    if (got == 0)
        bytes = INSPECT_PROF_SAMPLE_DEFAULT;
    int shift = alloc_shift_round(bytes);
    int sample = 1 << shift;
    /* 三份分配（base / 会话的 dir / 请求的 dir）都做完再动槽：槽一旦写进去，
     * 请求就归 worker 所有（谁认领谁 free），这里再失败就漏了。 */
    char *base = inspect_prof_base(dir);
    char *sdir = strdup(dir);
    InspectProfReq *req = malloc(sizeof *req);
    char *rdir = req ? strdup(dir) : NULL;
    if (!base || !sdir || !req || !rdir) {
        free(base);
        free(sdir);
        free(req);
        free(rdir);
        *err = "out of memory";
        return -32603;
    }
    req->kinds = kinds;
    req->alloc_shift = shift;
    req->dir = rdir;
    /* fire-and-forget 唯一的竞态口（§5.6）：上一次 prof.start 刚投、worker 还
     * 没认领时两个门都还是 0，① 拦不住。这里 CAS 从 0 抢槽：抢不到 = 槽里已经
     * 有一份待认领的请求（也就是「正在采」），按 ① 同一条回 -32000，自己这份
     * 原地释放（不覆盖 —— 覆盖会让旧请求永远没人 free）。
     * 这是本文件写 vm->inspect_prof_req 的唯一一处。 */
    uintptr_t expected = 0;
    if (!atomic_compare_exchange_strong(&vm->inspect_prof_req, &expected, (uintptr_t)req)) {
        free(rdir);
        free(req);
        free(base);
        free(sdir);
        *err = "profiler already armed";
        return -32000;
    }
    free(st->prof_dir);
    free(st->prof_base);
    st->prof_dir = sdir;
    st->prof_base = base;
    st->prof_kinds = kinds;
    st->prof_sample_bytes = sample;
    ibuf_puts(out, "{\"armed\":true,\"kinds\":");
    ibuf_prof_kinds(out, kinds);
    ibuf_puts(out, ",\"alloc_sample_bytes\":");
    ibuf_long(out, sample);
    ibuf_puts(out, ",\"out_dir\":");
    ibuf_json_string(out, dir, (int)strlen(dir));
    ibuf_puts(out, ",\"base\":");
    ibuf_json_string(out, base, (int)strlen(base));
    ibuf_put(out, "}", 1);
    if (out->bad) {
        /* 请求已经投出去了（worker 会认领）：这条回包丢了也只是「客户端没拿到
         * 回执」，prof.status 说的是真话。 */
        *err = "out of memory";
        return -32603;
    }
    return 0;
}

/* prof.dump（§5.5/§5.6）：服务线程同步跑一轮（inspect_prof_dump_body → ta.h
 * 的 prof_dump_kinds），files 与 top 同一份快照。dir/kinds 缺省取本次会话记
 * 下的；**请求了没武装的那种 kind → -32602**（客户端据此翻成人话，服务端不
 * 静默回空表）；从没武装过（vm->prof == NULL）→ -32000。 */
static int inspect_method_prof_dump(InspectState *st, const char *params, int params_len,
                                    InspectBuf *out, const char **err) {
    VM *vm = st->vm;
    if (atomic_load_explicit(&vm->prof, memory_order_acquire) == NULL) {
        *err = "profiler has no state (never armed)";
        return -32000;
    }
    char dir[INSPECT_PROF_DIR_MAX];
    const char *used_dir = NULL;
    if (prof_used_dir(st, params, params_len, dir, (int)sizeof dir, &used_dir, err) != 0)
        return -32602;
    int kinds = st->prof_kinds ? st->prof_kinds : PROF_CPU;
    if (params_get_prof_kinds(params, params_len, "kinds", &kinds) < 0) {
        *err = "params.kinds must be a non-empty array of \"cpu\"/\"alloc\"";
        return -32602;
    }
    int cpu_armed = 0;
    int shift_armed = 0;
    (void)inspect_prof_gates(vm, &cpu_armed, &shift_armed);
    if ((kinds & PROF_CPU) && !cpu_armed) {
        *err = "cpu sampling not armed";
        return -32602;
    }
    if ((kinds & PROF_ALLOC) && shift_armed == 0) {
        *err = "alloc sampling not armed";
        return -32602;
    }
    struct stat sb;
    if (stat(used_dir, &sb) != 0 || !S_ISDIR(sb.st_mode)) {
        *err = "params.dir is not a directory";
        return -32602;
    }
    InspectBuf d = {0};
    int rc = inspect_prof_dump_body(vm, used_dir, kinds, &d, err);
    if (rc != 0) {
        ibuf_free(&d);
        return rc;
    }
    if (inspect_prof_remember(st, &d) != 0) {
        ibuf_free(&d);
        *err = "out of memory";
        return -32603;
    }
    ibuf_put(out, d.data, d.len);
    ibuf_free(&d);
    if (out->bad) {
        *err = "out of memory";
        return -32603;
    }
    return 0;
}

/* prof.stop（§5.6）：收口待认领的 start + 两个门 store 0（本文件唯一写点）
 * + 立刻做最后一轮 dump → {armed:false,last_dump}。**不投请求、不调
 * prof_finish**：终局清理（prof_finish 写神谕/打报告）属 VM 收尾，这里只是
 * 停采，进程还要继续跑。
 * 幂等：已经停了就原样回上一次的 last_dump，不再 dump、不报错（-32000 的表
 * 里没有「已经停了」这一条）。 */
static int inspect_method_prof_stop(InspectState *st, const char *params, int params_len,
                                    InspectBuf *out, const char **err) {
    VM *vm = st->vm;
    /* 先收口槽里那份「投了但 worker 还没认领」的 prof.start（R-1）：prof.start
     * 是 fire-and-forget（没有屏障），worker 最长 ~100 ms 后才在 worker_loop
     * 顶部认领并武装。这里只关两个门的话，那次 start 会在本函数返回之后照旧
     * 生效 —— 客户端以为停了、进程却在采样，再 start 还会被 -32000 拒。
     * 所有权约定与 src/api.c:vm_free 里那处 exchange 相同（那边是进程收场的
     * 兜底）：槽里的请求归认领者所有，谁取出来谁 free（dir 跟着 req 走）。
     * 拿到非空 = 本次 stop 撤掉了一次还没生效的 start。两个门本来就没立，
     * 下面自然走幂等分支（不 dump、last_dump 原样），也不再拿「从没武装过」
     * 报 -32000 —— 客户端刚收到过 armed:true，这里回 {armed:false} 才是实话。 */
    int cancelled = 0;
    InspectProfReq *pending =
        (InspectProfReq *)(void *)atomic_exchange(&vm->inspect_prof_req, (uintptr_t)0);
    if (pending != NULL) {
        cancelled = 1;
        free(pending->dir);
        free(pending);
    }
    /* 槽里本来就空、又从来没有 proc 状态（--profile / USR2 也没起过）：从没
     * 武装过，没得停 → -32000 拒绝表。 */
    if (!cancelled && atomic_load_explicit(&vm->prof, memory_order_acquire) == NULL) {
        *err = "profiler has no state (never armed)";
        return -32000;
    }
    int cpu_armed = 0;
    int shift_armed = 0;
    if (!inspect_prof_gates(vm, &cpu_armed, &shift_armed)) {
        if (ibuf_prof_stop_reply(out, st->prof_last_dump,
                                 st->prof_last_dump ? (int)strlen(st->prof_last_dump) : 0) != 0) {
            *err = "out of memory";
            return -32603;
        }
        return 0;
    }
    char dir[INSPECT_PROF_DIR_MAX];
    const char *used_dir = NULL;
    if (prof_used_dir(st, params, params_len, dir, (int)sizeof dir, &used_dir, err) != 0)
        return -32602;
    /* 先停两个门再 dump：最后一轮记下的是「停之前」攒的那段 —— 顺序反了会
     * 多录一段没人要的尾巴。这是本文件写这两个门的唯一一处。 */
    atomic_store(&vm->prof_on, 0);
    atomic_store(&vm->alloc_prof_shift, 0);
    /* kinds：会话记的；没有会话（--profile）就取刚停掉的那几种。 */
    int kinds = st->prof_kinds;
    if (kinds == 0)
        kinds = (cpu_armed ? PROF_CPU : 0) | (shift_armed != 0 ? PROF_ALLOC : 0);
    InspectBuf d = {0};
    int rc = inspect_prof_dump_body(vm, used_dir, kinds, &d, err);
    if (rc != 0) {
        ibuf_free(&d);
        return rc;
    }
    if (inspect_prof_remember(st, &d) != 0) {
        ibuf_free(&d);
        *err = "out of memory";
        return -32603;
    }
    rc = ibuf_prof_stop_reply(out, d.data, d.len);
    ibuf_free(&d);
    if (rc != 0) {
        *err = "out of memory";
        return -32603;
    }
    return 0;
}

/* prof.status（§5.6）：只读两个原子门 + 只读 vm->prof 指针（**不解引用**，
 * 所以不碰 ps->lock：prof.dump 持锁拷表期间这条照样秒回，场景 31）。
 * - has_state = acquire load 的 vm->prof 指针非空。
 * - out_base = 本次会话的 base；没有 prof.start 会话时回 null —— 那只能是
 *   --profile / USR2 武装的进程，它的 out_base 记在 ProfState 里，而这里不能
 *   解引用它（§5.6 的 UAF 窗口就靠「只读指针」挡住）。§5.5 允许拿不到就给 null。
 * - live_dir = getenv("TA_PROF_REQ")，没设 → null。
 * - alloc_sample_bytes：武装中 = 1 << alloc_prof_shift（VM 侧夹在 [12,24]）；
 *   否则 = 会话记的值，无会话 → 0。
 * - last_dump = 服务线程最近一轮 dump 的原文，没有 → null。 */
static int inspect_method_prof_status(InspectState *st, const char *params, int params_len,
                                      InspectBuf *out, const char **err) {
    VM *vm = st->vm;
    (void)params;
    (void)params_len;
    int cpu_armed = 0;
    int shift_armed = 0;
    (void)inspect_prof_gates(vm, &cpu_armed, &shift_armed);
    ibuf_puts(out, "{\"cpu_armed\":");
    ibuf_bool(out, cpu_armed);
    ibuf_puts(out, ",\"alloc_armed\":");
    ibuf_bool(out, shift_armed != 0);
    ibuf_puts(out, ",\"alloc_sample_bytes\":");
    ibuf_long(out, shift_armed != 0 ? (1LL << shift_armed) : st->prof_sample_bytes);
    ibuf_puts(out, ",\"has_state\":");
    ibuf_bool(out, atomic_load_explicit(&vm->prof, memory_order_acquire) != NULL);
    ibuf_puts(out, ",\"out_base\":");
    if (st->prof_base)
        ibuf_json_string(out, st->prof_base, (int)strlen(st->prof_base));
    else
        ibuf_puts(out, "null");
    ibuf_puts(out, ",\"live_dir\":");
    const char *live = getenv("TA_PROF_REQ");
    if (live && *live)
        ibuf_json_string(out, live, (int)strlen(live));
    else
        ibuf_puts(out, "null");
    ibuf_puts(out, ",\"last_dump\":");
    if (st->prof_last_dump)
        ibuf_puts(out, st->prof_last_dump);
    else
        ibuf_puts(out, "null");
    ibuf_put(out, "}", 1);
    if (out->bad) {
        *err = "out of memory";
        return -32603;
    }
    return 0;
}

static int request_method_is(const InspectRequest *req, const char *name) {
    if (req->method_len < 0)
        return 0;
    return (int)strlen(name) == req->method_len &&
           memcmp(req->method, name, (size_t)req->method_len) == 0;
}

static const InspectMethod *inspect_find_method(const InspectRequest *req) {
    if (req->method_len < 0)
        return NULL;
    for (const InspectMethod *m = inspect_methods; m->name; m++) {
        if ((int)strlen(m->name) == req->method_len &&
            memcmp(m->name, req->method, (size_t)req->method_len) == 0)
            return m;
    }
    return NULL;
}

/* ------------------------------------------------------------ 服务与连接 */

/* 全局只有这张按 VM* 查找的键表和它的锁（同 lib/timer.c 的 g_timer_states）。 */
static InspectState *g_inspect_states = NULL;
static pthread_mutex_t g_inspect_lock = PTHREAD_MUTEX_INITIALIZER;

static void inspect_stop(VM *vm);
static void *inspect_thread(void *arg);

/* 一次连接的状态：连接 fd + 复用中的回包缓冲（一行一包，不跨线程共享）。 */
typedef struct {
    int fd;
    InspectBuf resp;
} Conn;

static int write_all(int fd, const char *s, int n) {
    int off = 0;
    while (off < n) {
        ssize_t w = write(fd, s + off, (size_t)(n - off));
        if (w < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (w == 0)
            return -1;
        off += (int)w;
    }
    return 0;
}

/* 把 fd 置回阻塞。服务线程按「阻塞 read」写（§7-4）：net.* 交出的 fd 是
 * O_NONBLOCK，不换回来的话 read 立刻 EAGAIN，连接会被当成错误断掉。 */
static int fd_set_blocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0)
        return -1;
    if ((flags & O_NONBLOCK) && fcntl(fd, F_SETFL, flags & ~O_NONBLOCK) != 0)
        return -1;
    return 0;
}

static int fd_set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0)
        return -1;
    if (!(flags & O_NONBLOCK) && fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0)
        return -1;
    return 0;
}

/* 已有连接在服务时新 accept 到的连接：立刻回 -32000 并 close（§5.5 拒绝表）。
 * 不先读请求：等对端发完一行再回会把「立即拒绝」变成「挂在 read 上」。 */
static void inspect_reject_busy(int fd) {
    static const char body[] = "{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":{\"code\":-32000,"
                               "\"message\":\"busy: a connection is already being served\"}}\n";
    if (fd_set_blocking(fd) == 0) {
        (void)write_all(fd, body, (int)(sizeof body - 1));
        shutdown(fd, SHUT_WR);
        /* 排干没读的请求字节再关：带着未读数据 close 的 socket，Linux 会让
         * 对端 read 到 ECONNRESET（macOS 回 0）——「忙拒 = -32000 + 优雅关
         * 闭」的 EOF 半边就得在全平台成立。有界排干：塞数据的客户端最多
         * 吃一个 RST，不会拖住服务线程。 */
        if (fd_set_nonblocking(fd) == 0) {
            char drain[4096];
            size_t total = 0;
            while (total < 65536) {
                ssize_t n = read(fd, drain, sizeof drain);
                if (n <= 0)
                    break;
                total += (size_t)n;
            }
        }
    }
    close(fd);
}

/* 监听 fd 上可能一次积了多条连接：全收下来逐条忙拒（监听 fd 是非阻塞的）。 */
static void inspect_reject_pending(int lfd) {
    for (;;) {
        int fd = accept(lfd, NULL, NULL);
        if (fd < 0)
            return;
        inspect_reject_busy(fd);
    }
}

/* 回一条 JSON-RPC 错误行。返回 -1 = 写失败（对端已断）。 */
static int inspect_send_error(Conn *c, const char *id, int id_len, int code, const char *message) {
    InspectBuf *b = &c->resp;
    b->len = 0;
    b->bad = 0;
    ibuf_puts(b, "{\"jsonrpc\":\"2.0\",\"id\":");
    ibuf_put(b, id, id_len);
    char head[64];
    snprintf(head, sizeof head, ",\"error\":{\"code\":%d,\"message\":", code);
    ibuf_puts(b, head);
    ibuf_json_string(b, message, (int)strlen(message));
    ibuf_puts(b, "}}\n");
    if (b->bad)
        return -1;
    int rc = write_all(c->fd, b->data, b->len);
    b->len = 0;
    return rc;
}

/* 回一条 JSON-RPC 成功行。返回 -1 = 写失败（对端已断）。 */
static int inspect_send_result(Conn *c, const char *id, int id_len, const InspectBuf *result) {
    InspectBuf *b = &c->resp;
    b->len = 0;
    b->bad = 0;
    ibuf_puts(b, "{\"jsonrpc\":\"2.0\",\"id\":");
    ibuf_put(b, id, id_len);
    ibuf_puts(b, ",\"result\":");
    ibuf_put(b, result->data, result->len);
    ibuf_puts(b, "}\n");
    if (b->bad)
        return -1;
    int rc = write_all(c->fd, b->data, b->len);
    b->len = 0;
    return rc;
}

/* 处理一行请求。返回 0 = 连接可继续；-1 = 写失败/对端已断，调用方关连接。 */
static int inspect_process_line(InspectState *st, Conn *c, const char *line, int len) {
    VM *vm = st->vm;
    InspectRequest req;
    if (parse_request(line, len, &req) != 0)
        return inspect_send_error(c, "null", 4, -32603, "malformed request");
    if (req.id_bad)
        return inspect_send_error(c, "null", 4, -32603, "invalid id");
    if (!req.has_id)
        return 0; /* 通知：JSON-RPC 规定不回包 */
    const char *id = req.id_ptr;
    int id_len = req.id_len;
    if (!req.has_method)
        return inspect_send_error(c, id, id_len, -32602, "missing method");
    /* 收场窗口（§5.6）：vm->stop != 0 时拒绝表外方法；白名单只有 describe
     * 与 oom.last 两个 —— 前者是协议握手，后者正是「人已经不在了才 attach
     * 上来的人」要问的那个问题，门失效之前也得读得到（§6-23）。 */
    if (atomic_load(&vm->stop) != 0 && !request_method_is(&req, "describe") &&
        !request_method_is(&req, "oom.last"))
        return inspect_send_error(c, id, id_len, -32002, "vm is stopping");
    const InspectMethod *m = inspect_find_method(&req);
    if (!m)
        return inspect_send_error(c, id, id_len, -32601, "method not found");
    if (req.has_params) {
        if (!req.params_is_obj)
            return inspect_send_error(c, id, id_len, -32602, "params must be an object");
        /* 键名装不下的 params 整条拒（R-4）：handler 里的 params_find 只认
         * 定长键名缓冲，装不下就分不清「这个键是不是我要的那个」，当「没给」
         * 会让可选参数静默取缺省（见 params_keys_fit 的注释）。判在「必须是空
         * 对象」之前 —— 键名读不懂时先说的是键名，不是「你多给了个字段」。 */
        if (!params_keys_fit(req.params_ptr, req.params_len))
            return inspect_send_error(c, id, id_len, -32602,
                                      "params contains a key that cannot be decoded");
        if (strcmp(m->params, "{}") == 0 && !json_object_is_empty(req.params_ptr, req.params_len))
            return inspect_send_error(c, id, id_len, -32602, "params must be empty");
    }
    InspectBuf result = {0};
    const char *err = NULL;
    int rc = m->handle(st, req.params_ptr, req.params_len, &result, &err);
    if (rc != 0) {
        ibuf_free(&result);
        return inspect_send_error(c, id, id_len, rc, err ? err : "internal error");
    }
    rc = inspect_send_result(c, id, id_len, &result);
    ibuf_free(&result);
    return rc;
}

/* 服务一条连接：读行、派发、写回，直到对端关闭/写失败/stop。
 * 缓冲 1 MiB + 1 字节：攒到没有换行且超限就回 -32603 并断开（§5.5）。
 * lfd >= 0（serve_unix）时同一个 poll 还盯监听 fd：服务期间新连上来的
 * 连接立刻 -32000 + close，不许堵在 backlog 里等第一条结束。 */
static void inspect_serve_conn(InspectState *st, int fd, int lfd) {
    char *buf = malloc(INSPECT_LINE_MAX + 1);
    if (!buf)
        return;
    Conn c;
    memset(&c, 0, sizeof c);
    c.fd = fd;
    int len = 0;
    for (;;) {
        int start = 0;
        int closed = 0;
        while (start < len) {
            char *nl = memchr(buf + start, '\n', (size_t)(len - start));
            if (!nl)
                break;
            int line_len = (int)(nl - (buf + start));
            if (inspect_process_line(st, &c, buf + start, line_len) != 0) {
                closed = 1;
                break;
            }
            start += line_len + 1;
        }
        if (closed)
            break;
        if (start > 0) {
            memmove(buf, buf + start, (size_t)(len - start));
            len -= start;
        }
        if (len > INSPECT_LINE_MAX) {
            inspect_send_error(&c, "null", 4, -32603, "line too long");
            break;
        }
        int stopping;
        pthread_mutex_lock(&st->lock);
        stopping = st->stopping;
        pthread_mutex_unlock(&st->lock);
        if (stopping)
            break;
        struct pollfd pfds[2];
        pfds[0].fd = fd;
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;
        int nfds = 1;
        if (lfd >= 0) {
            pfds[1].fd = lfd;
            pfds[1].events = POLLIN;
            pfds[1].revents = 0;
            nfds = 2;
        }
        int pr = poll(pfds, (nfds_t)nfds, -1);
        if (pr < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        /* 先处理已有连接再拒绝新连接：第一条刚断（read 回 0）时不误拒已经
         * 排进 backlog 的下一条。 */
        if (pfds[0].revents != 0) {
            ssize_t n = read(fd, buf + len, (size_t)(INSPECT_LINE_MAX + 1 - len));
            if (n < 0) {
                if (errno == EINTR)
                    continue;
                break;
            }
            if (n == 0)
                break;
            len += (int)n;
        }
        if (nfds == 2 && (pfds[1].revents & (POLLIN | POLLERR | POLLHUP)))
            inspect_reject_pending(lfd);
    }
    ibuf_free(&c.resp);
    free(buf);
}

/* 服务线程主体：
 * - serve_unix 模式：监听 fd 已经在 cfunc 里建好（st->listen_fd），线程只做
 *   accept 循环（§7-5 的第一原则——调用它的 worker 绝不能停在 accept 上，
 *   否则 busy_workers 失准、单 worker 整机假活）；同时只服务一条连接，服务
 *   期间新连接立刻回 -32000 并 close（§5.5 拒绝表），第一条不受影响。
 * - serve(fd) 模式：接管调用方交来的已连接 fd，服务完这条连接即退出。 */
static void *inspect_thread(void *arg) {
    InspectState *st = (InspectState *)arg;
    /* 对端消失时 write() 会触发 SIGPIPE（默认终止宿主进程）。只在本线程
     * 屏蔽，不改进程级 disposition——其它模块/宿主可能自管 SIGPIPE。 */
    sigset_t pipe_set;
    sigemptyset(&pipe_set);
    sigaddset(&pipe_set, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &pipe_set, NULL);

    pthread_mutex_lock(&st->lock);
    int take_fd = st->conn_fd;
    pthread_mutex_unlock(&st->lock);
    if (take_fd >= 0) {
        inspect_serve_conn(st, take_fd, -1);
        pthread_mutex_lock(&st->lock);
        if (st->conn_fd == take_fd)
            st->conn_fd = -1;
        pthread_mutex_unlock(&st->lock);
        close(take_fd);
        return NULL;
    }

    /* 走到这里一定是 serve_unix 模式，监听 fd 由 cfunc 建好并挂在 st 上。 */
    pthread_mutex_lock(&st->lock);
    int lfd = st->listen_fd;
    pthread_mutex_unlock(&st->lock);

    /* 监听 fd 走非阻塞 + 短超时 poll，不进阻塞 accept：macOS 上对监听
     * socket 的 shutdown() 直接 ENOTCONN、叫不醒阻塞的 accept()，join 会
     * 永远挂在收场里（Linux 的 shutdown 能叫醒，但为跨平台只用一种路径）。
     * 50ms 是收场延迟上限，正常服务期每轮 poll 不占 CPU。 */
    fd_set_nonblocking(lfd);
    for (;;) {
        pthread_mutex_lock(&st->lock);
        int stopping = st->stopping;
        pthread_mutex_unlock(&st->lock);
        if (stopping)
            break;
        struct pollfd pfd;
        pfd.fd = lfd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, 50);
        if (pr < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (pr == 0)
            continue;
        int fd = accept(lfd, NULL, NULL);
        if (fd < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
                continue;
            break;
        }
        /* accept 不继承 O_NONBLOCK 是平台约定但不保证；显式置回阻塞，
         * 让下面 inspect_serve_conn 的阻塞 read 行为确定。 */
        if (fd_set_blocking(fd) != 0) {
            close(fd);
            continue;
        }
        pthread_mutex_lock(&st->lock);
        stopping = st->stopping;
        if (!stopping)
            st->conn_fd = fd;
        pthread_mutex_unlock(&st->lock);
        if (stopping) {
            close(fd);
            break;
        }
        inspect_serve_conn(st, fd, lfd);
        pthread_mutex_lock(&st->lock);
        if (st->conn_fd == fd)
            st->conn_fd = -1;
        pthread_mutex_unlock(&st->lock);
        close(fd);
    }

    pthread_mutex_lock(&st->lock);
    if (st->listen_fd == lfd)
        st->listen_fd = -1;
    pthread_mutex_unlock(&st->lock);
    close(lfd);
    return NULL;
}

/* 该 VM 的服务状态（**必须已持 g_inspect_lock**）：查重与 serve_unix 的
 * 「已有服务就别去动它的 socket 文件」共用这一个查找。 */
static InspectState *inspect_state_locked(VM *vm) {
    for (InspectState *e = g_inspect_states; e; e = e->next)
        if (e->vm == vm)
            return e;
    return NULL;
}

/* serve_unix 的监听 socket：socket/unlink/bind/listen 都在调用它的 cfunc 里
 * 同步做完（§7-5 的第一原则只管 accept —— 它不是阻塞等待）。失败返回 -1 且
 * 不留任何东西（fd 关掉、bind 出来的半个 socket 文件 unlink 掉）。 */
static int inspect_listen_unix(const char *path) {
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    size_t plen = strlen(path);
    if (plen >= sizeof(addr.sun_path))
        return -1;
    memcpy(addr.sun_path, path, plen + 1);
    int lfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (lfd < 0)
        return -1;
    unlink(path); /* 上一个进程残留的陈旧 socket 文件 */
    if (bind(lfd, (struct sockaddr *)&addr, (socklen_t)sizeof addr) != 0 || listen(lfd, 16) != 0) {
        close(lfd);
        unlink(path);
        return -1;
    }
    return lfd;
}

/* 建 per-VM 状态并起服务线程；该 VM 已有服务时返回 -1（不替换旧服务）。
 * conn_fd >= 0 = serve(fd) 接管；listen_fd >= 0 = serve_unix 模式（监听 fd
 * 与 socket 文件路径由调用方建好交进来，收场时由本模块关/删）。失败时两个
 * fd 都还归调用方。 */
static int inspect_state_start(VM *vm, const char *sock_path, int conn_fd, int listen_fd) {
    InspectState *st = calloc(1, sizeof *st);
    if (!st)
        return -1;
    st->vm = vm;
    st->listen_fd = listen_fd;
    st->conn_fd = conn_fd;
    pthread_mutex_init(&st->lock, NULL);
    if (sock_path) {
        st->sock_path = strdup(sock_path);
        if (!st->sock_path) {
            pthread_mutex_destroy(&st->lock);
            free(st);
            return -1;
        }
    }
    /* 查重、起线程、挂钩子、入链在同一把全局锁里：与 inspect_stop 互斥，
     * 不会出现「钩子清了但状态还在表里」或并发的两次 serve 都成功。 */
    pthread_mutex_lock(&g_inspect_lock);
    if (inspect_state_locked(vm)) {
        pthread_mutex_unlock(&g_inspect_lock);
        pthread_mutex_destroy(&st->lock);
        free(st->sock_path);
        free(st);
        return -1;
    }
    if (pthread_create(&st->thread, NULL, inspect_thread, st) != 0) {
        pthread_mutex_unlock(&g_inspect_lock);
        pthread_mutex_destroy(&st->lock);
        free(st->sock_path);
        free(st);
        return -1;
    }
    st->thread_started = 1;
    vm->inspect_stop_hook = inspect_stop;
    st->next = g_inspect_states;
    g_inspect_states = st;
    pthread_mutex_unlock(&g_inspect_lock);
    return 0;
}

/* 收场：停服务线程并 join，关 fd、删 socket 文件、还状态、清 VM 钩子。幂等。
 * 顺序关键：先置 stopping + 对连接 fd 做 shutdown（叫醒阻塞 read()）再 join——
 * close() 唤不醒另一条线程里的阻塞系统调用，光 join 会死在 read() 上。
 * 监听 fd 的 shutdown 是锦上添花（Linux 上能提前叫醒 poll）；macOS 对监听
 * socket 回 ENOTCONN，靠服务线程 poll 的 50ms 超时看到 stopping 退出。 */
static void inspect_stop(VM *vm) {
    if (!vm)
        return;
    pthread_mutex_lock(&g_inspect_lock);
    vm->inspect_stop_hook = NULL;
    InspectState **pp = &g_inspect_states;
    InspectState *st = NULL;
    while (*pp) {
        if ((*pp)->vm == vm) {
            st = *pp;
            *pp = st->next;
            break;
        }
        pp = &(*pp)->next;
    }
    pthread_mutex_unlock(&g_inspect_lock);
    if (!st)
        return;

    pthread_mutex_lock(&st->lock);
    st->stopping = 1;
    if (st->listen_fd >= 0)
        shutdown(st->listen_fd, SHUT_RDWR);
    if (st->conn_fd >= 0)
        shutdown(st->conn_fd, SHUT_RDWR);
    pthread_mutex_unlock(&st->lock);

    if (st->thread_started)
        pthread_join(st->thread, NULL);

    /* 线程已退出并关掉自己持有的 fd；这里只删 socket 文件、还状态。 */
    if (st->sock_path) {
        unlink(st->sock_path);
        free(st->sock_path);
    }
    /* prof 会话的三份串也是本线程的（服务线程已 join，没有别人在读）。 */
    free(st->prof_dir);
    free(st->prof_base);
    free(st->prof_last_dump);
    pthread_mutex_destroy(&st->lock);
    free(st);
}

/* -------------------------------------------------------------- cfunc 入口 */

static Val inspect_c_serve(VM *vm, Proc *p, Val *args, int nargs) {
    (void)p;
    if (nargs < 1 || !val_is_int(args[0]))
        return val_int(-1);
    int64_t fd = val_get_int(args[0]);
    if (fd < 0 || fd > 0x7fffffff)
        return val_int(-1);
    /* 接管语义（§7-4）：把 fd 改回阻塞——调用方（如 net.accept）给的是非阻塞
     * fd，服务线程按阻塞 read 的假设等待；清掉 O_NONBLOCK 后行为确定。 */
    if (fd_set_blocking((int)fd) != 0)
        return val_int(-1);
    if (inspect_state_start(vm, NULL, (int)fd, -1) != 0)
        return val_int(-1);
    return val_int(0);
}

static Val inspect_c_serve_unix(VM *vm, Proc *p, Val *args, int nargs) {
    (void)p;
    if (nargs < 1 || !val_is_string(args[0]))
        return val_int(-1);
    HeapString *hs = val_get_string(args[0]);
    if (!hs || hs->len <= 0)
        return val_int(-1);
    /* sun_path 超长、内嵌 NUL 在碰 socket 之前拒绝（§7-5）。 */
    struct sockaddr_un addr;
    if ((size_t)hs->len >= sizeof(addr.sun_path))
        return val_int(-1);
    if (memchr(hs->data, '\0', (size_t)hs->len) != NULL)
        return val_int(-1);
    char path[sizeof(addr.sun_path)];
    memcpy(path, hs->data, (size_t)hs->len);
    path[hs->len] = '\0';
    /* 已有服务先挡住：建监听 socket 会 unlink 同名路径，不能把别人正在用的
     * socket 文件顺手删掉（inspect_state_start 里还会在同一把锁下复核）。 */
    pthread_mutex_lock(&g_inspect_lock);
    int dup = inspect_state_locked(vm) != NULL;
    pthread_mutex_unlock(&g_inspect_lock);
    if (dup)
        return val_int(-1);
    /* socket/bind/listen 全在这里做完 ⇒ 返回 -1 就一定没起来、也没占住 per-VM
     * 槽（调用方还能再调），返回 0 就一定有人在听（服务线程只做 accept）。 */
    int lfd = inspect_listen_unix(path);
    if (lfd < 0)
        return val_int(-1);
    if (inspect_state_start(vm, path, -1, lfd) != 0) {
        close(lfd);
        unlink(path);
        return val_int(-1);
    }
    return val_int(0);
}

static Val inspect_c_stop(VM *vm, Proc *p, Val *args, int nargs) {
    (void)p;
    (void)args;
    (void)nargs;
    inspect_stop(vm);
    return val_int(0);
}

/* ------------------------------------------------- proc.* 的 TA 侧原语 */

/* 名字：inspect.name(pid, s) -> Int。≤32 B（超长截断）、重复命名覆盖、
 * 无此 pid（槽为空）→ -1 静默忽略。非 Int/非 String 参数按 -1（惰性 C 模块
 * 的 typed-but-total 约定，同 serve/serve_unix）。 */
static Val inspect_c_name(VM *vm, Proc *p, Val *args, int nargs) {
    (void)p;
    if (nargs < 2 || !val_is_int(args[0]) || !val_is_string(args[1]))
        return val_int(-1);
    int64_t pid = val_get_int(args[0]);
    if (pid < 0 || pid > 0x7fffffff)
        return val_int(-1);
    HeapString *hs = val_get_string(args[1]);
    if (!hs)
        return val_int(-1);
    return val_int(vm_proc_name_set(vm, (int)pid, hs->data, hs->len) == 0 ? 0 : -1);
}

/* 槽下标分页枚举 → List(Int)。必须带页：1M 个 actor 全 cons 出来会把调用者
 * 自己打成 'oom，所以 limit 和 JSON 侧一样夹进 1..INSPECT_PAGE_MAX。 */
static Val inspect_c_procs(VM *vm, Proc *p, Val *args, int nargs) {
    if (nargs < 2 || !val_is_int(args[0]) || !val_is_int(args[1]))
        return val_nil();
    int64_t off = val_get_int(args[0]);
    int64_t lim = val_get_int(args[1]);
    if (off < 0)
        off = 0;
    if (off > 0x7fffffff)
        off = 0x7fffffff;
    if (lim < 1)
        lim = 1;
    if (lim > INSPECT_PAGE_MAX)
        lim = INSPECT_PAGE_MAX;
    int want_total = (int)lim;
    int *pids = malloc(sizeof(int) * (size_t)want_total);
    if (!pids)
        return val_nil();
    int n = 0;
    int cur = (int)off;
    int next = -1;
    while (n < want_total) {
        int want = want_total - n;
        if (want > VM_PROC_SCAN_BATCH)
            want = VM_PROC_SCAN_BATCH;
        int got = vm_proc_scan(vm, cur, want, pids + n, &next);
        n += got;
        if (next < 0)
            break;
        cur = next;
    }
    /* 倒着 cons：正着 cons 会把列表顺序翻过来。 */
    Val acc = val_nil();
    for (int i = n - 1; i >= 0; i--)
        acc = val_pair(p, val_int(pids[i]), acc);
    free(pids);
    return acc;
}

/* alist 的一格：(key . value) cons 到 acc 前面。键都是短 ASCII 常量。 */
static Val alist_push(Proc *p, Val acc, const char *key, Val value) {
    return val_pair(p, val_pair(p, val_string(p, key, (int)strlen(key)), value), acc);
}

/* pin 不到的字段 = nil（与 JSON 侧的 null 同一个意思）。 */
static Val alist_push_opt_int(Proc *p, Val acc, const char *key, int has, int v) {
    return alist_push(p, acc, key, has ? val_int(v) : val_nil());
}

/* 单个 actor 的元数据 → alist（形状同 str.pairs 的 (key . value) 列表）；
 * 无此 pid → nil。字段集与 proc.info 一一对应，pin 不到的字段就是 nil ——
 * 和 JSON 侧的 null 是同一个意思（§5.5 的可读性表）。 */
static Val inspect_c_proc_info(VM *vm, Proc *p, Val *args, int nargs) {
    if (nargs < 1 || !val_is_int(args[0]))
        return val_nil();
    int64_t pid = val_get_int(args[0]);
    ProcMeta m;
    if (pid < 0 || pid > 0x7fffffff || !vm_proc_meta(vm, (int)pid, &m))
        return val_nil();

    Val ws = val_nil();
    for (int i = m.watcher_count - 1; i >= 0; i--)
        ws = val_pair(p, val_int(m.watchers[i]), ws);

    /* 从尾往头 cons，所以这里的书写顺序就是 alist 的呈现顺序（pid 在最前）。 */
    Val acc = val_nil();
    acc = alist_push(p, acc, "stack_depth", m.has_heap ? val_int(m.stack_depth) : val_nil());
    acc = alist_push(p, acc, "gc_pending", m.has_heap ? val_int(m.gc_pending) : val_nil());
    acc = alist_push(p, acc, "gc_trigger", m.has_heap ? val_int(m.gc_trigger) : val_nil());
    acc = alist_push(p, acc, "recv_deadline_ms", val_int(m.recv_deadline_ms));
    acc = alist_push(p, acc, "wait_deadline_ms", val_int(m.wait_deadline_ms));
    acc = alist_push(p, acc, "watchers_truncated", m.watchers_truncated ? val_true() : val_false());
    acc = alist_push(p, acc, "watchers", ws);
    acc = alist_push(p, acc, "wait_fd", m.has_wait_fd ? val_int(m.wait_fd) : val_nil());
    acc = alist_push(p, acc, "heap_used", m.has_heap ? val_int(m.heap_used) : val_nil());
    acc = alist_push(p, acc, "arena", m.has_heap ? val_int(m.arena) : val_nil());
    acc = alist_push(p, acc, "mbox_bytes", val_int(m.mbox_bytes));
    acc = alist_push(p, acc, "mbox_count", val_int(m.mbox_count));
    acc = alist_push(p, acc, "claimed", m.claimed ? val_true() : val_false());
    /* state 用 interned symbol（'wait_recv 之类）：TA 侧的惯用比较是
     * `state == 'wait_recv`，JSON 侧才是字符串。 */
    acc = alist_push(p, acc, "state",
                     val_symbol((uint32_t)vm_intern_symbol(vm, proc_state_name(m.state))));
    acc = alist_push(p, acc, "name",
                     m.name[0] ? val_string(p, m.name, (int)strlen(m.name)) : val_nil());
    acc = alist_push(p, acc, "pid", val_int(m.pid));
    return acc;
}

/* 单个 actor 的栈 → alist（(key . value) 列表，形状同 proc_info）；无此 pid
 * （槽为空）→ nil。frames 是 List(String)（叶在前、≤64 帧）；exact:false
 * （RUNNING / WAIT_IO / pin 复核失败）时 frames = nil、depth = 0 —— 与 JSON
 * 侧的空数组同一个意思。 */
static Val inspect_c_proc_stack(VM *vm, Proc *p, Val *args, int nargs) {
    if (nargs < 1 || !val_is_int(args[0]))
        return val_nil();
    int64_t pid = val_get_int(args[0]);
    ProcStack st;
    if (pid < 0 || pid > 0x7fffffff || !vm_proc_stack(vm, (int)pid, &st))
        return val_nil();

    Val frames = val_nil();
    for (int i = st.depth - 1; i >= 0; i--) {
        char fb[32];
        const char *nm = inspect_fn_name(vm, st.frames[i], fb, sizeof fb);
        frames = val_pair(p, val_string(p, nm, (int)strlen(nm)), frames);
    }

    /* 从尾往头 cons，所以这里的书写顺序就是 alist 的呈现顺序（pid 在最前）。 */
    Val acc = val_nil();
    acc = alist_push(p, acc, "frames", frames);
    acc = alist_push(p, acc, "truncated", st.truncated ? val_true() : val_false());
    acc = alist_push(p, acc, "depth", val_int(st.depth));
    acc = alist_push(p, acc, "exact", st.exact ? val_true() : val_false());
    acc = alist_push(p, acc, "state",
                     val_symbol((uint32_t)vm_intern_symbol(vm, proc_state_name(st.state))));
    acc = alist_push(p, acc, "pid", val_int(st.pid));
    return acc;
}

/* vm.stats → alist：键与 JSON 侧同序同义（Int）。procs_count 等在 VM 层快照
 * 里读好；mbox_bytes_total 与 heap.stats 同一个累加函数 ⇒ 同名同值。 */
static Val inspect_c_stats(VM *vm, Proc *p, Val *args, int nargs) {
    (void)args;
    (void)nargs;
    VmStats vs;
    vm_stats(vm, &vs);
    /* mbox_bytes_total 与 heap.stats 同一个累加函数（同一个数）。 */
    HeapTotals tot;
    inspect_heap_scan(vm, &tot, 0, NULL, NULL);

    Val acc = val_nil();
    acc = alist_push(p, acc, "mbox_bytes_total", val_int(tot.mbox_bytes_total));
    acc = alist_push(p, acc, "wait_count", val_int(vs.wait_count));
    acc = alist_push(p, acc, "rq_count", val_int(vs.rq_count));
    acc = alist_push(p, acc, "nworkers", val_int(vs.nworkers));
    acc = alist_push(p, acc, "busy_workers", val_int(vs.busy_workers));
    acc = alist_push(p, acc, "procs_cap", val_int(vs.procs_cap));
    acc = alist_push(p, acc, "procs_count", val_int(vs.procs_count));
    acc = alist_push(p, acc, "active_procs", val_int(vs.active_procs));
    return acc;
}

/* TA 侧没有 top 参数：榜单用默认条数（JSON 侧才可调）。
 * 四个汇总 + peak_rss_bytes 与 JSON 侧同名同值（int64；rss 拿不到 → nil）。 */
static Val inspect_c_heap_stats(VM *vm, Proc *p, Val *args, int nargs) {
    (void)args;
    (void)nargs;
    HeapActor top[INSPECT_HEAP_STATS_TOP_DEFAULT];
    int top_count = 0;
    HeapTotals tot;
    inspect_heap_scan(vm, &tot, INSPECT_HEAP_STATS_TOP_DEFAULT, top, &top_count);

    Val rows = val_nil();
    for (int i = top_count - 1; i >= 0; i--) {
        const HeapActor *a = &top[i];
        Val r = val_nil();
        r = alist_push(p, r, "mbox_bytes", val_int(a->mbox_bytes));
        r = alist_push_opt_int(p, r, "heap_used", a->has_arena, a->heap_used);
        r = alist_push_opt_int(p, r, "arena", a->has_arena, a->arena);
        r = alist_push(p, r, "name",
                       a->name[0] ? val_string(p, a->name, (int)strlen(a->name)) : val_nil());
        r = alist_push(p, r, "pid", val_int(a->pid));
        rows = val_pair(p, r, rows);
    }

    Val acc = val_nil();
    acc = alist_push(p, acc, "top", rows);
    acc = alist_push(p, acc, "actors_total", val_int(tot.actors_total));
    acc = alist_push(p, acc, "actors_measured", val_int(tot.actors_measured));
    acc = alist_push(p, acc, "mbox_bytes_total", val_int(tot.mbox_bytes_total));
    acc = alist_push(p, acc, "heap_used_sum", val_int(tot.heap_used_sum));
    acc = alist_push(p, acc, "arena_sum", val_int(tot.arena_sum));
    int64_t rss = peak_rss_bytes();
    acc = alist_push(p, acc, "peak_rss_bytes", rss < 0 ? val_nil() : val_int(rss));
    return acc;
}

/* 单个 actor 的堆直方图 → alist；无此 pid（槽为空）→ nil。exact:false 时
 * by_type / top 都是 nil（与 JSON 侧的空数组同一个意思）。 */
static Val inspect_c_heap_objects(VM *vm, Proc *p, Val *args, int nargs) {
    if (nargs < 1 || !val_is_int(args[0]))
        return val_nil();
    int64_t pid = val_get_int(args[0]);
    int top_n = INSPECT_HEAP_OBJECTS_TOP_DEFAULT;
    if (nargs >= 2) {
        if (!val_is_int(args[1]))
            return val_nil(); /* 错类型：typed-but-total，退成 nil 不猜 */
        int64_t t = val_get_int(args[1]);
        /* 夹法与 JSON 侧同一个口径（top 越界是夹住，不是错）。 */
        top_n =
            t < 1 ? 1 : (t > INSPECT_HEAP_OBJECTS_TOP_MAX ? INSPECT_HEAP_OBJECTS_TOP_MAX : (int)t);
    }
    ProcHeap hp;
    if (pid < 0 || pid > 0x7fffffff || !vm_proc_heap(vm, (int)pid, &hp))
        return val_nil();

    Val by_type = val_nil();
    int total_objs = 0, total_bytes = 0;
    for (int k = HEAP_TUPLE - 1; k >= 0; k--) {
        const HeapBucket *bk = &hp.by_type[k];
        total_objs += bk->objs;
        total_bytes += bk->bytes;
        if (bk->objs <= 0)
            continue;
        Val e = val_nil();
        e = alist_push(p, e, "avg", val_int(bk->bytes / bk->objs));
        e = alist_push(p, e, "bytes", val_int(bk->bytes));
        e = alist_push(p, e, "objs", val_int(bk->objs));
        e = alist_push(p, e, "type",
                       val_symbol((uint32_t)vm_intern_symbol(vm, heap_type_name(k + 1))));
        by_type = val_pair(p, e, by_type);
    }

    int n = hp.top_count < top_n ? hp.top_count : top_n;
    Val top = val_nil();
    for (int i = n - 1; i >= 0; i--) {
        const HeapTop *t = &hp.top[i];
        Val e = val_nil();
        e = alist_push(p, e, "preview", val_string(p, t->preview, (int)strlen(t->preview)));
        e = alist_push(p, e, "offset", val_int(t->off));
        e = alist_push(p, e, "size", val_int(t->size));
        e = alist_push(p, e, "type",
                       val_symbol((uint32_t)vm_intern_symbol(vm, heap_type_name(t->type))));
        top = val_pair(p, e, top);
    }

    Val acc = val_nil();
    acc = alist_push(p, acc, "top", top);
    acc = alist_push(p, acc, "truncated", hp.truncated ? val_true() : val_false());
    acc = alist_push(p, acc, "total_bytes", val_int(total_bytes));
    acc = alist_push(p, acc, "total_objs", val_int(total_objs));
    acc = alist_push(p, acc, "by_type", by_type);
    acc = alist_push(p, acc, "exact", hp.exact ? val_true() : val_false());
    acc = alist_push(p, acc, "pid", val_int(hp.pid));
    return acc;
}

/* 最近一份 'oom 报告 → alist：truncated / ts_ms / report（String 或 nil）。
 * 没发生过 'oom 时 alist 仍在，report 是 nil（与 JSON 侧 {report:null} 同义）
 * —— 与 proc_info 那种「整块没有 → nil」不同：报告本来就是「可能没有」的字段。 */
static Val inspect_c_oom_last(VM *vm, Proc *p, Val *args, int nargs) {
    (void)args;
    (void)nargs;
    char text[TA_OOM_REPORT_MAX];
    int64_t ts_ms = 0;
    int truncated = 0;
    int n = vm_oom_report_read(vm, text, (int)sizeof text, &ts_ms, &truncated);
    Val acc = val_nil();
    acc = alist_push(p, acc, "truncated", truncated ? val_true() : val_false());
    acc = alist_push(p, acc, "ts_ms", ts_ms ? val_int(ts_ms) : val_nil());
    acc = alist_push(p, acc, "report", ts_ms ? val_string(p, text, n) : val_nil());
    return acc;
}

static TaFunc inspect_funcs[] = {
    {"serve", inspect_c_serve, 1},
    {"serve_unix", inspect_c_serve_unix, 1},
    {"stop", inspect_c_stop, 0},
    {"name", inspect_c_name, 2},
    {"procs", inspect_c_procs, 2},
    {"proc_info", inspect_c_proc_info, 1},
    {"proc_stack", inspect_c_proc_stack, 1},
    {"stats", inspect_c_stats, 0},
    {"heap_stats", inspect_c_heap_stats, 0},
    {"heap_objects", inspect_c_heap_objects, 2},
    {"oom_last", inspect_c_oom_last, 0},
    {NULL, NULL, 0},
};

void vm_load_self(VM *vm) { vm_register_module(vm, "inspect", inspect_funcs, 11); }
