/*
 * json.c — JSON DOM parser + canonical string escape (issue #672)
 *
 *   json.raw_parse(text)   -> Json | String | -1
 *   json.raw_escape(s)     -> String | -1
 *
 * raw_parse builds the DOM in C over a pointer-advancing scanner — the
 * lib/json.ta mpc-grammar walk it replaces was O(n^2) (skip_ws /
 * index_of_char re-scanned the whole prefix per token; a 474 KB document
 * took ~17 s, the same text now parses in well under 100 ms). On success
 * the value comes back as the json.* ADT the VM already knows:
 *   JStr/JInt/JFloat/JBool -> (tuple json.X payload)
 *   JNull                  -> the bare symbol json.JNull
 *   JArr(items)            -> cons list in document order
 *   JObj(fields)           -> cons list of (tuple dict.Entry key value)
 *                             in document order — C cannot build the TA
 *                             dict, so lib/json.ta lifts each JObj payload
 *                             through dict.str_from_list (sort+dedup,
 *                             duplicate keys: last wins, same as the
 *                             dict.insert walk it replaces)
 * On failure it returns a PRE-FORMATTED error string
 * "line L, col C: msg" — byte-identical to mpc.fmt_err over the same
 * (msg, pos) pairs the TA grammar produced (see test/module/json-mpc.ta;
 * every decision point below was probed against the old implementation).
 * A non-String argument is the C hard-error signal -1 (docs/c-module.md);
 * the typed wrapper in lib/json.ta cannot produce it.
 *
 * raw_escape runs the shared jc_json_string (lib/json_core.h): the one
 * escape policy for json.write / prof.c / inspect.c — " \ escaped,
 * \n\r\t\b\f short forms, other < 0x20 as \u00XX, invalid UTF-8 -> '?'
 * (the single visible change vs the old lib/json.ta write_escape, which
 * passed invalid bytes through unvalidated).
 *
 * Floats must round-trip bit-exactly through json.write(parse(text)): the
 * Horner/scaling chain below replicates the old TA arithmetic operation
 * for operation (10.0^k by repeated multiplication, overflow guard
 * w > 17.0 * 10^307 on every multiply, exponent digits saturating at
 * 100000, underflow degrading to 0.0). strtod would agree on most inputs
 * and silently diverge by 1 ulp on others — the corpus golden tests pin
 * re-serialized output, so no strtod.
 *
 * Registration follows the encoding-module lazy-dylib convention: raw_*
 * names (a C name equal to a public TA name would be called directly by
 * codegen and bypass the lift in lib/json.ta).
 */

#include "lib/json_core.h"
#include "ta.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* growable byte buffer (module-local malloc state, no globals; freed
 * before the cfunc returns — val_string copies). */
typedef struct {
    char *data;
    int len;
    int cap;
} JBuf;

static void jbuf_grow(JBuf *b, int need) {
    if (b->len + need <= b->cap)
        return;
    int cap = b->cap ? b->cap : 64;
    while (cap < b->len + need)
        cap *= 2;
    char *nd = realloc(b->data, (size_t)cap);
    /* OOM mid-parse: abort like val_string does (a cfunc has no channel to
     * report "out of memory" as a value). */
    if (!nd)
        abort();
    b->data = nd;
    b->cap = cap;
}

static void jbuf_put(JBuf *b, const char *s, int n) {
    if (n <= 0)
        return;
    jbuf_grow(b, n);
    memcpy(b->data + b->len, s, (size_t)n);
    b->len += n;
}

/* jc sink so jc_json_string can target the JBuf directly */
static void jbuf_sink(void *ctx, const char *s, int n) { jbuf_put((JBuf *)ctx, s, n); }

/* ------------------------------------------------------------------ parser */

#define JC_MAX_DEPTH 512
/* int48_max = 2^47 - 1 — the VM integer the number grammar accepts. */
#define JC_INT48_MAX 140737488355327LL

typedef struct {
    Proc *p;
    const char *s; /* input bytes; stable across our allocations (the GC
                    * gate is closed for the whole ccall — no collection,
                    * no movement) */
    int n;
    int failed; /* set once; msg/epos then stay fixed */
    const char *msg;
    int epos;
    /* ADT tags + JNull, interned once per parse */
    Val t_str, t_int, t_float, t_bool, t_arr, t_obj, t_entry, v_null;
} Jc;

