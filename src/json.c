#include "json.h"
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define JSON_MAX_DEPTH 64

struct json_cursor { const char *s; size_t n, i; int depth; };

static int ws(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static void skip_ws(struct json_cursor *c)
{
    while (c->i < c->n && ws(c->s[c->i])) c->i++;
}

static int hex(char c)
{
    return (c >= '0' && c <= '9') ||
           (c >= 'a' && c <= 'f') ||
           (c >= 'A' && c <= 'F');
}

static int parse_string(struct json_cursor *c)
{
    if (c->i >= c->n || c->s[c->i++] != '"') return 0;
    while (c->i < c->n) {
        unsigned char ch = (unsigned char)c->s[c->i++];
        if (ch == '"') return 1;
        if (ch < 0x20) return 0;
        if (ch != '\\') continue;
        if (c->i >= c->n) return 0;
        ch = (unsigned char)c->s[c->i++];
        if (ch == 'u') {
            int j;
            for (j = 0; j < 4; j++)
                if (c->i >= c->n || !hex(c->s[c->i++])) return 0;
        } else if (ch != '"' && ch != '\\' && ch != '/' &&
                   ch != 'b' && ch != 'f' && ch != 'n' &&
                   ch != 'r' && ch != 't') {
            return 0;
        }
    }
    return 0;
}

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Parse a member name while comparing its decoded characters to key. */
static int parse_string_key(struct json_cursor *c, const char *key)
{
    size_t key_len = strlen(key), decoded_len = 0;
    int match = 1;

    if (c->i >= c->n || c->s[c->i++] != '"') return -1;
    while (c->i < c->n) {
        unsigned char ch = (unsigned char)c->s[c->i++];
        if (ch == '"') return match && decoded_len == key_len ? 1 : 0;
        if (ch < 0x20) return -1;
        if (ch == '\\') {
            int value, digit, nibble;
            if (c->i >= c->n) return -1;
            ch = (unsigned char)c->s[c->i++];
            switch (ch) {
            case '"': case '\\': case '/': break;
            case 'b': ch = '\b'; break;
            case 'f': ch = '\f'; break;
            case 'n': ch = '\n'; break;
            case 'r': ch = '\r'; break;
            case 't': ch = '\t'; break;
            case 'u':
                value = 0;
                for (digit = 0; digit < 4; digit++) {
                    if (c->i >= c->n || (nibble = hex_value(c->s[c->i])) < 0)
                        return -1;
                    value = (value << 4) | nibble;
                    c->i++;
                }
                /* Supported feature names are ASCII; other code points can
                 * never match them but must still be valid member names. */
                if (value > 0x7f) match = 0;
                ch = (unsigned char)value;
                break;
            default: return -1;
            }
        }
        if (decoded_len < key_len) {
            if (!match || (unsigned char)key[decoded_len] != ch) match = 0;
            decoded_len++;
        } else {
            match = 0;
        }
    }
    return -1;
}

static int literal(struct json_cursor *c, const char *value)
{
    size_t n = strlen(value);
    if (c->i + n > c->n || memcmp(c->s + c->i, value, n)) return 0;
    c->i += n;
    return 1;
}

static int parse_number(struct json_cursor *c)
{
    size_t start = c->i;
    if (c->i < c->n && c->s[c->i] == '-') c->i++;
    if (c->i >= c->n) return 0;
    if (c->s[c->i] == '0') {
        c->i++;
        if (c->i < c->n && isdigit((unsigned char)c->s[c->i])) return 0;
    } else {
        if (!isdigit((unsigned char)c->s[c->i])) return 0;
        while (c->i < c->n && isdigit((unsigned char)c->s[c->i])) c->i++;
    }
    if (c->i < c->n && c->s[c->i] == '.') {
        c->i++;
        if (c->i >= c->n || !isdigit((unsigned char)c->s[c->i])) return 0;
        while (c->i < c->n && isdigit((unsigned char)c->s[c->i])) c->i++;
    }
    if (c->i < c->n && (c->s[c->i] == 'e' || c->s[c->i] == 'E')) {
        c->i++;
        if (c->i < c->n && (c->s[c->i] == '+' || c->s[c->i] == '-')) c->i++;
        if (c->i >= c->n || !isdigit((unsigned char)c->s[c->i])) return 0;
        while (c->i < c->n && isdigit((unsigned char)c->s[c->i])) c->i++;
    }
    return c->i > start;
}

static int parse_value(struct json_cursor *c);

static int parse_object(struct json_cursor *c)
{
    if (c->i >= c->n || c->s[c->i++] != '{' || ++c->depth > JSON_MAX_DEPTH) return 0;
    skip_ws(c);
    if (c->i < c->n && c->s[c->i] == '}') { c->i++; c->depth--; return 1; }
    for (;;) {
        if (!parse_string(c)) return 0;
        skip_ws(c);
        if (c->i >= c->n || c->s[c->i++] != ':') return 0;
        if (!parse_value(c)) return 0;
        skip_ws(c);
        if (c->i < c->n && c->s[c->i] == '}') { c->i++; c->depth--; return 1; }
        if (c->i >= c->n || c->s[c->i++] != ',') return 0;
        skip_ws(c);
        if (c->i >= c->n || c->s[c->i] == '}') return 0;
    }
}

static int parse_array(struct json_cursor *c)
{
    if (c->i >= c->n || c->s[c->i++] != '[' || ++c->depth > JSON_MAX_DEPTH) return 0;
    skip_ws(c);
    if (c->i < c->n && c->s[c->i] == ']') { c->i++; c->depth--; return 1; }
    for (;;) {
        if (!parse_value(c)) return 0;
        skip_ws(c);
        if (c->i < c->n && c->s[c->i] == ']') { c->i++; c->depth--; return 1; }
        if (c->i >= c->n || c->s[c->i++] != ',') return 0;
        skip_ws(c);
        if (c->i >= c->n || c->s[c->i] == ']') return 0;
    }
}

static int parse_value(struct json_cursor *c)
{
    skip_ws(c);
    if (c->i >= c->n) return 0;
    switch (c->s[c->i]) {
    case '"': return parse_string(c);
    case '{': return parse_object(c);
    case '[': return parse_array(c);
    case 't': return literal(c, "true");
    case 'f': return literal(c, "false");
    case 'n': return literal(c, "null");
    default: return parse_number(c);
    }
}

int json_valid_object(const char *s, size_t n)
{
    struct json_cursor c = {s, n, 0, 0};
    if (!s) return 0;
    skip_ws(&c);
    if (!parse_object(&c)) return 0;
    skip_ws(&c);
    return c.i == c.n;
}

int json_get_top_level_bool(const char *s, size_t n, const char *key, int *out)
{
    struct json_cursor c = {s, n, 0, 0};
    int found = 0, value = 0;

    if (!s || !key || !out) return 0;
    skip_ws(&c);
    if (c.i >= c.n || c.s[c.i++] != '{') return 0;
    skip_ws(&c);
    if (c.i < c.n && c.s[c.i] == '}') return 0;
    for (;;) {
        int match;

        if (c.i >= c.n || c.s[c.i] != '"') return -1;
        match = parse_string_key(&c, key);
        if (match < 0) return -1;
        skip_ws(&c);
        if (c.i >= c.n || c.s[c.i++] != ':') return -1;
        skip_ws(&c);
        if (match) {
            /* A caller must not accidentally accept the first value from an
             * ambiguous object.  parse_string_key() compares decoded names,
             * so escaped spellings such as acoustic\\u005fevents count too. */
            if (found) return -1;
            if (literal(&c, "true")) value = 1;
            else if (literal(&c, "false")) value = 0;
            else return -1;
            if (c.i < c.n && !ws(c.s[c.i]) && c.s[c.i] != ',' &&
                c.s[c.i] != '}') return -1;
            found = 1;
        } else if (!parse_value(&c)) {
            return -1;
        }
        skip_ws(&c);
        if (c.i < c.n && c.s[c.i] == '}') {
            if (found) *out = value;
            return found;
        }
        if (c.i >= c.n || c.s[c.i++] != ',') return -1;
        skip_ws(&c);
    }
}

int json_duplicate_key(const char *s, size_t n, const char *key)
{
    struct json_cursor c = {s, n, 0, 0};
    size_t count = 0;
    int match;

    if (!s || !key) return 0;
    skip_ws(&c);
    if (c.i >= c.n || c.s[c.i++] != '{') return 0;
    skip_ws(&c);
    if (c.i < c.n && c.s[c.i] == '}') return 0;
    for (;;) {
        if (c.i >= c.n || c.s[c.i] != '"') return 0;
        match = parse_string_key(&c, key);
        if (match < 0) return 0;
        skip_ws(&c);
        if (c.i >= c.n || c.s[c.i++] != ':') return 0;
        skip_ws(&c);
        if (match) count++;
        if (!parse_value(&c)) return 0;
        skip_ws(&c);
        if (c.i < c.n && c.s[c.i] == '}') return count > 1;
        if (c.i >= c.n || c.s[c.i++] != ',') return 0;
        skip_ws(&c);
    }
}

static const char *find_key(const char *s, const char *k)
{
    char key[96];
    snprintf(key, sizeof(key), "\"%s\"", k);
    s = strstr(s, key);
    if (!s) return 0;
    s += strlen(key);
    while (isspace((unsigned char)*s)) s++;
    if (*s++ != ':') return 0;
    while (isspace((unsigned char)*s)) s++;
    return s;
}

/* Return a value for a key belonging to the document's outer object. */
static const char *find_top_level_key(const char *s, const char *k)
{
    struct json_cursor c;
    size_t key_len;

    if (!s || !k)
        return NULL;
    key_len = strlen(k);
    c.s = s;
    c.n = strlen(s);
    c.i = 0;
    c.depth = 0;
    skip_ws(&c);
    if (c.i >= c.n || c.s[c.i++] != '{')
        return NULL;
    for (;;) {
        size_t start, end;
        const char *value;

        skip_ws(&c);
        if (c.i >= c.n || c.s[c.i] == '}')
            return NULL;
        if (c.s[c.i] != '"')
            return NULL;
        start = c.i + 1;
        if (!parse_string(&c))
            return NULL;
        end = c.i - 1;
        skip_ws(&c);
        if (c.i >= c.n || c.s[c.i++] != ':')
            return NULL;
        skip_ws(&c);
        value = c.s + c.i;
        if (end - start == key_len && !memcmp(c.s + start, k, key_len))
            return value;
        if (!parse_value(&c))
            return NULL;
        skip_ws(&c);
        if (c.i < c.n && c.s[c.i] == '}')
            return NULL;
        if (c.i >= c.n || c.s[c.i++] != ',')
            return NULL;
    }
}

int json_get_int(const char *s, const char *k, int *out)
{
    char *e; long v; const char *p = find_key(s, k);
    if (!p) return 0;
    v = strtol(p, &e, 10);
    if (e == p) return -1;
    *out = (int)v; return 1;
}

static int json_get_int64_at(const char *p, long long *out)
{
    char *e;
    long long value;

    if (!p)
        return -1;
    errno = 0;
    value = strtoll(p, &e, 10);
    if (e == p || errno == ERANGE ||
        (*e && !isspace((unsigned char)*e) && *e != ',' && *e != '}'))
        return -1;
    *out = value;
    return 1;
}

int json_get_int64(const char *s, const char *k, long long *out)
{
    const char *p = find_key(s, k);

    return p ? json_get_int64_at(p, out) : 0;
}

int json_get_int64_top_level(const char *s, const char *k, long long *out)
{
    const char *p = find_top_level_key(s, k);

    return p ? json_get_int64_at(p, out) : 0;
}

int json_get_array_top_level(const char *s, const char *k,
                             const char **out, size_t *size)
{
    struct json_cursor c;
    const char *p = find_top_level_key(s, k);
    size_t start;

    if (!p)
        return 0;
    if (*p != '[')
        return -1;
    start = (size_t)(p - s);
    c.s = s;
    c.n = strlen(s);
    c.i = start;
    c.depth = 0;
    if (!parse_array(&c))
        return -1;
    if (out)
        *out = p;
    if (size)
        *size = c.i - start;
    return 1;
}

int json_get_uint(const char *s, const char *k, unsigned int *out)
{
    char *e; unsigned long v; const char *p = find_key(s, k);

    if (!p) return 0;
    if (*p == '+' || *p == '-') return -1;
    errno = 0;
    v = strtoul(p, &e, 10);
    if (e == p || errno == ERANGE || v > UINT_MAX) return -1;
    while (isspace((unsigned char)*e)) e++;
    if (*e && *e != ',' && *e != '}') return -1;
    if (out) *out = (unsigned int)v;
    return 1;
}

int json_get_bool(const char *s, const char *k, int *out)
{
    const char *p = find_key(s, k);
    if (!p) return 0;
    if (!strncmp(p, "true", 4)) { *out = 1; return 1; }
    if (!strncmp(p, "false", 5)) { *out = 0; return 1; }
    return -1;
}

static int hex_digit_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int append_codepoint(char *out, size_t z, size_t *used,
                            uint32_t codepoint)
{
    size_t width;

    if (codepoint <= 0x7f) width = 1;
    else if (codepoint <= 0x7ff) width = 2;
    else if (codepoint <= 0xffff) width = 3;
    else width = 4;
    if (*used + width + 1 > z)
        return -1;
    if (width == 1) {
        out[(*used)++] = (char)codepoint;
    } else if (width == 2) {
        out[(*used)++] = (char)(0xc0 | (codepoint >> 6));
        out[(*used)++] = (char)(0x80 | (codepoint & 0x3f));
    } else if (width == 3) {
        out[(*used)++] = (char)(0xe0 | (codepoint >> 12));
        out[(*used)++] = (char)(0x80 | ((codepoint >> 6) & 0x3f));
        out[(*used)++] = (char)(0x80 | (codepoint & 0x3f));
    } else {
        out[(*used)++] = (char)(0xf0 | (codepoint >> 18));
        out[(*used)++] = (char)(0x80 | ((codepoint >> 12) & 0x3f));
        out[(*used)++] = (char)(0x80 | ((codepoint >> 6) & 0x3f));
        out[(*used)++] = (char)(0x80 | (codepoint & 0x3f));
    }
    return 0;
}

static int json_get_string_at(const char *p, char *out, size_t z, int text)
{
    size_t used = 0;

    if (!p || !out || z == 0 || *p++ != '"')
        return -1;
    while (*p && *p != '"') {
        uint32_t codepoint;
        unsigned char c = (unsigned char)*p++;
        int esc = 0;

        if (c == '\\') {
            c = (unsigned char)*p++;
            esc = 1;
            if (c == 'u') {
                if (!p[0] || !p[1] || !p[2] || !p[3])
                    return -1;
                int h0 = hex_digit_value(p[0]);
                int h1 = hex_digit_value(p[1]);
                int h2 = hex_digit_value(p[2]);
                int h3 = hex_digit_value(p[3]);
                if (h0 < 0 || h1 < 0 || h2 < 0 || h3 < 0)
                    return -1;
                codepoint = (uint32_t)((h0 << 12) | (h1 << 8) |
                                       (h2 << 4) | h3);
                p += 4;
                if (codepoint >= 0xd800 && codepoint <= 0xdbff) {
                    int low0, low1, low2, low3;
                    if (!p[0] || !p[1] || p[0] != '\\' || p[1] != 'u' ||
                        !p[2] || !p[3] || !p[4] || !p[5])
                        return -1;
                    low0 = hex_digit_value(p[2]);
                    low1 = hex_digit_value(p[3]);
                    low2 = hex_digit_value(p[4]);
                    low3 = hex_digit_value(p[5]);
                    if (low0 < 0 || low1 < 0 || low2 < 0 || low3 < 0)
                        return -1;
                    {
                        uint32_t low = (uint32_t)((low0 << 12) |
                                                  (low1 << 8) |
                                                  (low2 << 4) | low3);
                        if (low < 0xdc00 || low > 0xdfff)
                            return -1;
                        codepoint = 0x10000 +
                                    ((codepoint - 0xd800) << 10) +
                                    (low - 0xdc00);
                    }
                    p += 6;
                } else if (codepoint >= 0xdc00 && codepoint <= 0xdfff) {
                    return -1;
                }
                if (codepoint > 0x10ffff)
                    return -1;
                if (codepoint < 0x20 &&
                    !(text && (codepoint == '\t' || codepoint == '\n' ||
                               codepoint == '\r')))
                    return -1;
                if (append_codepoint(out, z, &used, codepoint) < 0)
                    return -1;
                continue;
            }
            if (c == 'n') c = '\n';
            else if (c == 'r') c = '\r';
            else if (c == 't') c = '\t';
            else if (c == 'b') c = '\b';
            else if (c == 'f') c = '\f';
            else if (c != '"' && c != '\\' && c != '/') return -1;
        }
        if (used + 2 > z) return -1;
        if (c < 32 && !(esc && text && (c == '\t' || c == '\n' || c == '\r')))
            return -1;
        out[used++] = (char)c;
    }
    if (*p != '"') return -1;
    out[used] = 0;
    return 1;
}

int json_get_string(const char *s, const char *k, char *out, size_t z)
{
    const char *p = find_key(s, k);

    return p ? json_get_string_at(p, out, z, 0) : 0;
}

/* Like json_get_string(), but the escapes \n, \r, \t (and \u0009, \u000a,
 * \u000d) decode to the whitespace byte they name, for multi-line text such as
 * PEM. Raw control bytes, every other control escape and \u0000 still fail. */
int json_get_text(const char *s, const char *k, char *out, size_t z)
{
    const char *p = find_key(s, k);

    return p ? json_get_string_at(p, out, z, 1) : 0;
}

/* Binary event frames don't guarantee UTF-8. Validate the decoded string
 * before it can make a whole transcript page or JSONL record unreadable. */
static int text_utf8(const char *text)
{
    const unsigned char *p = (const unsigned char *)text;
    while (*p) {
        unsigned char lead = *p++;
        if (lead < 0x80) continue;
        if (lead < 0xc2 || lead > 0xf4) return 0;
        if ((lead == 0xe0 && *p < 0xa0) || (lead == 0xed && *p >= 0xa0) ||
            (lead == 0xf0 && *p < 0x90) || (lead == 0xf4 && *p >= 0x90))
            return 0;
        unsigned count = lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
        while (count--)
            if ((*p++ & 0xc0) != 0x80) return 0;
    }
    return 1;
}

int json_get_text_top_level(const char *s, const char *k, char *out, size_t z)
{
    const char *p = find_top_level_key(s, k);

    if (!p) return 0;
    return json_get_string_at(p, out, z, 1) == 1 && text_utf8(out) ? 1 : -1;
}

int json_get_string_top_level(const char *s, const char *k,
                              char *out, size_t z)
{
    const char *p = find_top_level_key(s, k);

    return p ? json_get_string_at(p, out, z, 0) : 0;
}

int json_object_members(const char *s, size_t n, struct json_member *out,
                        size_t capacity, size_t *count)
{
    struct json_cursor c = {s, n, 0, 0};
    size_t used = 0;

    if (count)
        *count = 0;
    if (!s || !count)
        return -1;
    skip_ws(&c);
    if (c.i >= c.n || c.s[c.i++] != '{')
        return -1;
    skip_ws(&c);
    if (c.i < c.n && c.s[c.i] == '}') {
        c.i++;
        skip_ws(&c);
        if (c.i != c.n)
            return -1;
        return 0;
    }
    for (;;) {
        size_t name_start, name_len, value_start, value_len;

        skip_ws(&c);
        if (c.i >= c.n || c.s[c.i] != '"')
            return -1;
        name_start = c.i + 1;
        if (!parse_string(&c))
            return -1;
        name_len = c.i - name_start - 1;
        skip_ws(&c);
        if (c.i >= c.n || c.s[c.i++] != ':')
            return -1;
        skip_ws(&c);
        value_start = c.i;
        if (!parse_value(&c))
            return -1;
        value_len = c.i - value_start;
        if (out && used < capacity) {
            out[used].name = s + name_start;
            out[used].name_len = name_len;
            out[used].value = s + value_start;
            out[used].value_len = value_len;
        }
        used++;
        skip_ws(&c);
        if (c.i < c.n && c.s[c.i] == '}') {
            c.i++;
            skip_ws(&c);
            if (c.i != c.n)
                return -1;
            if (used > capacity)
                return -1;   /* the caller could not have seen them all */
            *count = used;
            return 0;
        }
        if (c.i >= c.n || c.s[c.i++] != ',')
            return -1;
        skip_ws(&c);
        if (c.i < c.n && c.s[c.i] == '}')
            return -1;
    }
}

/* Walk one array with the same depth and token checks as object members.
 * Never present the prefix of an oversized array as a complete result. */
int json_array_items(const char *s, size_t n, struct json_span *items,
                     size_t capacity, size_t *count)
{
    struct json_cursor c = {s, n, 0, 1};
    size_t used = 0;

    if (!s || !count || !items)
        return -1;
    *count = 0;
    skip_ws(&c);
    if (c.i >= n || s[c.i++] != '[')
        return -1;
    skip_ws(&c);
    if (c.i < n && s[c.i] != ']') {
        for (;;) {
            size_t start = c.i;
            if (used >= capacity || !parse_value(&c))
                return -1;
            items[used++] = (struct json_span){s + start, c.i - start};
            skip_ws(&c);
            if (c.i >= n || s[c.i] != ',')
                break;
            c.i++;
            skip_ws(&c);
        }
    }
    if (c.i >= n || s[c.i++] != ']')
        return -1;
    skip_ws(&c);
    if (c.i != n)
        return -1;
    *count = used;
    return 0;
}

/*
 * The span decoders below reuse the existing value parser over exactly the
 * caller's span, so the accepted escapes, surrogate pairing and integer
 * grammar are the ones the rest of the file already accepts rather than a
 * second set. A span must be one complete value and nothing else, which is
 * what rejects a member that decoded a prefix of a longer token.
 */
static int span_cursor(struct json_cursor *c, const char *s, size_t n)
{
    c->s = s;
    c->n = n;
    c->i = 0;
    c->depth = 0;
    skip_ws(c);
    if (c->i >= c->n)
        return -1;
    return 0;
}

static int span_exhausted(struct json_cursor *c)
{
    skip_ws(c);
    return c->i == c->n;
}

/*
 * Validate that a span holds exactly one value of the wanted type, then decode
 * it with the helper the rest of the file already uses. Running the existing
 * value parser over the span is what makes "exactly one value" checkable: a
 * number with a trailing token, or a string that ends before the span does,
 * both fail here rather than decoding a plausible prefix.
 */
static int span_is_single_value(const char *s, size_t n, size_t from)
{
    struct json_cursor probe = {s, n, from, 0};

    if (from >= n || !parse_value(&probe))
        return 0;
    return span_exhausted(&probe);
}

static int string_span(const char *s, size_t n, char *out, size_t z, int multiline)
{
    struct json_cursor c;

    if (!s || !out || z < 2 || span_cursor(&c, s, n) || c.s[c.i] != '"')
        return -1;
    if (!span_is_single_value(s, n, c.i))
        return -1;
    return json_get_string_at(s + c.i, out, z, multiline);
}

int json_string_span(const char *s, size_t n, char *out, size_t z)
{
    return string_span(s, n, out, z, 0);
}

int json_text_span(const char *s, size_t n, char *out, size_t z)
{
    return string_span(s, n, out, z, 1) == 1 && text_utf8(out) ? 1 : -1;
}

int json_int_span(const char *s, size_t n, int *out)
{
    struct json_cursor c;
    char *end;
    long long value;

    if (!s || !out || span_cursor(&c, s, n) || c.s[c.i] == '"')
        return -1;
    errno = 0;
    /* strtoll, not strtol: long is 32-bit on the ARM target, where the
     * int range check below would be always false (-Werror=type-limits). */
    value = strtoll(s + c.i, &end, 10);
    /* strtol would accept a fraction, an exponent, a leading plus or any
     * trailing token; parse_value() accepts none of those, so it is what
     * decides whether the span is a whole JSON integer and nothing more. */
    if (end == s + c.i || errno == ERANGE || value > INT_MAX ||
        value < INT_MIN || !span_is_single_value(s, n, c.i))
        return -1;
    *out = (int)value;
    return 1;
}

int json_bool_span(const char *s, size_t n, int *out)
{
    struct json_cursor c;
    int value;

    if (!s || !out || span_cursor(&c, s, n))
        return -1;
    if (literal(&c, "true"))
        value = 1;
    else if (literal(&c, "false"))
        value = 0;
    else
        return -1;
    if (!span_exhausted(&c))
        return -1;
    *out = value;
    return 1;
}

void json_escape(char *out, size_t z, const char *in)
{
    static const char hex[] = "0123456789abcdef";
    size_t n = 0;
    while (*in) {
        unsigned char c = (unsigned char)*in;
        size_t width = (c == 34 || c == 92 || c == 10 || c == 13 || c == 9)
            ? 2 : (c < 32 ? 6 : 1);
        if (n + width + 1 > z)
            break;
        ++in;
        if (c == 34 || c == 92) {
            out[n++] = '\\';
            out[n++] = (char)c;
        } else if (c == 10) {
            out[n++] = '\\'; out[n++] = 'n';
        } else if (c == 13) {
            out[n++] = '\\'; out[n++] = 'r';
        } else if (c == 9) {
            out[n++] = '\\'; out[n++] = 't';
        } else if (c >= 32) {
            out[n++] = (char)c;
        } else {
            out[n++] = '\\'; out[n++] = 'u'; out[n++] = '0'; out[n++] = '0';
            out[n++] = hex[c >> 4]; out[n++] = hex[c & 15];
        }
    }
    out[n] = 0;
}
