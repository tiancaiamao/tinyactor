/* trace_decode.c — decode the binary trace sink file ring (src/trace.c).
 *
 * Usage: trace_decode [--perfetto] <trace-*.bin>...
 *   default: one JSON object per record (jsonl)
 *   --perfetto: {"traceEvents":[...]} wrapper for trace_processor / Perfetto
 *
 * The decoder accepts both the bounded trace ring and the append-only
 * trace-spans.bin ledger. Ledger copies of span records are deduped. Perfetto
 * output drops orphan B/E records; JSONL keeps every distinct raw record.
 *
 * The decoder only understands the 64B file header + 16B record envelope.
 * Runtime payloads are decoded by kind; BUSINESS payloads stay opaque JSON
 * (only the {name, phase, cat} shape is read for the Perfetto wrapper).
 * Records from all files are merged by timestamp.
 */
#if defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#define TRACE_MAGIC "TATRACE1"
#define TRACE_VERSION 1u
#define TRACE_HEADER 64u
#define TRACE_REC_HDR 16u

enum { TR_SPAWN = 1, TR_SEND, TR_DIE, TR_RUN, TR_PARK, TR_GC, TR_BIZ, TR_DROP, TR_SPAN };

typedef struct {
    int64_t ts;
    uint32_t len;
    uint16_t kind;
    uint32_t seq;
    unsigned char *payload;
    int skip;
    int64_t force_dur_us; /* unclosed B: render as X ending at the last record */
    uint64_t flow_id;     /* Chrome trace flow arrow: spawn/send -> run */
    uint64_t order;       /* stable tie-breaker for equal ts/seq/kind */
} Record;

typedef struct {
    Record *v;
    size_t n, cap;
    uint64_t next_order;
} Records;

static void push(Records *rs, Record r) {
    if (rs->n == rs->cap) {
        size_t cap = rs->cap ? rs->cap * 2 : 256;
        Record *v = realloc(rs->v, cap * sizeof(Record));
        if (!v) {
            fprintf(stderr, "trace_decode: OOM\n");
            exit(1);
        }
        rs->v = v;
        rs->cap = cap;
    }
    r.order = rs->next_order++;
    rs->v[rs->n++] = r;
}

static uint32_t rd32(const unsigned char *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static uint16_t rd16(const unsigned char *p) {
    uint16_t v;
    memcpy(&v, p, 2);
    return v;
}

static int64_t rd64(const unsigned char *p) {
    int64_t v;
    memcpy(&v, p, 8);
    return v;
}

static void decode_file(Records *rs, const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "trace_decode: cannot open %s\n", path);
        exit(1);
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        fprintf(stderr, "trace_decode: cannot seek %s\n", path);
        exit(1);
    }
    long sz = ftell(f);
    rewind(f);
    if (sz < (long)TRACE_HEADER) {
        fprintf(stderr, "trace_decode: %s: too short for a header\n", path);
        exit(1);
    }
    unsigned char *buf = malloc((size_t)sz);
    if (!buf || fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        fprintf(stderr, "trace_decode: %s: read failed\n", path);
        exit(1);
    }
    fclose(f);
    if (memcmp(buf, TRACE_MAGIC, 8) || rd32(buf + 8) != TRACE_VERSION ||
        rd32(buf + 12) != TRACE_HEADER) {
        fprintf(stderr, "trace_decode: %s: bad trace header\n", path);
        exit(1);
    }
    uint32_t seq = (uint32_t)rd64(buf + 32);
    const char *slash = strrchr(path, '/');
    const char *base = slash ? slash + 1 : path;
    int ledger = !strcmp(base, "trace-spans.bin");
    size_t pos = TRACE_HEADER;
    while (pos + TRACE_REC_HDR <= (size_t)sz) {
        int64_t ts = rd64(buf + pos);
        uint32_t len = rd32(buf + pos + 8);
        uint16_t kind = rd16(buf + pos + 12);
        if (len > (size_t)sz - pos - TRACE_REC_HDR) {
            fprintf(stderr, "trace_decode: %s: truncated record at %zu\n", path, pos);
            break;
        }
        if (kind >= TR_SPAWN && kind <= TR_SPAN) {
            Record r = {.ts = ts, .len = len, .kind = kind, .seq = seq};
            if (kind == TR_SPAN && !ledger)
                r.kind = TR_BIZ;
            if (len) {
                r.payload = malloc(len);
                if (!r.payload) {
                    fprintf(stderr, "trace_decode: OOM\n");
                    exit(1);
                }
                memcpy(r.payload, buf + pos + TRACE_REC_HDR, len);
            }
            push(rs, r);
        }
        pos += TRACE_REC_HDR + len;
    }
    free(buf);
}