/* byte at i, -1 past the end — same convention as str.char_at */
static int jc_byte_at(const Jc *j, int i) {
    if (i >= j->n)
        return -1;
    return (unsigned char)j->s[i];
}

static int jc_is_ws(int c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

static int jc_skip_ws(const Jc *j, int i) {
    while (i < j->n && jc_is_ws((unsigned char)j->s[i]))
        i++;
    return i;
}

static int jc_is_digit(int c) { return c >= '0' && c <= '9'; }

/* hex digit value, or -1 */
static int jc_hex_val(int c) {
    if (jc_is_digit(c))
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static void jc_fail(Jc *j, const char *msg, int pos) {
    if (!j->failed) {
        j->failed = 1;
        j->msg = msg;
        j->epos = pos;
    }
}

/* (tuple tag payload) — the two-slot shape every payload-carrying json.*
 * variant compiles to (slot 0 = tag symbol, slot 1 = payload). */
static Val jc_tagged(const Jc *j, Val tag, Val payload) {
    Val t = val_tuple_new(j->p, 2);
    val_as_tuple(t)->slot[0] = tag;
    val_as_tuple(t)->slot[1] = payload;
    return t;
}

/* UTF-8 encode a codepoint (from \u escapes; always in range — lone
 * surrogates are rejected before this runs), same arithmetic as the old
 * utf8_encode. Appends to b. */
static void jc_utf8_encode(JBuf *b, int cp) {
    char out[4];
    if (cp < 128) {
        out[0] = (char)cp;
        jbuf_put(b, out, 1);
    } else if (cp < 2048) {
        out[0] = (char)(192 + cp / 64);
        out[1] = (char)(128 + cp % 64);
        jbuf_put(b, out, 2);
    } else if (cp < 65536) {
        out[0] = (char)(224 + cp / 4096);
        out[1] = (char)(128 + (cp / 64) % 64);
        out[2] = (char)(128 + cp % 64);
        jbuf_put(b, out, 3);
    } else {
        out[0] = (char)(240 + cp / 262144);
        out[1] = (char)(128 + (cp / 4096) % 64);
        out[2] = (char)(128 + (cp / 64) % 64);
        out[3] = (char)(128 + cp % 64);
        jbuf_put(b, out, 4);
    }
}

/* 4 hex digits at s[i] -> value, or -1 (also bounds-checked: a \u at end
 * of input yields -1, reported as an escape error by the caller) */
static int jc_hex4(const Jc *j, int i) {
    int v = 0;
    for (int k = 0; k < 4; k++) {
        if (i + k >= j->n)
            return -1;
        int h = jc_hex_val((unsigned char)j->s[i + k]);
        if (h < 0)
            return -1;
        v = v * 16 + h;
    }
    return v;
}

/* parse a JSON string; i is just past the opening quote. On success fills
 * *out with the json.JStr value and returns the index past the closing
 * quote. Escaped pieces and plain runs append to one buffer, joined by a
 * single val_string — linear in the string's byte length. */
static int jc_string_body(Jc *j, int i, JBuf *acc, Val *out) {
    for (;;) {
        /* plain run: up to the first quote, backslash, or byte < 0x20 */
        int e = i;
        while (e < j->n) {
            unsigned char c = (unsigned char)j->s[e];
            if (c == '"' || c == '\\' || c < 0x20)
                break;
            e++;
        }
        jbuf_put(acc, j->s + i, e - i);
        int c = jc_byte_at(j, e);
        if (c == '"') {
            *out = jc_tagged(j, j->t_str, val_string(j->p, acc->data, acc->len));
            return e + 1;
        }
        if (c != '\\') {
            /* a byte < 0x20 is a raw control character; end of input is
             * ALSO reported here (char_at = -1 passes the < ' ' test in the
             * old walk, so "unterminated string" never fired — kept
             * byte-identical, see the probe in the PR description). */
            jc_fail(j, "raw control character in string", e);
            return -1;
        }
        /* one escape sequence at e == '\\' */
        if (e + 1 >= j->n) {
            jc_fail(j, "unterminated escape", e);
            return -1;
        }
        int esc = (unsigned char)j->s[e + 1];
        if (esc == 'u') {
            int hi = jc_hex4(j, e + 2);
            if (hi < 0) {
                jc_fail(j, "expecting 4 hex digits after \\u", e);
                return -1;
            }
            if (hi >= 55296 && hi <= 56319) {
                /* high surrogate: the next sequence must be \uDC00-\uDFFF */
                if (e + 7 < j->n && j->s[e + 6] == '\\' && j->s[e + 7] == 'u') {
                    int lo = jc_hex4(j, e + 8);
                    if (lo >= 56320 && lo <= 57343) {
                        int cp = 65536 + (hi - 55296) * 1024 + (lo - 56320);
                        jc_utf8_encode(acc, cp);
                        i = e + 12;
                        continue;
                    }
                    jc_fail(j, "invalid low surrogate after high surrogate", e);
                    return -1;
                }
                jc_fail(j, "lone high surrogate", e);
                return -1;
            }
            if (hi >= 56320 && hi <= 57343) {
                jc_fail(j, "lone low surrogate", e);
                return -1;
            }
            jc_utf8_encode(acc, hi);
            i = e + 6;
            continue;
        }
        /* simple escape: one byte */
        char b;
        switch (esc) {
        case '"':
        case '\\':
        case '/':
            b = (char)esc;
            break;
        case 'b':
            b = '\b';
            break;
        case 'f':
            b = '\f';
            break;
        case 'n':
            b = '\n';
            break;
        case 'r':
            b = '\r';
            break;
        case 't':
            b = '\t';
            break;
        default:
            jc_fail(j, "invalid escape character", e + 1);
            return -1;
        }
        jbuf_put(acc, &b, 1);
        i = e + 2;
    }
}

static int jc_string(Jc *j, int i, Val *out) {
    JBuf acc = {0, 0, 0};
    int r = jc_string_body(j, i, &acc, out);
    free(acc.data);
    return r;
}

/* 10.0^k for k >= 0 by repeated multiplication — the old pow10f chain,
 * kept operation-for-operation so every rounded intermediate matches. */
static double jc_pow10f(int k) {
    double r = 1.0;
    for (int i = 0; i < k; i++)
        r = 10.0 * r;
    return r;
}

/* overflow threshold: ~1.7e308, just below DBL_MAX (the VM cannot
 * represent -Inf, so magnitudes above it are refused on both signs) */
static double jc_float_max(void) { return 17.0 * jc_pow10f(307); }

/* digits [a,b) through the Horner accumulator, -1 once the magnitude
 * passes jc_float_max() (also catches any inf; the caller points the
 * error at the literal's start). */
static int jc_float_acc(const Jc *j, int a, int b, double *w) {
    for (int k = a; k < b; k++) {
        double d = (double)(j->s[k] - '0');
        *w = *w * 10.0 + d;
        if (*w > jc_float_max())
            return -1;
    }
    return 0;
}

/* scale m by 10^e10 (e10 may be negative), -1 on overflow; overflow
 * checked on every multiply, underflow degrades to 0.0 (accepted,
 * RFC-typical) via the m == 0.0 short-circuit. */
static int jc_float_scale(double *m, int e10) {
    if (*m == 0.0)
        return 0;
    while (e10 > 0) {
        *m = *m * 10.0;
        if (*m > jc_float_max())
            return -1;
        e10--;
    }
    while (e10 < 0) {
        *m = *m / 10.0;
        e10++;
    }
    return 0;
}

/* exponent digits [a,b) -> signed value, saturating at 100000 so huge
 * exponent strings cannot wrap or loop forever */
static int jc_exp_acc(const Jc *j, int a, int b, int neg) {
    int v = 0;
    for (int k = a; k < b; k++) {
        if (v >= 100000)
            return neg ? -100000 : 100000;
        v = v * 10 + (j->s[k] - '0');
    }
    return neg ? -v : v;
}

/* number = "-"? int frac? exp? — the mpc.opt semantics kept: an incomplete
 * frac/exp rewinds to before its first character, so "1." parses as 1 and
 * the leftover '.' fails in the enclosing structure; int = "0" | [1-9]
 * [0-9]* so "01" is 0 followed by trailing garbage. On success fills *out
 * and returns the index past the number. Conversion errors point at the
 * literal's start (start), exactly as the old err_at calls did. */
static int jc_number(Jc *j, int i, int start, Val *out) {
    int p = i;
    int neg = 0;
    if (p < j->n && j->s[p] == '-') {
        neg = 1;
        p++;
    }
    int int_a = p;
    if (p < j->n && j->s[p] == '0') {
        p++;
    } else if (p < j->n && j->s[p] >= '1' && j->s[p] <= '9') {
        while (p < j->n && jc_is_digit((unsigned char)j->s[p]))
            p++;
    } else {
        /* both grammar alternatives fail here and tie on position, so the
         * first one ("0") supplies the message — the old walk emitted
         * "expecting 0" and the probe pinned it */
        jc_fail(j, "expecting 0", p);
        return -1;
    }
    int int_b = p;
    int frac_a = -1, frac_b = -1;
    if (p < j->n && j->s[p] == '.') {
        int q = p + 1;
        if (q < j->n && jc_is_digit((unsigned char)j->s[q])) {
            frac_a = q;
            while (q < j->n && jc_is_digit((unsigned char)j->s[q]))
                q++;
            frac_b = q;
            p = q;
        }
    }
    int exp_neg = 0, exp_a = -1, exp_b = -1;
    if (p < j->n && (j->s[p] == 'e' || j->s[p] == 'E')) {
        int q = p + 1;
        if (q < j->n && (j->s[q] == '+' || j->s[q] == '-')) {
            exp_neg = j->s[q] == '-';
            q++;
        }
        if (q < j->n && jc_is_digit((unsigned char)j->s[q])) {
            exp_a = q;
            while (q < j->n && jc_is_digit((unsigned char)j->s[q]))
                q++;
            exp_b = q;
            p = q;
        }
    }

    if (frac_a < 0 && exp_a < 0) {
        /* JInt: accumulate with the same int48 overflow guard */
        long long v = 0;
        for (int k = int_a; k < int_b; k++) {
            int d = j->s[k] - '0';
            if (v > (JC_INT48_MAX - d) / 10) {
                jc_fail(j, "integer out of 48-bit range", start);
                return -1;
            }
            v = v * 10 + d;
        }
        *out = jc_tagged(j, j->t_int, val_int(neg ? -v : v));
        return p;
    }
    /* JFloat: one magnitude over "int ++ frac", scaled by
     * 10^(exp - #frac digits) */
    double w = 0.0;
    if (jc_float_acc(j, int_a, int_b, &w) < 0 ||
        (frac_a >= 0 && jc_float_acc(j, frac_a, frac_b, &w) < 0)) {
        jc_fail(j, "float overflow", start);
        return -1;
    }
    int ndigits = (frac_b >= 0 ? frac_b - frac_a : 0);
    int e10 = (exp_a >= 0 ? jc_exp_acc(j, exp_a, exp_b, exp_neg) : 0) - ndigits;
    if (jc_float_scale(&w, e10) < 0) {
        jc_fail(j, "float overflow", start);
        return -1;
    }
    if (neg)
        w = 0.0 - w;
    *out = jc_tagged(j, j->t_float, val_float(w));
    return p;
}

/* literal keyword check: byte-identical to mpc.lit — the text matches
 * wholesale or not at all; any mismatch is "expecting <kw>" at the
 * literal's start. Returns the index past the keyword, or -1 (no error
 * recorded; the caller supplies the message). */
static int jc_match_kw(const Jc *j, int i, const char *kw) {
    int len = (int)strlen(kw);
    if (i + len <= j->n && memcmp(j->s + i, kw, (size_t)len) == 0)
        return i + len;
    return -1;
}

/* in-place cons-list reversal (the list was just built by us) */
static Val jc_list_rev(Val l) {
    Val acc = val_nil();
    while (val_is_pair(l)) {
        HeapPair *hp = val_as_pair(l);
        Val next = hp->cdr;
        hp->cdr = acc;
        acc = l;
        l = next;
    }
    return acc;
}

static int jc_value(Jc *j, int i, int depth, Val *out);

/* array items; i is just past '['. Elements accumulate reversed, flipped
 * once at ']' — document order out. */
static int jc_array(Jc *j, int i, int depth, Val *out) {
    int i1 = jc_skip_ws(j, i);
    if (jc_byte_at(j, i1) == ']') {
        *out = jc_tagged(j, j->t_arr, val_nil());
        return i1 + 1;
    }
    Val acc = val_nil();
    for (;;) {
        Val v;
        int j0 = jc_value(j, i1, depth, &v);
        if (j0 < 0)
            return -1;
        int e = jc_skip_ws(j, j0);
        int c = jc_byte_at(j, e);
        if (c == ']') {
            acc = val_pair(j->p, v, acc); /* the element before ']' */
            *out = jc_tagged(j, j->t_arr, jc_list_rev(acc));
            return e + 1;
        }
        if (c != ',') {
            jc_fail(j, "expecting ',' or ']'", e);
            return -1;
        }
        acc = val_pair(j->p, v, acc);
        i1 = jc_skip_ws(j, e + 1);
    }
}

/* object members; i is just past '{'. Each member is a dict.Entry pair;
 * the payload list stays in document order — duplicate keys are resolved
 * by dict.str_from_list in lib/json.ta (last wins, same as the old
 * dict.insert walk). */
static int jc_object(Jc *j, int i, int depth, Val *out) {
    int i1 = jc_skip_ws(j, i);
    if (jc_byte_at(j, i1) == '}') {
        *out = jc_tagged(j, j->t_obj, val_nil());
        return i1 + 1;
    }
    Val acc = val_nil();
    for (;;) {
        /* key must start with '"' — otherwise the string scanner would run
         * past the closing '}' to end-of-input and report a confusing
         * control-character error */
        if (jc_byte_at(j, i1) != '"') {
            jc_fail(j, "expecting '\"' for object key", i1);
            return -1;
        }
        Val key;
        int jk = jc_string(j, i1 + 1, &key);
        if (jk < 0)
            return -1;
        int iv = jc_skip_ws(j, jk);
        if (jc_byte_at(j, iv) != ':') {
            jc_fail(j, "expecting ':' after object key", iv);
            return -1;
        }
        Val val;
        int jv0 = jc_value(j, jc_skip_ws(j, iv + 1), depth, &val);
        if (jv0 < 0)
            return -1;
        int jv = jc_skip_ws(j, jv0);
        Val entry = val_tuple_new(j->p, 3);
        val_as_tuple(entry)->slot[0] = j->t_entry;
        val_as_tuple(entry)->slot[1] = val_tuple_get(key, 1);
        val_as_tuple(entry)->slot[2] = val;
        acc = val_pair(j->p, entry, acc);
        int c = jc_byte_at(j, jv);
        if (c == '}') {
            *out = jc_tagged(j, j->t_obj, jc_list_rev(acc));
            return jv + 1;
        }
        if (c != ',') {
            jc_fail(j, "expecting ',' or '}'", jv);
            return -1;
        }
        i1 = jc_skip_ws(j, jv + 1);
    }
}

/* parse one value at i (i is at the first non-ws byte). depth counts the
 * nesting level of the value being parsed (1 = top level). Returns the
 * index past the value, or -1 with jc->failed set. */
static int jc_value(Jc *j, int i, int depth, Val *out) {
    if (depth > JC_MAX_DEPTH) {
        jc_fail(j, "nesting too deep (max 512 levels)", i);
        return -1;
    }
    int c = jc_byte_at(j, i);
    if (c == '[')
        return jc_array(j, i + 1, depth + 1, out);
    if (c == '{')
        return jc_object(j, i + 1, depth + 1, out);
    if (c == '"')
        return jc_string(j, i + 1, out);
    if (c == 't') {
        int e = jc_match_kw(j, i, "true");
        if (e < 0) {
            jc_fail(j, "expecting true", i);
            return -1;
        }
        *out = jc_tagged(j, j->t_bool, val_true());
        return e;
    }
    if (c == 'f') {
        int e = jc_match_kw(j, i, "false");
        if (e < 0) {
            jc_fail(j, "expecting false", i);
            return -1;
        }
        *out = jc_tagged(j, j->t_bool, val_false());
        return e;
    }
    if (c == 'n') {
        int e = jc_match_kw(j, i, "null");
        if (e < 0) {
            jc_fail(j, "expecting null", i);
            return -1;
        }
        *out = j->v_null;
        return e;
    }
    if (c == '-' || jc_is_digit(c))
        return jc_number(j, i, i, out);
    jc_fail(j, "expecting JSON value", i);
    return -1;
}

/* "line L, col C: msg" — the mpc.fmt_err algorithm, byte-for-byte: line is
 * 1 + newlines in [0,pos), col is pos-last_nl or pos+1; all byte offsets. */
static Val jc_error_string(Jc *j) {
    int line = 1, nl = -1;
    for (int k = 0; k < j->epos && k < j->n; k++) {
        if (j->s[k] == '\n') {
            line++;
            nl = k;
        }
    }
    int col = nl >= 0 ? j->epos - nl : j->epos + 1;
    int need = snprintf(NULL, 0, "line %d, col %d: %s", line, col, j->msg);
    char *buf = malloc((size_t)need + 1);
    if (!buf)
        abort();
    snprintf(buf, (size_t)need + 1, "line %d, col %d: %s", line, col, j->msg);
    Val r = val_string(j->p, buf, need);
    free(buf);
    return r;
}

/* full parse: one value, then whitespace, then end of input */
static Val jc_parse(VM *vm, Proc *p, const char *s, int n) {
    Jc j;
    j.p = p;
    j.s = s;
    j.n = n;
    j.failed = 0;
    j.msg = "";
    j.epos = 0;
    j.t_str = val_symbol((uint32_t)vm_intern_symbol(vm, "json.JStr"));
    j.t_int = val_symbol((uint32_t)vm_intern_symbol(vm, "json.JInt"));
    j.t_float = val_symbol((uint32_t)vm_intern_symbol(vm, "json.JFloat"));
    j.t_bool = val_symbol((uint32_t)vm_intern_symbol(vm, "json.JBool"));
    j.t_arr = val_symbol((uint32_t)vm_intern_symbol(vm, "json.JArr"));
    j.t_obj = val_symbol((uint32_t)vm_intern_symbol(vm, "json.JObj"));
    j.t_entry = val_symbol((uint32_t)vm_intern_symbol(vm, "dict.Entry"));
    j.v_null = val_symbol((uint32_t)vm_intern_symbol(vm, "json.JNull"));

    int i = jc_skip_ws(&j, 0);
    Val out;
    int vend = jc_value(&j, i, 1, &out);
    if (vend < 0)
        return jc_error_string(&j);
    int t = jc_skip_ws(&j, vend);
    if (t != j.n) {
        jc_fail(&j, "expecting end of input", t);
        return jc_error_string(&j);
    }
    return out;
}

/* ------------------------------------------------------------------ cfuncs */

static Val json_raw_parse(VM *vm, Proc *p, Val *args, int nargs) {
    (void)nargs;
    if (!val_is_string(args[0]))
        return val_int(-1);
    HeapString *hs = val_as_string(args[0]);
    return jc_parse(vm, p, hs->data, hs->len);
}

static Val json_raw_escape(VM *vm, Proc *p, Val *args, int nargs) {
    (void)vm;
    (void)nargs;
    if (!val_is_string(args[0]))
        return val_int(-1);
    HeapString *hs = val_as_string(args[0]);
    JBuf b = {0, 0, 0};
    jc_json_string(jbuf_sink, &b, hs->data, hs->len);
    Val r = val_string(p, b.data, b.len);
    free(b.data);
    return r;
}

static TaFunc json_funcs[] = {
    {"raw_parse", json_raw_parse, 1},
    {"raw_escape", json_raw_escape, 1},
    {NULL, NULL, 0},
};

/* Lazy module entry: the loader dlsym's "vm_load_self" after dlopen
 * (main.c find_cfunc_autoload) and vm_register_module builds the full
 * dotted names (json.raw_parse, json.raw_escape). */
void vm_load_self(VM *vm) {
    vm_register_module(vm, "json", json_funcs,
                       (int)(sizeof(json_funcs) / sizeof(json_funcs[0]) - 1));
}
