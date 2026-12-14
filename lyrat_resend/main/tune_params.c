// Registry of the tuning parameters, see tune_params.h.
#include "tune_params.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    tp_def_t def;
    float    val;       // the value in use as the last apply returned it
    bool     saved;     // the store holds a value for it
} tp_entry_t;

static tp_entry_t s_tab[TP_MAX];
static int s_n;
static const tp_store_t *s_store;

void tp_init(const tp_store_t *store)
{
    memset(s_tab, 0, sizeof(s_tab));
    s_n = 0;
    s_store = store;
}

int tp_count(void) { return s_n; }

static bool name_ok(const char *name)
{
    size_t len = name ? strlen(name) : 0;
    if (len == 0 || len > TP_NAME_MAX) return false;
    for (size_t i = 0; i < len; i++) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) return false;
    }
    return true;
}

int tp_find(const char *name)
{
    if (!name) return -1;
    for (int i = 0; i < s_n; i++) {
        if (strcmp(s_tab[i].def.name, name) == 0) return i;
    }
    return -1;
}

const tp_def_t *tp_def(int index) { return index >= 0 && index < s_n ? &s_tab[index].def : NULL; }

static float clamp_value(const tp_def_t *d, float v)
{
    if (v != v) v = d->def;                     // NaN
    if (d->type != TP_FLOAT) v = roundf(v);
    if (d->type == TP_BOOL) v = v != 0.0f ? 1.0f : 0.0f;
    if (v < d->min) v = d->min;
    if (v > d->max) v = d->max;
    return v;
}

float tp_set(int index, float v)
{
    if (index < 0 || index >= s_n) return NAN;
    tp_entry_t *e = &s_tab[index];
    e->val = e->def.apply(clamp_value(&e->def, v));
    return e->val;
}

float tp_value(int index)
{
    if (index < 0 || index >= s_n) return NAN;
    tp_entry_t *e = &s_tab[index];
    if (e->def.read) e->val = e->def.read();
    return e->val;
}

int tp_register(const tp_def_t *def)
{
    if (s_n >= TP_MAX || !def || !name_ok(def->name) || tp_find(def->name) >= 0 || !def->apply ||
        !(def->min <= def->max)) {
        return -1;
    }
    tp_entry_t *e = &s_tab[s_n];
    e->def = *def;
    e->def.def = clamp_value(def, def->def);
    e->saved = false;
    float v = e->def.def;
    float stored;
    if (!(def->flags & TP_NOSAVE) && s_store && s_store->load && s_store->load(def->name, &stored)) {
        v = stored;
        e->saved = true;
    }
    int index = s_n++;
    tp_set(index, v);
    return index;
}

// Shortest text of a value: integers without a point, others with up to 4 decimals and no trailing zeros.
static void fmt_value(char *out, size_t cap, float v)
{
    if (v == roundf(v) && fabsf(v) < 1e7f) {
        snprintf(out, cap, "%ld", (long)v);
        return;
    }
    snprintf(out, cap, "%.4f", (double)v);
    char *p = out + strlen(out) - 1;
    while (p > out && *p == '0') *p-- = '\0';
    if (*p == '.') *p = '\0';
}

int tp_format(int index, char *out, size_t cap)
{
    if (cap == 0) return 0;
    out[0] = '\0';
    if (index < 0 || index >= s_n) return 0;
    const tp_entry_t *e = &s_tab[index];
    char v[20], d[20], lo[20], hi[20], st[20];
    fmt_value(v, sizeof(v), tp_value(index));
    fmt_value(d, sizeof(d), e->def.def);
    fmt_value(lo, sizeof(lo), e->def.min);
    fmt_value(hi, sizeof(hi), e->def.max);
    fmt_value(st, sizeof(st), e->def.step);
    static const char types[] = "fib";
    int n = snprintf(out, cap, "%s=%s def=%s min=%s max=%s step=%s t=%c%s%s", e->def.name, v, d, lo, hi, st,
                     types[e->def.type], (e->def.flags & TP_NOSAVE) ? " nosave" : "", e->saved ? " saved" : "");
    if (n < 0) n = 0;
    if ((size_t)n >= cap) n = (int)cap - 1;
    return n;
}

// Appends text to out; false when it did not fit (out keeps what was there).
static bool put(char *out, size_t cap, size_t *len, const char *text)
{
    size_t n = strlen(text);
    if (*len + n + 1 > cap) return false;
    memcpy(out + *len, text, n + 1);
    *len += n;
    return true;
}

static bool reply(char *out, size_t cap, bool ok, const char *fmt, const char *arg)
{
    snprintf(out, cap, fmt, arg ? arg : "");
    return ok;
}

