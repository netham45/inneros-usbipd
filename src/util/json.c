/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "json.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_DEPTH 16
#define MAX_NODES 4096
#define MAX_FILE (1u << 20)

struct parser {
    const char *p, *end;
    unsigned nodes;
};

static void skip_space(struct parser *ps)
{
    while (ps->p < ps->end && (*ps->p == ' ' || *ps->p == '\t' || *ps->p == '\n' || *ps->p == '\r'))
        ps->p++;
}

static int hex_digit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* ps->p is on the opening quote. */
static char *parse_string(struct parser *ps)
{
    const char *s = ++ps->p;
    while (s < ps->end && *s != '"') {
        if (*s == '\\') s++;
        s++;
    }
    if (s >= ps->end) return NULL;
    char *out = malloc((size_t)(s - ps->p) + 1), *o = out;
    if (!out) return NULL;
    while (ps->p < s) {
        char c = *ps->p++;
        if ((unsigned char)c < 0x20) goto bad;
        if (c != '\\') {
            *o++ = c;
            continue;
        }
        c = *ps->p++;
        switch (c) {
        case '"': case '\\': case '/': *o++ = c; break;
        case 'b': *o++ = '\b'; break;
        case 'f': *o++ = '\f'; break;
        case 'n': *o++ = '\n'; break;
        case 'r': *o++ = '\r'; break;
        case 't': *o++ = '\t'; break;
        case 'u': {
            if (s - ps->p < 4) goto bad;
            unsigned v = 0;
            for (int i = 0; i < 4; i++) {
                int d = hex_digit(ps->p[i]);
                if (d < 0) goto bad;
                v = v * 16 + (unsigned)d;
            }
            ps->p += 4;
            /* Nothing here needs characters outside ASCII; keep them distinguishable from ASCII. */
            if (!v) goto bad;
            *o++ = v < 0x80 ? (char)v : '?';
            break;
        }
        default: goto bad;
        }
    }
    ps->p = s + 1;
    *o = 0;
    return out;
bad:
    free(out);
    return NULL;
}

static struct json *parse_value(struct parser *ps, unsigned depth);

static bool parse_members(struct parser *ps, struct json *j, unsigned depth)
{
    char close = j->type == JSON_OBJ ? '}' : ']';
    struct json **tail = &j->child;
    ps->p++;
    skip_space(ps);
    if (ps->p < ps->end && *ps->p == close) {
        ps->p++;
        return true;
    }
    for (;;) {
        char *key = NULL;
        skip_space(ps);
        if (j->type == JSON_OBJ) {
            if (ps->p >= ps->end || *ps->p != '"' || !(key = parse_string(ps))) return false;
            skip_space(ps);
            if (ps->p >= ps->end || *ps->p != ':') {
                free(key);
                return false;
            }
            ps->p++;
        }
        struct json *v = parse_value(ps, depth + 1);
        if (!v) {
            free(key);
            return false;
        }
        v->key = key;
        *tail = v;
        tail = &v->next;
        skip_space(ps);
        if (ps->p >= ps->end) return false;
        if (*ps->p == close) {
            ps->p++;
            return true;
        }
        if (*ps->p++ != ',') return false;
    }
}

static bool is_number_char(char c)
{
    return (c >= '0' && c <= '9') || c == '-' || c == '+' || c == '.' || c == 'e' || c == 'E';
}

static struct json *parse_value(struct parser *ps, unsigned depth)
{
    skip_space(ps);
    if (ps->p >= ps->end || depth > MAX_DEPTH || ++ps->nodes > MAX_NODES) return NULL;
    struct json *j = calloc(1, sizeof(*j));
    if (!j) return NULL;
    size_t left = (size_t)(ps->end - ps->p);
    char c = *ps->p;
    if (c == '{' || c == '[') {
        j->type = c == '{' ? JSON_OBJ : JSON_ARR;
        if (parse_members(ps, j, depth)) return j;
    } else if (c == '"') {
        j->type = JSON_STR;
        if ((j->str = parse_string(ps))) return j;
    } else if (left >= 4 && !memcmp(ps->p, "true", 4)) {
        j->type = JSON_BOOL;
        j->b = true;
        ps->p += 4;
        return j;
    } else if (left >= 5 && !memcmp(ps->p, "false", 5)) {
        j->type = JSON_BOOL;
        ps->p += 5;
        return j;
    } else if (left >= 4 && !memcmp(ps->p, "null", 4)) {
        ps->p += 4;
        return j;
    } else if (c == '-' || (c >= '0' && c <= '9')) {
        const char *s = ps->p;
        while (ps->p < ps->end && is_number_char(*ps->p))
            ps->p++;
        j->type = JSON_NUM;
        if ((j->str = strndup(s, (size_t)(ps->p - s)))) {
            char *stop;
            (void)strtod(j->str, &stop);
            if (!*stop) return j;
        }
    }
    json_free(j);
    return NULL;
}