/* rotate_file rewrites index-named files, so glob/argv order is not emission
 * order after a wrap. mtime is refreshed on each rewrite and restores it. */
typedef struct {
    const char *path;
    int64_t mtime_ns;
} InputFile;

static int64_t stat_mtime_ns(const struct stat *st) {
#ifdef __APPLE__
    return (int64_t)st->st_mtimespec.tv_sec * 1000000000 + st->st_mtimespec.tv_nsec;
#elif defined(__linux__)
    return (int64_t)st->st_mtim.tv_sec * 1000000000 + st->st_mtim.tv_nsec;
#else
    return (int64_t)st->st_mtime * 1000000000;
#endif
}

static int cmp_input_file(const void *x, const void *y) {
    const InputFile *a = x, *b = y;
    if (a->mtime_ns != b->mtime_ns)
        return a->mtime_ns < b->mtime_ns ? -1 : 1;
    return strcmp(a->path, b->path);
}

static int cmp_record(const void *x, const void *y) {
    const Record *a = x, *b = y;
    if (a->ts != b->ts)
        return a->ts < b->ts ? -1 : 1;
    if (a->seq != b->seq)
        return a->seq < b->seq ? -1 : 1;
    if (a->kind != b->kind)
        return a->kind < b->kind ? -1 : 1;
    return a->order < b->order ? -1 : a->order > b->order ? 1 : 0;
}

/* trace-spans.bin duplicates ring B/E records; normal emits are never deduped. */
static int same_span_copy(const Record *a, const Record *b) {
    int pair =
        (a->kind == TR_BIZ && b->kind == TR_SPAN) || (a->kind == TR_SPAN && b->kind == TR_BIZ);
    return pair && a->ts == b->ts && a->len == b->len &&
           (!a->len || !memcmp(a->payload, b->payload, a->len));
}

static void dedup_business(Records *rs) {
    size_t w = 0;
    for (size_t i = 0; i < rs->n; i++) {
        if (rs->v[i].kind == TR_SPAN) {
            int duplicate = 0;
            /* Ledger records carry seq=0, so they sort before ring copies. */
            for (size_t k = i + 1; k < rs->n && rs->v[k].ts == rs->v[i].ts; k++) {
                if (same_span_copy(&rs->v[i], &rs->v[k])) {
                    duplicate = 1;
                    break;
                }
            }
            for (size_t k = w; k > 0 && rs->v[k - 1].ts == rs->v[i].ts; k--) {
                if (same_span_copy(&rs->v[i], &rs->v[k - 1])) {
                    duplicate = 1;
                    break;
                }
            }
            if (duplicate) {
                free(rs->v[i].payload);
                continue;
            }
        }
        rs->v[w++] = rs->v[i];
    }
    rs->n = w;
}

static const char *kind_name(uint16_t kind) {
    switch (kind) {
    case TR_SPAWN:
        return "spawn";
    case TR_SEND:
        return "send";
    case TR_DIE:
        return "die";
    case TR_RUN:
        return "run";
    case TR_PARK:
        return "park";
    case TR_GC:
        return "gc";
    case TR_BIZ:
    case TR_SPAN:
        return "business";
    case TR_DROP:
        return "drop";
    default:
        return "unknown";
    }
}

