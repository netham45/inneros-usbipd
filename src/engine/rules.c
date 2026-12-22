/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "rules.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool rule_matches(const struct rule *r, const struct usb_dev_info *dev)
{
    switch (r->kind) {
    case RULE_MODEL:
        return dev->vid == r->vid && dev->pid == r->pid;
    case RULE_EXACT:
        return dev->vid == r->vid && dev->pid == r->pid && !strcmp(dev->serial, r->serial);
    case RULE_SLOT:
        return !strcmp(dev->slot, r->slot);
    case RULE_ALL:
        return true;
    }
    return false;
}

struct rule_match rules_match(const struct rule_set *set, const struct usb_dev_info *dev)
{
    struct rule_match m = { 0, false, false };
    for (unsigned i = 0; i < set->n; i++) {
        const struct rule *r = &set->r[i];
        if (!rule_matches(r, dev)) continue;
        m.mask |= 1u << i;
        if (!r->enabled) continue;
        m.enabled = true;
        if (r->allow_mounted) m.allow_mounted = true;
    }
    return m;
}

static bool only_members(const struct json *obj, const char *const *names)
{
    for (const struct json *j = obj->child; j; j = j->next) {
        const char *const *n = names;
        while (*n && strcmp(*n, j->key))
            n++;
        if (!*n) return false;
    }
    return true;
}

static bool parse_id(const struct json *j, uint16_t *out)
{
    const char *s = json_string(j);
    if (!s || strlen(s) != 4 || strspn(s, "0123456789abcdefABCDEF") != 4) return false;
    *out = (uint16_t)strtoul(s, NULL, 16);
    return true;
}

static bool printable(const char *s, size_t max)
{
    size_t n = strlen(s);
    if (!n || n > max) return false;
    for (; *s; s++)
        if (*s < 0x20 || *s > 0x7e) return false;
    return true;
}

/* <bus>-<port>[.<port>]... */
static bool valid_slot(const char *s)
{
    size_t n = strspn(s, "0123456789");
    if (!n || s[n] != '-' || strlen(s) >= USB_SLOT_LEN) return false;
    s += n + 1;
    for (;;) {
        n = strspn(s, "0123456789");
        if (!n) return false;
        s += n;
        if (!*s) return true;
        if (*s++ != '.') return false;
    }
}

static const char *parse_rule(const struct json *j, struct rule *r)
{
    static const char *const keys[] = { "name", "enabled", "match", "allow_mounted", NULL };
    static const char *const match_keys[] = { "vid", "pid", "serial", "slot", NULL };
    memset(r, 0, sizeof(*r));
    if (j->type != JSON_OBJ || !only_members(j, keys)) return "a rule is {name, enabled, match[, allow_mounted]}";
    const char *name = json_string(json_get(j, "name"));
    /* Names are only echoed back to people, so any non-empty bytes of bounded length do. */
    if (!name || !*name || strlen(name) >= sizeof(r->name)) return "name must be 1-63 characters";
    snprintf(r->name, sizeof(r->name), "%s", name);
    if (!json_bool(json_get(j, "enabled"), &r->enabled)) return "enabled must be a boolean";
    const struct json *am = json_get(j, "allow_mounted");
    if (am && !json_bool(am, &r->allow_mounted)) return "allow_mounted must be a boolean";
    const struct json *m = json_get(j, "match");
    if (!m || m->type != JSON_OBJ || !only_members(m, match_keys)) return "match must be {vid,pid[,serial]} or {slot}";
    const struct json *vid = json_get(m, "vid"), *pid = json_get(m, "pid");
    const struct json *serial = json_get(m, "serial"), *slot = json_get(m, "slot");
    if (slot) {
        const char *s = json_string(slot);
        if (vid || pid || serial) return "a rule has exactly one match form";
        if (!s || !valid_slot(s)) return "slot must look like 1-3 or 1-3.2";
        r->kind = RULE_SLOT;
        snprintf(r->slot, sizeof(r->slot), "%s", s);
        return NULL;
    }
    if (!parse_id(vid, &r->vid) || !parse_id(pid, &r->pid)) return "vid and pid must be 4 hex digits";
    r->kind = RULE_MODEL;
    if (serial) {
        const char *s = json_string(serial);
        if (!s || !printable(s, sizeof(r->serial) - 1)) return "serial must be 1-63 printable ASCII characters";
        r->kind = RULE_EXACT;
        snprintf(r->serial, sizeof(r->serial), "%s", s);
    }
    return NULL;
}

int rules_parse(const struct json *array, struct rule_set *out, char *err, size_t errsz)
{
    if (!array || array->type != JSON_ARR) {
        snprintf(err, errsz, "rules must be an array");
        return -1;
    }
    struct rule_set *set = calloc(1, sizeof(*set));
    if (!set) {
        snprintf(err, errsz, "out of memory");
        return -1;
    }
    for (const struct json *j = array->child; j; j = j->next) {
        const char *why = set->n == USBIPD_MAX_RULES ? "too many rules" : parse_rule(j, &set->r[set->n]);
        if (why) {
            snprintf(err, errsz, "rule %u: %s", set->n, why);
            free(set);
            return -1;
        }
        set->n++;
    }
    *out = *set;
    free(set);
    return 0;
}