struct json *json_parse(const char *text, size_t len)
{
    struct parser ps = { text, text + len, 0 };
    struct json *j = parse_value(&ps, 0);
    skip_space(&ps);
    if (j && ps.p != ps.end) {
        json_free(j);
        return NULL;
    }
    return j;
}

struct json *json_parse_file(const char *path, int *err)
{
    *err = 0;
    FILE *f = fopen(path, "rb");
    if (!f) {
        *err = errno;
        return NULL;
    }
    char *buf = malloc(MAX_FILE);
    struct json *j = NULL;
    if (buf) {
        size_t n = fread(buf, 1, MAX_FILE, f);
        if (n < MAX_FILE && !ferror(f)) j = json_parse(buf, n);
    }
    free(buf);
    fclose(f);
    if (!j) *err = EINVAL;
    return j;
}

void json_free(struct json *j)
{
    while (j) {
        struct json *next = j->next;
        json_free(j->child);
        free(j->key);
        free(j->str);
        free(j);
        j = next;
    }
}

const struct json *json_get(const struct json *obj, const char *key)
{
    if (!obj || obj->type != JSON_OBJ) return NULL;
    for (const struct json *j = obj->child; j; j = j->next)
        if (!strcmp(j->key, key)) return j;
    return NULL;
}

const char *json_string(const struct json *j) { return j && j->type == JSON_STR ? j->str : NULL; }

bool json_int(const struct json *j, long *out)
{
    if (!j || j->type != JSON_NUM) return false;
    char *stop;
    errno = 0;
    long v = strtol(j->str, &stop, 10);
    if (*stop || errno) return false;
    *out = v;
    return true;
}

bool json_bool(const struct json *j, bool *out)
{
    if (!j || j->type != JSON_BOOL) return false;
    *out = j->b;
    return true;
}

static bool sb_grow(struct sbuf *sb, size_t need)
{
    if (sb->failed) return false;
    if (sb->len + need + 1 <= sb->cap) return true;
    size_t cap = sb->cap ? sb->cap : 256;
    while (cap < sb->len + need + 1)
        cap *= 2;
    char *p = realloc(sb->p, cap);
    if (!p) {
        sb->failed = true;
        return false;
    }
    sb->p = p;
    sb->cap = cap;
    return true;
}

void sb_add(struct sbuf *sb, const char *s, size_t n)
{
    if (!sb_grow(sb, n)) return;
    memcpy(sb->p + sb->len, s, n);
    sb->len += n;
    sb->p[sb->len] = 0;
}

void sb_puts(struct sbuf *sb, const char *s) { sb_add(sb, s, strlen(s)); }

void sb_printf(struct sbuf *sb, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0 || !sb_grow(sb, (size_t)n)) return;
    va_start(ap, fmt);
    vsnprintf(sb->p + sb->len, (size_t)n + 1, fmt, ap);
    va_end(ap);
    sb->len += (size_t)n;
}

void sb_json_string(struct sbuf *sb, const char *s)
{
    sb_add(sb, "\"", 1);
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') {
            char esc[2] = { '\\', (char)c };
            sb_add(sb, esc, 2);
        } else if (c < 0x20) {
            sb_printf(sb, "\\u%04x", c);
        } else if (c >= 0x7f) {
            sb_add(sb, "?", 1);
        } else {
            sb_add(sb, s, 1);
        }
    }
    sb_add(sb, "\"", 1);
}

void sb_free(struct sbuf *sb)
{
    free(sb->p);
    memset(sb, 0, sizeof(*sb));
}
