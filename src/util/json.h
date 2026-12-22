/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The small amount of JSON the control protocol and the start-up files need: a bounded parser and a string
 * builder. */
#ifndef USBIPD_JSON_H
#define USBIPD_JSON_H

#include <stdbool.h>
#include <stddef.h>

enum json_type { JSON_NULL, JSON_BOOL, JSON_NUM, JSON_STR, JSON_ARR, JSON_OBJ };

struct json {
    enum json_type type;
    bool b;
    char *key;           /* member name inside an object */
    char *str;           /* string value, or the source text of a number */
    struct json *child;  /* first element or member */
    struct json *next;
};

/* One value covering the whole input, or NULL. */
struct json *json_parse(const char *text, size_t len);
struct json *json_parse_file(const char *path, int *err);
void json_free(struct json *j);
const struct json *json_get(const struct json *obj, const char *key);
const char *json_string(const struct json *j);              /* NULL unless a string */
bool json_int(const struct json *j, long *out);              /* integral numbers only */
bool json_bool(const struct json *j, bool *out);

struct sbuf {
    char *p;
    size_t len, cap;
    bool failed;
};

void sb_add(struct sbuf *sb, const char *s, size_t n);
void sb_puts(struct sbuf *sb, const char *s);
void sb_printf(struct sbuf *sb, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void sb_json_string(struct sbuf *sb, const char *s); /* quoted and escaped; bytes outside ASCII become '?' */
void sb_free(struct sbuf *sb);

#endif