/* 原样嵌入 JSON 对象；非对象则按 JSON 字符串转义（payload 不透明）。 */
static void print_json_value(const unsigned char *p, uint32_t len) {
    if (len && p[0] == '{') {
        fwrite(p, 1, len, stdout);
        return;
    }
    putchar('"');
    for (uint32_t i = 0; i < len; i++) {
        unsigned char c = p[i];
        if (c == '"' || c == '\\')
            printf("\\%c", c);
        else if (c < 0x20)
            printf("\\u%04x", c);
        else
            putchar(c);
    }
    putchar('"');
}

static int32_t field(const Record *r, int i) {
    int32_t v = 0;
    if (r->len >= (uint32_t)(i + 1) * 4)
        memcpy(&v, r->payload + i * 4, 4);
    return v;
}

/* Read one JSON value; objects/arrays are bracket-balanced, strings quote-balanced. */
static char *json_value_field(const unsigned char *p, uint32_t len, const char *key,
                              uint32_t *out_len) {
    size_t klen = strlen(key);
    for (uint32_t i = 0; i + klen + 2 < len; i++) {
        if (p[i] != '"' || memcmp(p + i + 1, key, klen) || p[i + 1 + klen] != '"')
            continue;
        uint32_t j = i + (uint32_t)klen + 2;
        while (j < len && (p[j] == ' ' || p[j] == '\t' || p[j] == '\n' || p[j] == '\r'))
            j++;
        if (j >= len || p[j] != ':')
            return NULL;
        j++;
        while (j < len && (p[j] == ' ' || p[j] == '\t' || p[j] == '\n' || p[j] == '\r'))
            j++;
        if (j >= len)
            return NULL;
        uint32_t start = j;
        unsigned char open = p[j];
        if (open == '{' || open == '[') {
            unsigned char close = open == '{' ? '}' : ']';
            int depth = 0, in_str = 0, esc = 0;
            for (; j < len; j++) {
                unsigned char c = p[j];
                if (in_str) {
                    if (esc)
                        esc = 0;
                    else if (c == '\\')
                        esc = 1;
                    else if (c == '"')
                        in_str = 0;
                    continue;
                }
                if (c == '"')
                    in_str = 1;
                else if (c == open)
                    depth++;
                else if (c == close) {
                    depth--;
                    if (depth == 0) {
                        j++;
                        break;
                    }
                }
            }
            if (depth != 0)
                return NULL;
        } else if (open == '"') {
            j++;
            int esc = 0;
            for (; j < len; j++) {
                if (esc) {
                    esc = 0;
                    continue;
                }
                if (p[j] == '\\') {
                    esc = 1;
                    continue;
                }
                if (p[j] == '"') {
                    j++;
                    break;
                }
            }
        } else {
            while (j < len && p[j] != ',' && p[j] != '}' && p[j] != ']' && p[j] != ' ' &&
                   p[j] != '\t' && p[j] != '\n' && p[j] != '\r')
                j++;
        }
        *out_len = j - start;
        char *out = malloc(*out_len + 1);
        if (!out)
            exit(1);
        memcpy(out, p + start, *out_len);
        out[*out_len] = 0;
        return out;
    }
    return NULL;
}

static int32_t json_int_field(const unsigned char *p, uint32_t len, const char *key) {
    uint32_t vlen = 0;
    char *v = json_value_field(p, len, key, &vlen);
    if (!v)
        return 0;
    long n = strtol(v, NULL, 10);
    free(v);
    return (int32_t)n;
}

/* Read a quoted JSON key's string value; escape sequences stay verbatim. */
static char *json_string_field(const unsigned char *p, uint32_t len, const char *key) {
    size_t klen = strlen(key);
    for (uint32_t i = 0; i < len; i++) {
        if (i + (uint32_t)klen + 2 >= len)
            continue;
        if (p[i] != '"' || memcmp(p + i + 1, key, klen) || p[i + 1 + klen] != '"')
            continue;
        uint32_t j = i + (uint32_t)klen + 2;
        while (j < len && (p[j] == ' ' || p[j] == '\t' || p[j] == '\n'))
            j++;
        if (j >= len || p[j] != ':')
            continue;
        j++;
        while (j < len && (p[j] == ' ' || p[j] == '\t' || p[j] == '\n'))
            j++;
        if (j >= len || p[j] != '"')
            return NULL;
        uint32_t start = ++j;
        while (j < len) {
            if (p[j] == '\\' && j + 1 < len) {
                j += 2;
                continue;
            }
            if (p[j] == '"')
                break;
            j++;
        }
        if (j >= len)
            return NULL;
        char *out = malloc(j - start + 1);
        if (!out)
            exit(1);
        memcpy(out, p + start, j - start);
        out[j - start] = 0;
        return out;
    }
    return NULL;
}

