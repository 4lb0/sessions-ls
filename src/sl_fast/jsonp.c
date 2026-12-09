/* jsonp.c — a small strict JSON reader for JSONL transcripts.
 *
 * Only what the readers need: objects, arrays, strings, numbers, literals.
 * Values live in a per-line arena that json_arena_reset() recycles, so the
 * inner loop stays allocation-cheap.  Malformed input returns NULL, which
 * mirrors the `except json.JSONDecodeError: continue` in the Python code.
 */
#include "common.h"

#include <stdlib.h>
#include <string.h>

typedef struct ABlock {
    struct ABlock *next;
    size_t used;
    size_t cap;
    char mem[];
} ABlock;

#define ARENA_BLOCK 65536
#define JSON_MAX_DEPTH 256

static ABlock *arena = NULL;

static void *arena_alloc(size_t n)
{
    void *p;
    n = (n + 15) & ~(size_t)15;
    if (!arena || arena->cap - arena->used < n) {
        size_t cap = n > ARENA_BLOCK ? n : ARENA_BLOCK;
        ABlock *b = xmalloc(sizeof(ABlock) + cap);
        b->next = arena;
        b->used = 0;
        b->cap = cap;
        arena = b;
    }
    p = arena->mem + arena->used;
    arena->used += n;
    return p;
}

void json_arena_reset(void)
{
    while (arena && arena->next) {
        ABlock *next = arena->next;
        free(arena);
        arena = next;
    }
    if (arena) {
        if (arena->cap > 1024 * 1024) {
            free(arena);
            arena = NULL;
        } else {
            arena->used = 0;
        }
    }
}

typedef struct {
    const char *s;
    size_t len;
    size_t i;
    int depth;
} P;

static jval *jnew(jtype t)
{
    jval *v = arena_alloc(sizeof *v);
    memset(v, 0, sizeof *v);
    v->t = t;
    return v;
}


/* Length of a valid UTF-8 sequence at s (0 when invalid), mirroring the
 * strict decoder Python uses before json.loads(). */
