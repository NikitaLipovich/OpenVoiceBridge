// PC side of the parameter registry (plan u1-audio-fix goal 002): the firmware's main/tune_params.c with a store in
// memory and appliers that record what they were given, for tools/tests/test_tune_params.py.
#include <string.h>
#include "tune_params.h"

#define EXPORT __declspec(dllexport)
#define SLOTS 64

static struct { char name[TP_NAME_MAX + 1]; float v; int used; } s_mem[SLOTS];
static int s_fail_save, s_commits;
static float s_applied[TP_MAX];
static int s_apply_count[TP_MAX];
static float s_external[TP_MAX];
static int s_has_external[TP_MAX];

static int slot(const char *name)
{
    for (int i = 0; i < SLOTS; i++) if (s_mem[i].used && strcmp(s_mem[i].name, name) == 0) return i;
    return -1;
}
static bool m_load(const char *name, float *v)
{
    int i = slot(name);
    if (i < 0) return false;
    *v = s_mem[i].v;
    return true;
}
static bool m_save(const char *name, float v)
{
    if (s_fail_save) return false;
    int i = slot(name);
    for (int k = 0; i < 0 && k < SLOTS; k++) if (!s_mem[k].used) i = k;
    if (i < 0) return false;
    strncpy(s_mem[i].name, name, TP_NAME_MAX);
    s_mem[i].name[TP_NAME_MAX] = '\0';
    s_mem[i].v = v;
    s_mem[i].used = 1;
    return true;
}
static bool m_erase(const char *name)
{
    int i = slot(name);
    if (i >= 0) s_mem[i].used = 0;
    return true;
}
static bool m_commit(void) { s_commits++; return true; }
static const tp_store_t STORE = {m_load, m_save, m_erase, m_commit};

// One applier per slot: it records the value it was given; the read function returns an outside value when one is set.
#define APPLIER(k) static float ap##k(float v) { s_apply_count[k]++; s_applied[k] = v; return v; } \
                   static float rd##k(void) { return s_has_external[k] ? s_external[k] : s_applied[k]; }
APPLIER(0) APPLIER(1) APPLIER(2) APPLIER(3) APPLIER(4) APPLIER(5) APPLIER(6) APPLIER(7)
static const tp_apply_fn APPLY[] = {ap0, ap1, ap2, ap3, ap4, ap5, ap6, ap7};
static const tp_read_fn READ[] = {rd0, rd1, rd2, rd3, rd4, rd5, rd6, rd7};
static float ap_many(float v) { return v; }
static char s_names[TP_MAX + 8][TP_NAME_MAX + 8];

EXPORT void host_tp_init(int with_store)
{
    tp_init(with_store ? &STORE : NULL);
    memset(s_applied, 0, sizeof(s_applied));
    memset(s_apply_count, 0, sizeof(s_apply_count));
    memset(s_has_external, 0, sizeof(s_has_external));
}
EXPORT void host_mem_clear(void) { memset(s_mem, 0, sizeof(s_mem)); s_commits = 0; }
EXPORT int host_mem_get(const char *name, float *v) { return m_load(name, v); }
EXPORT void host_mem_put(const char *name, float v) { m_save(name, v); }
EXPORT void host_fail_save(int on) { s_fail_save = on; }
EXPORT int host_commits(void) { return s_commits; }

// slot 0..7 picks the recording applier; -1 a silent one (for filling the table); with_read adds the read function.
EXPORT int host_tp_register(const char *name, int type, float lo, float hi, float step, float def, unsigned flags,
                            int slot_k, int with_read)
{
    static int k_names;
    char *copy = s_names[k_names++ % (TP_MAX + 8)];
    strncpy(copy, name, TP_NAME_MAX + 7);
    copy[TP_NAME_MAX + 7] = '\0';
    tp_def_t d = {copy, (tp_type_t)type, lo, hi, step, def, flags,
                  slot_k >= 0 ? APPLY[slot_k] : ap_many, (slot_k >= 0 && with_read) ? READ[slot_k] : NULL};
    return tp_register(&d);
}
EXPORT float host_applied(int k) { return s_applied[k]; }
EXPORT int host_apply_count(int k) { return s_apply_count[k]; }
EXPORT void host_external(int k, float v) { s_external[k] = v; s_has_external[k] = 1; }
EXPORT int host_tp_command(const char *args, char *out, int cap) { return tp_command(args, out, (size_t)cap); }
EXPORT int host_tp_count(void) { return tp_count(); }
EXPORT float host_tp_set(int i, float v) { return tp_set(i, v); }
EXPORT float host_tp_value(int i) { return tp_value(i); }
EXPORT int host_tp_find(const char *name) { return tp_find(name); }
EXPORT int host_tp_register_null_apply(const char *name)
{
    tp_def_t d = {name, TP_FLOAT, 0, 1, 0.1f, 0, 0, NULL, NULL};
    return tp_register(&d);
}