static void print_jsonl(const Record *r) {
    printf("{\"ts_ns\":%" PRId64 ",\"file\":%u,\"kind\":\"%s\"", r->ts, r->seq, kind_name(r->kind));
    if (r->flow_id)
        printf(",\"flow_id\":%" PRIu64, r->flow_id);
    if (r->kind >= TR_SPAWN && r->kind <= TR_GC) {
        printf(",\"a\":%d,\"b\":%d,\"c\":%d", field(r, 0), field(r, 1), field(r, 2));
    } else if (r->kind == TR_DROP) {
        printf(",\"count\":%d", field(r, 0));
    } else if (r->kind == TR_BIZ || r->kind == TR_SPAN) {
        printf(",\"payload\":");
        print_json_value(r->payload, r->len);
    }
    printf("}\n");
}

static void print_perfetto(const Record *r) {
    int64_t us = r->ts / 1000;
    switch (r->kind) {
    case TR_RUN: {
        int64_t dur_us = (int64_t)field(r, 2) / 1000;
        int64_t start_us = us - dur_us;
        if (start_us < 0)
            start_us = 0;
        printf("{\"name\":\"run\",\"cat\":\"sched\",\"ph\":\"X\",\"ts\":%" PRId64 ","
               "\"pid\":1,\"tid\":%d,\"dur\":%" PRId64 "",
               start_us, field(r, 0), dur_us);
        if (r->flow_id)
            printf(",\"flow_ids\":[%" PRIu64 "]", r->flow_id);
        putchar('}');
        break;
    }
    case TR_GC:
        printf("{\"name\":\"gc\",\"cat\":\"sched\",\"ph\":\"i\",\"ts\":%" PRId64 ","
               "\"pid\":1,\"tid\":%d,\"s\":\"t\","
               "\"args\":{\"live\":%d,\"dur_us\":%" PRId64 "}}",
               us, field(r, 0), field(r, 1), (int64_t)field(r, 2) / 1000);
        break;
    case TR_SPAWN:
    case TR_SEND:
    case TR_DIE:
    case TR_PARK: {
        const char *names[] = {"spawn", "send", "die", NULL, "park"};
        const char *args[] = {"child", "to", "reason", NULL, NULL};
        int i = r->kind - TR_SPAWN;
        printf("{\"name\":\"%s\",\"cat\":\"sched\",\"ph\":\"i\",\"ts\":%" PRId64 ","
               "\"pid\":1,\"tid\":%d,\"s\":\"t\"",
               names[i], us, field(r, 0));
        if (args[i])
            printf(",\"args\":{\"%s\":%d}", args[i], field(r, 1));
        if (r->flow_id)
            printf(",\"flow_ids\":[%" PRIu64 "]", r->flow_id);
        putchar('}');
        break;
    }
    case TR_DROP:
        printf("{\"name\":\"drop\",\"cat\":\"trace\",\"ph\":\"i\",\"ts\":%" PRId64 ","
               "\"pid\":1,\"tid\":1,\"s\":\"t\",\"args\":{\"count\":%d}}",
               us, field(r, 0));
        break;
    case TR_BIZ:
    case TR_SPAN: {
        char *name = json_string_field(r->payload, r->len, "name");
        char *cat = json_string_field(r->payload, r->len, "cat");
        char *phase = json_string_field(r->payload, r->len, "phase");
        uint32_t fields_len = 0;
        char *fields = json_value_field(r->payload, r->len, "fields", &fields_len);
        int32_t dur_ms = json_int_field(r->payload, r->len, "dur_ms");
        if (!dur_ms)
            dur_ms = json_int_field(r->payload, r->len, "duration_ms");
        const char *ph = "i";
        if (r->force_dur_us) {
            /* Still-open span (live or killed run): a B with no E in the files.
             * Perfetto drops unclosed slices, so close it at the last record. */
            ph = "X";
        } else if (phase && phase[1] == 0) {
            if (strchr("XBE", phase[0]))
                ph = phase;
            else if (phase[0] == 'I' || phase[0] == 'i')
                ph = "i";
        }
        printf("{\"name\":\"%s\",\"cat\":\"%s\",\"ph\":\"%s\",\"ts\":%" PRId64 ","
               "\"pid\":1,\"tid\":1",
               name ? name : "business", cat ? cat : "biz", ph, us);
        if (r->force_dur_us)
            printf(",\"dur\":%lld", (long long)r->force_dur_us);
        else if (!strcmp(ph, "X") && dur_ms > 0)
            printf(",\"dur\":%lld", (long long)dur_ms * 1000);
        if (!strcmp(ph, "i"))
            fputs(",\"s\":\"t\"", stdout);
        fputs(",\"args\":", stdout);
        if (fields && fields_len && fields[0] == '{')
            fwrite(fields, 1, fields_len, stdout);
        else
            fputs("{}", stdout);
        putchar('}');
        free(name);
        free(cat);
        free(phase);
        free(fields);
        break;
    }
    }
}