static size_t utf8_seq(const char *s, size_t n)
{
    unsigned char c = (unsigned char)s[0];
    size_t need, k;
    uint32_t cp, min;

    if (c < 0x80)
        return 1;
    if ((c & 0xe0) == 0xc0) {
        need = 1;
        cp = c & 0x1f;
        min = 0x80;
    } else if ((c & 0xf0) == 0xe0) {
        need = 2;
        cp = c & 0x0f;
        min = 0x800;
    } else if ((c & 0xf8) == 0xf0) {
        need = 3;
        cp = c & 0x07;
        min = 0x10000;
    } else {
        return 0;
    }
    if (n < need + 1)
        return 0;
    for (k = 1; k <= need; k++) {
        unsigned char cc = (unsigned char)s[k];
        if ((cc & 0xc0) != 0x80)
            return 0;
        cp = (cp << 6) | (cc & 0x3f);
    }
    if (cp < min || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
        return 0;
    return need + 1;
}

/* Copies into the arena, replacing invalid bytes with U+FFFD like the
 * errors="replace" decode the Python readers do first. */
static char *arena_utf8_copy(const char *s, size_t n, size_t *outlen)
{
    size_t i, bad = 0;
    char *out;

    for (i = 0; i < n;) {
        size_t l = utf8_seq(s + i, n - i);
        if (!l) {
            bad++;
            i++;
        } else {
            i += l;
        }
    }
    if (!bad) {
        out = arena_alloc(n + 1);
        if (n)
            memcpy(out, s, n);
        out[n] = '\0';
        *outlen = n;
        return out;
    }
    {
        sbuf b;
        sb_init(&b);
        for (i = 0; i < n;) {
            size_t l = utf8_seq(s + i, n - i);
            if (!l) {
                sb_adds(&b, "\xef\xbf\xbd");
                i++;
            } else {
                sb_add(&b, s + i, l);
                i += l;
            }
        }
        *outlen = b.len;
        out = arena_alloc(b.len + 1);
        if (b.len)
            memcpy(out, b.p, b.len);
        out[b.len] = '\0';
        sb_free(&b);
        return out;
    }
}

static void skip_ws(P *p)
{
    while (p->i < p->len) {
        char c = p->s[p->i];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r')
            p->i++;
        else
            break;
    }
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

/* Parses a JSON string starting at the opening quote. */
static bool parse_string(P *p, const char **out, size_t *outlen)
{
    size_t start;
    if (p->i >= p->len || p->s[p->i] != '"')
        return false;
    p->i++;
    start = p->i;
    /* Fast path: no escapes, no control characters. */
    while (p->i < p->len) {
        unsigned char c = (unsigned char)p->s[p->i];
        if (c == '"') {
            *out = arena_utf8_copy(p->s + start, p->i - start, outlen);
            p->i++;
            return true;
        }
        if (c == '\\' || c < 0x20)
            break;
        p->i++;
    }
    if (p->i >= p->len)
        return false;
    {
        sbuf b;
        size_t run = start;
        sb_init(&b);
        for (;;) {
            unsigned char c;
            if (p->i >= p->len) {
                sb_free(&b);
                return false;
            }
            c = (unsigned char)p->s[p->i];
            if (c == '"') {
                sb_add(&b, p->s + run, p->i - run);
                p->i++;
                break;
            }
            if (c < 0x20) {
                sb_free(&b);
                return false;
            }
            if (c != '\\') {
                p->i++;
                continue;
            }
            sb_add(&b, p->s + run, p->i - run);
            p->i++;
            if (p->i >= p->len) {
                sb_free(&b);
                return false;
            }
            c = (unsigned char)p->s[p->i];
            p->i++;
            switch (c) {
            case '"':
                sb_addc(&b, '"');
                break;
            case '\\':
                sb_addc(&b, '\\');
                break;
            case '/':
                sb_addc(&b, '/');
                break;
            case 'b':
                sb_addc(&b, '\b');
                break;
            case 'f':
                sb_addc(&b, '\f');
                break;
            case 'n':
                sb_addc(&b, '\n');
                break;
            case 'r':
                sb_addc(&b, '\r');
                break;
            case 't':
                sb_addc(&b, '\t');
                break;
            case 'u': {
                uint32_t cp = 0;
                int k, h;
                if (p->i + 4 > p->len) {
                    sb_free(&b);
                    return false;
                }
                for (k = 0; k < 4; k++) {
                    h = hexval(p->s[p->i + (size_t)k]);
                    if (h < 0) {
                        sb_free(&b);
                        return false;
                    }
                    cp = (cp << 4) | (uint32_t)h;
                }
                p->i += 4;
                if (cp >= 0xd800 && cp <= 0xdbff && p->i + 6 <= p->len &&
                    p->s[p->i] == '\\' && p->s[p->i + 1] == 'u') {
                    uint32_t lo = 0;
                    bool ok = true;
                    for (k = 0; k < 4; k++) {
                        h = hexval(p->s[p->i + 2 + (size_t)k]);
                        if (h < 0) {
                            ok = false;
                            break;
                        }
                        lo = (lo << 4) | (uint32_t)h;
                    }
                    if (ok && lo >= 0xdc00 && lo <= 0xdfff) {
                        cp = 0x10000 + ((cp - 0xd800) << 10) + (lo - 0xdc00);
                        p->i += 6;
                    }
                }
                sl_utf8_encode(&b, cp);
                break;
            }
            default:
                sb_free(&b);
                return false;
            }
            run = p->i;
        }
        *out = arena_utf8_copy(b.p ? b.p : "", b.len, outlen);
        sb_free(&b);
        return true;
    }
}

static jval *parse_value(P *p);

static bool parse_number(P *p)
{
    size_t i = p->i;
    if (i < p->len && p->s[i] == '-')
        i++;
    if (i >= p->len)
        return false;
    if (p->s[i] == '0') {
        i++;
    } else if (p->s[i] >= '1' && p->s[i] <= '9') {
        while (i < p->len && p->s[i] >= '0' && p->s[i] <= '9')
            i++;
    } else {
        return false;
    }
    if (i < p->len && p->s[i] == '.') {
        i++;
        if (i >= p->len || p->s[i] < '0' || p->s[i] > '9')
            return false;
        while (i < p->len && p->s[i] >= '0' && p->s[i] <= '9')
            i++;
    }
    if (i < p->len && (p->s[i] == 'e' || p->s[i] == 'E')) {
        i++;
        if (i < p->len && (p->s[i] == '+' || p->s[i] == '-'))
            i++;
        if (i >= p->len || p->s[i] < '0' || p->s[i] > '9')
            return false;
        while (i < p->len && p->s[i] >= '0' && p->s[i] <= '9')
            i++;
    }
    p->i = i;
    return true;
}

static jval *parse_array(P *p)
{
    jval *v = jnew(J_ARR);
    size_t cap = 0, n = 0;
    jval **items = NULL;
    p->i++; /* '[' */
    skip_ws(p);
    if (p->i < p->len && p->s[p->i] == ']') {
        p->i++;
        return v;
    }
    for (;;) {
        jval *item = parse_value(p);
        if (!item) {
            free(items);
            return NULL;
        }
        if (n == cap) {
            cap = cap ? cap * 2 : 8;
            items = xrealloc(items, cap * sizeof *items);
        }
        items[n++] = item;
        skip_ws(p);
        if (p->i >= p->len) {
            free(items);
            return NULL;
        }
        if (p->s[p->i] == ',') {
            p->i++;
            continue;
        }
        if (p->s[p->i] == ']') {
            p->i++;
            break;
        }
        free(items);
        return NULL;
    }
    v->n = n;
    v->items = arena_alloc(n * sizeof *v->items);
    memcpy(v->items, items, n * sizeof *items);
    free(items);
    return v;
}

static jval *parse_object(P *p)
{
    jval *v = jnew(J_OBJ);
    size_t cap = 0, n = 0;
    jval **items = NULL;
    const char **keys = NULL;
    size_t *kls = NULL;

    p->i++; /* '{' */
    skip_ws(p);
    if (p->i < p->len && p->s[p->i] == '}') {
        p->i++;
        return v;
    }
    for (;;) {
        const char *k;
        size_t klen;
        jval *item;
        skip_ws(p);
        if (!parse_string(p, &k, &klen)) {
            free(items);
            free(keys);
            free(kls);
            return NULL;
        }
        skip_ws(p);
        if (p->i >= p->len || p->s[p->i] != ':') {
            free(items);
            free(keys);
            free(kls);
            return NULL;
        }
        p->i++;
        item = parse_value(p);
        if (!item) {
            free(items);
            free(keys);
            free(kls);
            return NULL;
        }
        if (n == cap) {
            cap = cap ? cap * 2 : 8;
            items = xrealloc(items, cap * sizeof *items);
            keys = xrealloc(keys, cap * sizeof *keys);
            kls = xrealloc(kls, cap * sizeof *kls);
        }
        items[n] = item;
        keys[n] = k;
        kls[n] = klen;
        n++;
        skip_ws(p);
        if (p->i >= p->len) {
            free(items);
            free(keys);
            free(kls);
            return NULL;
        }
        if (p->s[p->i] == ',') {
            p->i++;
            continue;
        }
        if (p->s[p->i] == '}') {
            p->i++;
            break;
        }
        free(items);
        free(keys);
        free(kls);
        return NULL;
    }
    v->n = n;
    v->items = arena_alloc(n * sizeof *v->items);
    v->keys = arena_alloc(n * sizeof *v->keys);
    v->keylens = arena_alloc(n * sizeof *v->keylens);
    memcpy(v->items, items, n * sizeof *items);
    memcpy(v->keys, keys, n * sizeof *keys);
    memcpy(v->keylens, kls, n * sizeof *kls);
    free(items);
    free(keys);
    free(kls);
    return v;
}

static jval *parse_value(P *p)
{
    jval *v;
    char c;

    skip_ws(p);
    if (p->i >= p->len)
        return NULL;
    if (++p->depth > JSON_MAX_DEPTH)
        return NULL;
    c = p->s[p->i];
    switch (c) {
    case '{':
        v = parse_object(p);
        p->depth--;
        return v;
    case '[':
        v = parse_array(p);
        p->depth--;
        return v;
    case '"': {
        const char *s;
        size_t n;
        if (!parse_string(p, &s, &n)) {
            p->depth--;
            return NULL;
        }
        v = jnew(J_STR);
        v->str = s;
        v->slen = n;
        p->depth--;
        return v;
    }
    case 't':
        if (p->len - p->i >= 4 && memcmp(p->s + p->i, "true", 4) == 0) {
            p->i += 4;
            v = jnew(J_BOOL);
            v->b = true;
            p->depth--;
            return v;
        }
        p->depth--;
        return NULL;
    case 'f':
        if (p->len - p->i >= 5 && memcmp(p->s + p->i, "false", 5) == 0) {
            p->i += 5;
            v = jnew(J_BOOL);
            v->b = false;
            p->depth--;
            return v;
        }
        p->depth--;
        return NULL;
    case 'n':
        if (p->len - p->i >= 4 && memcmp(p->s + p->i, "null", 4) == 0) {
            p->i += 4;
            p->depth--;
            return jnew(J_NULL);
        }
        p->depth--;
        return NULL;
    default:
        if (!parse_number(p)) {
            p->depth--;
            return NULL;
        }
        v = jnew(J_NUM);
        v->num = 0.0;
        p->depth--;
        return v;
    }
}

jval *json_parse(const char *s, size_t len)
{
    P p;
    jval *v;
    p.s = s;
    p.len = len;
    p.i = 0;
    p.depth = 0;
    v = parse_value(&p);
    if (!v)
        return NULL;
    skip_ws(&p);
    if (p.i != p.len)
        return NULL;
    return v;
}

jval *jobj_get(const jval *o, const char *key)
{
    size_t i, klen;
    if (!o || o->t != J_OBJ)
        return NULL;
    klen = strlen(key);
    for (i = 0; i < o->n; i++) {
        if (o->keylens[i] == klen && memcmp(o->keys[i], key, klen) == 0)
            return o->items[i];
    }
    return NULL;
}

const char *jstr_val(const jval *v, size_t *len)
{
    if (!v || v->t != J_STR) {
        if (len)
            *len = 0;
        return NULL;
    }
    if (len)
        *len = v->slen;
    return v->str;
}

bool jtrue(const jval *v)
{
    if (!v)
        return false;
    switch (v->t) {
    case J_NULL:
        return false;
    case J_BOOL:
        return v->b;
    case J_NUM:
        return v->num != 0.0;
    case J_STR:
        return v->slen > 0;
    case J_ARR:
    case J_OBJ:
        return v->n > 0;
    }
    return false;
}

void json_escape(sbuf *b, const char *s, size_t n)
{
    size_t i;
    sb_addc(b, '"');
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
        case '"':
            sb_adds(b, "\\\"");
            break;
        case '\\':
            sb_adds(b, "\\\\");
            break;
        case '\b':
            sb_adds(b, "\\b");
            break;
        case '\f':
            sb_adds(b, "\\f");
            break;
        case '\n':
            sb_adds(b, "\\n");
            break;
        case '\r':
            sb_adds(b, "\\r");
            break;
        case '\t':
            sb_adds(b, "\\t");
            break;
        default:
            if (c < 0x20)
                sb_addf(b, "\\u%04x", (unsigned)c);
            else
                sb_addc(b, (char)c);
            break;
        }
    }
    sb_addc(b, '"');
}