static const char USAGE[] = "p list [FROM] | get NAME | set NAME VALUE | save | defaults | reset";

static bool cmd_list(int from, char *out, size_t cap)
{
    char head[48], line[132];
    if (from < 0) from = 0;
    // The head goes first but holds where the list stopped: lines are gathered behind room for it, then moved up.
    if (cap <= sizeof(head)) return reply(out, cap, false, "p list: no room%s", NULL);
    char *body = out + sizeof(head);
    size_t room = cap - sizeof(head), body_len = 0;
    body[0] = '\0';
    int i = from;
    for (; i < s_n; i++) {
        line[0] = '\n';
        tp_format(i, line + 1, sizeof(line) - 1);
        if (!put(body, room, &body_len, line)) break;
    }
    int hl = i < s_n ? snprintf(head, sizeof(head), "params n=%d from=%d next=%d", s_n, from, i)
                     : snprintf(head, sizeof(head), "params n=%d from=%d", s_n, from);
    memcpy(out, head, (size_t)hl);
    memmove(out + hl, body, body_len + 1);
    return true;
}

static bool store_save_all(int *saved, int *erased)
{
    bool ok = true;
    *saved = *erased = 0;
    for (int i = 0; i < s_n; i++) {
        tp_entry_t *e = &s_tab[i];
        if (e->def.flags & TP_NOSAVE) continue;
        float v = tp_value(i);
        if (v != e->def.def) {
            if (s_store->save(e->def.name, v)) {
                e->saved = true;
                (*saved)++;
            } else {
                ok = false;
            }
        } else {
            // Erased also without a known saved value: one saved by an older build must not come back.
            if (s_store->erase(e->def.name)) {
                if (e->saved) (*erased)++;
                e->saved = false;
            }
        }
    }
    if (s_store->commit && !s_store->commit()) ok = false;
    return ok;
}

bool tp_command(const char *args, char *out, size_t cap)
{
    if (!out || cap == 0) return false;
    out[0] = '\0';
    char sub[12] = {0}, name[TP_NAME_MAX + 2] = {0}, value[24] = {0};
    int n = args ? sscanf(args, "%11s %16s %23s", sub, name, value) : 0;
    if (n <= 0 || strcmp(sub, "help") == 0 || strcmp(sub, "?") == 0) return reply(out, cap, n > 0, "%s", USAGE);

    if (strcmp(sub, "list") == 0) {
        int from = n >= 2 ? atoi(name) : 0;
        return cmd_list(from, out, cap);
    }
    if (strcmp(sub, "get") == 0 || strcmp(sub, "set") == 0) {
        if (n < 2) return reply(out, cap, false, "p %s: NAME?", sub);
        int i = tp_find(name);
        if (i < 0) return reply(out, cap, false, "p: no parameter '%s'", name);
        if (strcmp(sub, "set") == 0) {
            if (n < 3) return reply(out, cap, false, "p set %s: VALUE?", name);
            char *end = NULL;
            float v = strtof(value, &end);
            if (end == value || *end != '\0') {
                // on/off for the switches
                if (strcmp(value, "on") == 0) v = 1.0f;
                else if (strcmp(value, "off") == 0) v = 0.0f;
                else return reply(out, cap, false, "p set: '%s' is no number", value);
            }
            tp_set(i, v);
        }
        tp_format(i, out, cap);
        return true;
    }
    if (strcmp(sub, "save") == 0) {
        if (!s_store || !s_store->save || !s_store->erase) return reply(out, cap, false, "p save: no store%s", NULL);
        int saved, erased;
        bool ok = store_save_all(&saved, &erased);
        snprintf(out, cap, "p save %s saved=%d erased=%d", ok ? "ok" : "FAILED", saved, erased);
        return ok;
    }
    if (strcmp(sub, "defaults") == 0 || strcmp(sub, "reset") == 0) {
        bool reset = strcmp(sub, "reset") == 0;
        bool ok = true;
        for (int i = 0; i < s_n; i++) {
            tp_set(i, s_tab[i].def.def);
            if (reset && s_store && s_store->erase && !(s_tab[i].def.flags & TP_NOSAVE)) {
                if (!s_store->erase(s_tab[i].def.name)) ok = false;
                else s_tab[i].saved = false;
            }
        }
        if (reset && s_store && s_store->commit && !s_store->commit()) ok = false;
        snprintf(out, cap, "p %s %s n=%d", sub, ok ? "ok" : "FAILED", s_n);
        return ok;
    }
    snprintf(out, cap, "p: '%s'? %s", sub, USAGE);
    return false;
}