/* Perfetto does not tolerate orphan B/E: ring rotation can truncate spans.
 * Orphan E halves are dropped, and so are B halves whose E never landed
 * (crash, kill, or a span that is still open while the run is live) — except
 * that a trailing open B is kept and closed at the last record timestamp, so
 * prompt/turn/event_loop stay visible for a running or stuck run. */
static void drop_unbalanced_spans(Records *rs) {
    size_t nspan = 0;
    int64_t last_ts = 0;
    for (size_t i = 0; i < rs->n; i++) {
        if (rs->v[i].ts > last_ts)
            last_ts = rs->v[i].ts;
    }
    int *idx = malloc((rs->n ? rs->n : 1) * sizeof(int));
    if (!idx)
        exit(1);
    for (size_t i = 0; i < rs->n; i++) {
        if (rs->v[i].kind != TR_BIZ && rs->v[i].kind != TR_SPAN)
            continue;
        char *ph = json_string_field(rs->v[i].payload, rs->v[i].len, "phase");
        if (ph && ph[1] == 0 && (ph[0] == 'B' || ph[0] == 'E')) {
            rs->v[i].skip = 1;
            idx[nspan++] = (int)i;
        }
        free(ph);
    }
    if (!nspan) {
        free(idx);
        return;
    }
    unsigned char *done = calloc(nspan, 1);
    if (!done)
        exit(1);
    for (size_t a = 0; a < nspan; a++) {
        if (done[a])
            continue;
        char *sid = json_string_field(rs->v[idx[a]].payload, rs->v[idx[a]].len, "spanId");
        size_t *group = malloc(nspan * sizeof(size_t));
        if (!group)
            exit(1);
        size_t g = 0;
        for (size_t b = a; b < nspan; b++) {
            if (done[b])
                continue;
            char *s = json_string_field(rs->v[idx[b]].payload, rs->v[idx[b]].len, "spanId");
            int same = (!sid && !s) || (sid && s && !strcmp(sid, s));
            free(s);
            if (same) {
                group[g++] = b;
                done[b] = 1;
            }
        }
        int want_begin = 1;
        size_t last_begin = (size_t)-1;
        for (size_t k = 0; k < g; k++) {
            Record *r = &rs->v[idx[group[k]]];
            char *ph = json_string_field(r->payload, r->len, "phase");
            int is_b = ph && ph[1] == 0 && ph[0] == 'B';
            int is_e = ph && ph[1] == 0 && ph[0] == 'E';
            if (want_begin && is_b) {
                r->skip = 0;
                last_begin = group[k];
                want_begin = 0;
            } else if (!want_begin && is_e) {
                r->skip = 0;
                want_begin = 1;
            } else {
                r->skip = 1;
            }
            free(ph);
        }
        if (!want_begin && last_begin != (size_t)-1) {
            Record *open = &rs->v[idx[last_begin]];
            int64_t dur_us = (last_ts - open->ts) / 1000;
            if (dur_us < 1)
                dur_us = 1;
            open->force_dur_us = dur_us;
            open->skip = 0;
        }
        free(group);
        free(sid);
    }
    free(done);
    free(idx);
}

