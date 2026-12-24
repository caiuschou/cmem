/* FTS5 tokenizer "cmem".
 *
 * CJK runs become overlapping bigrams, so two-character words are searchable
 * and longer words match as phrases. When indexing, the last character of a run
 * is also emitted alone, so a one-character prefix query finds every position.
 *
 * Everything else is split into lower-cased words. When indexing, the parts of
 * a camelCase identifier are added at the same position as the whole.
 */
#include "cmem.h"

int char_class(uint32_t c) {
    if (c < 0x80)
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ? CH_WORD : CH_SEP;
    if ((c >= 0x3400 && c <= 0x4DBF) || (c >= 0x4E00 && c <= 0x9FFF) || (c >= 0xF900 && c <= 0xFAFF) ||
        (c >= 0x20000 && c <= 0x3FFFF) || (c >= 0x3041 && c <= 0x30FF && c != 0x30FB) ||
        (c >= 0xAC00 && c <= 0xD7AF) || c == 0x3005 || c == 0x3007)
        return CH_CJK;
    if (c < 0xC0) return c == 0xAA || c == 0xB5 || c == 0xBA ? CH_WORD : CH_SEP;
    if (c == 0xD7 || c == 0xF7 || c == 0xFFFD) return CH_SEP;
    if ((c >= 0x2000 && c <= 0x2BFF) || (c >= 0x2E00 && c <= 0x2E7F) || (c >= 0x3000 && c <= 0x303F) ||
        c == 0x30FB || (c >= 0xE000 && c <= 0xF8FF) || (c >= 0xFE00 && c <= 0xFE6F) || c >= 0x1F000)
        return CH_SEP;
    if (c >= 0xFF00 && c <= 0xFFEF)
        return (c >= 0xFF10 && c <= 0xFF19) || (c >= 0xFF21 && c <= 0xFF3A) || (c >= 0xFF41 && c <= 0xFF5A)
                   ? CH_WORD : CH_SEP;
    return CH_WORD;
}

typedef int (*TokenFn)(void *, int, const char *, int, int, int);

#define MAX_TOKEN 128 /* bytes; long blobs (base64, hashes) are truncated */

/* Lower-cases ASCII, full-width letters/digits, and the Latin-1, Greek and Cyrillic basics. */
static int fold(const unsigned char *s, size_t n, char *out) {
    int o = 0;
    for (size_t i = 0; i < n;) {
        uint32_t c;
        int k = utf8_decode(s + i, n - i, &c);
        if (c >= 0xFF10 && c <= 0xFF5A) c -= 0xFEE0;
        if (c >= 'A' && c <= 'Z') c += 32;
        else if ((c >= 0xC0 && c <= 0xDE) || (c >= 0x391 && c <= 0x3A9) || (c >= 0x410 && c <= 0x42F)) c += 32;
        i += (size_t)k;
        if (o + 4 > MAX_TOKEN) break;
        if (c < 0x80) out[o++] = (char)c;
        else if (c < 0x800) { out[o++] = (char)(0xC0 | c >> 6); out[o++] = (char)(0x80 | (c & 63)); }
        else if (c < 0x10000) {
            out[o++] = (char)(0xE0 | c >> 12); out[o++] = (char)(0x80 | (c >> 6 & 63)); out[o++] = (char)(0x80 | (c & 63));
        } else {
            out[o++] = (char)(0xF0 | c >> 18); out[o++] = (char)(0x80 | (c >> 12 & 63));
            out[o++] = (char)(0x80 | (c >> 6 & 63)); out[o++] = (char)(0x80 | (c & 63));
        }
    }
    return o;
}

static bool is_up(unsigned char c) { return c >= 'A' && c <= 'Z'; }
static bool is_lo(unsigned char c) { return c >= 'a' && c <= 'z'; }

static int emit_word(void *ctx, TokenFn cb, const unsigned char *s, size_t a, size_t b, bool parts) {
    char t[MAX_TOKEN];
    int rc = cb(ctx, 0, t, fold(s + a, b - a, t), (int)a, (int)b);
    if (rc != SQLITE_OK || !parts || b - a > MAX_TOKEN) return rc;
    size_t start = a;
    for (size_t i = a + 1; i <= b && rc == SQLITE_OK; i++) {
        bool cut = i == b ? start != a
                          : (is_up(s[i]) && is_lo(s[i - 1])) ||
                            (is_up(s[i]) && is_up(s[i - 1]) && i + 1 < b && is_lo(s[i + 1]));
        if (!cut) continue;
        if (i - start > 1)
            rc = cb(ctx, FTS5_TOKEN_COLOCATED, t, fold(s + start, i - start, t), (int)a, (int)b);
        start = i;
    }
    return rc;
}

static int tok_create(void *u, const char **a, int n, Fts5Tokenizer **out) {
    (void)u; (void)a; (void)n;
    static int dummy;
    *out = (Fts5Tokenizer *)&dummy;
    return SQLITE_OK;
}

static void tok_delete(Fts5Tokenizer *t) { (void)t; }

static int tok_run(Fts5Tokenizer *t, void *ctx, int flags, const char *text, int len, TokenFn cb) {
    (void)t;
    const unsigned char *s = (const unsigned char *)text;
    size_t n = len > 0 ? (size_t)len : 0, i = 0;
    bool query = (flags & FTS5_TOKENIZE_QUERY) != 0;
    int rc = SQLITE_OK;
    while (i < n && rc == SQLITE_OK) {
        uint32_t c;
        int k = utf8_decode(s + i, n - i, &c);
        int cls = char_class(c);
        if (cls == CH_SEP) { i += (size_t)k; continue; }
        size_t start = i;
        if (cls == CH_WORD) {
            while (i < n) {
                k = utf8_decode(s + i, n - i, &c);
                if (char_class(c) != CH_WORD) break;
                i += (size_t)k;
            }
            rc = emit_word(ctx, cb, s, start, i, !query);
            continue;
        }
        size_t prev = start;
        int count = 1;
        i += (size_t)k;
        while (i < n && rc == SQLITE_OK) {
            k = utf8_decode(s + i, n - i, &c);
            if (char_class(c) != CH_CJK) break;
            size_t end = i + (size_t)k;
            rc = cb(ctx, 0, text + prev, (int)(end - prev), (int)prev, (int)end);
            prev = i;
            i = end;
            count++;
        }
        if (rc == SQLITE_OK && (count == 1 || !query))
            rc = cb(ctx, 0, text + prev, (int)(i - prev), (int)prev, (int)i);
    }
    return rc;
}

int tokenizer_register(sqlite3 *db) {
    fts5_api *api = NULL;
    sqlite3_stmt *st;
    int rc = sqlite3_prepare_v2(db, "SELECT fts5(?1)", -1, &st, NULL);
    if (rc != SQLITE_OK) return rc;
    sqlite3_bind_pointer(st, 1, (void *)&api, "fts5_api_ptr", NULL);
    sqlite3_step(st);
    sqlite3_finalize(st);
    if (!api) return SQLITE_ERROR;
    static fts5_tokenizer tk = { tok_create, tok_delete, tok_run };
    return api->xCreateTokenizer(api, "cmem", NULL, &tk, NULL);
}