/* link_runtime_flows — Chrome trace flow arrows from the causal runtime pair.
 *
 * SEND(from, to) and SPAWN(parent, child) are instant records at the cause;
 * RUN(pid, dur_ns) is written when the actor's scheduling slice ends, so its
 * record follows the cause in emission order even though its timestamp is the
 * end of the slice. Pair every pending cause for a target actor with that
 * actor's next RUN record; the decoder then puts the same flow id on all
 * records of the chain (spawn/send -> run).
 */
typedef struct {
    int target;
    size_t cause;
} PendingFlow;

static void link_runtime_flows(Records *rs) {
    PendingFlow *pending = NULL;
    size_t n = 0, cap = 0;
    uint64_t next_id = 1;
    for (size_t i = 0; i < rs->n; i++) {
        Record *r = &rs->v[i];
        if (r->kind == TR_SEND || r->kind == TR_SPAWN) {
            int target = field(r, 1);
            if (target <= 0)
                continue;
            if (n == cap) {
                size_t new_cap = cap ? cap * 2 : 64;
                PendingFlow *v = realloc(pending, new_cap * sizeof(*v));
                if (!v)
                    exit(1);
                pending = v;
                cap = new_cap;
            }
            pending[n].target = target;
            pending[n].cause = i;
            n++;
        } else if (r->kind == TR_RUN) {
            int pid = field(r, 0);
            size_t matched = 0;
            for (size_t k = n; k > 0; k--) {
                if (pending[k - 1].target != pid)
                    continue;
                rs->v[pending[k - 1].cause].flow_id = next_id;
                pending[k - 1] = pending[n - 1];
                n--;
                matched++;
            }
            if (matched)
                r->flow_id = next_id++;
        }
    }
    free(pending);
}

int main(int argc, char **argv) {
    int perfetto = 0, i = 1;
    if (i < argc && !strcmp(argv[i], "--perfetto")) {
        perfetto = 1;
        i++;
    }
    if (i == argc) {
        fprintf(stderr, "usage: %s [--perfetto] <trace-*.bin>...\n", argv[0]);
        return 1;
    }
    Records rs = {0};
    int nfiles = argc - i;
    InputFile *files = calloc((size_t)nfiles, sizeof(*files));
    if (!files) {
        fprintf(stderr, "trace_decode: OOM\n");
        return 1;
    }
    for (int k = 0; k < nfiles; k++) {
        struct stat st;
        files[k].path = argv[i + k];
        if (stat(files[k].path, &st) != 0) {
            fprintf(stderr, "trace_decode: cannot stat %s\n", files[k].path);
            return 1;
        }
        files[k].mtime_ns = stat_mtime_ns(&st);
    }
    qsort(files, (size_t)nfiles, sizeof(*files), cmp_input_file);
    for (int k = 0; k < nfiles; k++)
        decode_file(&rs, files[k].path);
    free(files);
    link_runtime_flows(&rs);
    qsort(rs.v, rs.n, sizeof(Record), cmp_record);
    dedup_business(&rs);
    if (perfetto)
        drop_unbalanced_spans(&rs);
    if (perfetto)
        fputs("{\"traceEvents\":[", stdout);
    int first = 1;
    for (size_t j = 0; j < rs.n; j++) {
        if (perfetto && rs.v[j].skip)
            continue;
        if (perfetto) {
            if (!first)
                putchar(',');
            first = 0;
            print_perfetto(&rs.v[j]);

        } else {
            print_jsonl(&rs.v[j]);
        }
    }
    if (perfetto)
        fputs("]}\n", stdout);
    for (size_t j = 0; j < rs.n; j++)
        free(rs.v[j].payload);
    free(rs.v);
    return 0;
}