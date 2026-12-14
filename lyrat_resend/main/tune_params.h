// Registry of the tuning parameters of the headset (plan u1-audio-fix goal 002, docs/PARAMS.md): plain C, the PC builds
// it too (tools/ota_test/build_tune.cmd, tools/tests/test_tune_params.py).
//
// A module registers a parameter once at its start: name (at most TP_NAME_MAX chars, also its NVS key), type, range,
// step (a hint for the PC's keys, a set value is not rounded to it), built-in default and the function that applies a
// value. tp_register() applies the value saved on the board if there is one, else the default. From then on the console
// command "p" (tp_command) reads and changes it:
//   p list [FROM]        one line per parameter from index FROM, as many as fit in one reply; "next=N" when more follow
//   p get NAME           one line
//   p set NAME VALUE     applies VALUE (clamped to the range), not saved
//   p save               saves every value that differs from its default, erases the others (TP_NOSAVE: never saved)
//   p defaults           applies every built-in default, the saved values stay until the next "p save"
//   p reset              applies every built-in default and erases every saved value
// The line of a parameter: "NAME=VALUE def=D min=A max=B step=S t=f|i|b[ nosave][ saved]".
// The store (NVS on the board, a table on the PC) comes through tp_store_t, so this file has no platform calls.
#pragma once

#include <stdbool.h>
#include <stddef.h>

#define TP_MAX         48      // parameters at most
#define TP_NAME_MAX    15      // NVS key length

typedef enum { TP_FLOAT = 0, TP_INT = 1, TP_BOOL = 2 } tp_type_t;

#define TP_NOSAVE      1       // flag: a live control only (mute): "p save" never stores it, a start uses the default

// apply(v) puts v into effect and returns the value now in use; read() (may be NULL) returns the value in use when
// something else than this registry can change it (the mute key).
typedef float (*tp_apply_fn)(float v);
typedef float (*tp_read_fn)(void);

typedef struct {
    const char *name;
    tp_type_t   type;
    float       min, max, step, def;
    unsigned    flags;
    tp_apply_fn apply;
    tp_read_fn  read;
} tp_def_t;

// load: true and *v when NAME has a saved value; save: store NAME = v; erase: forget NAME. Return false on failure.
// commit (may be NULL) closes a "p save" / "p reset".
typedef struct {
    bool (*load)(const char *name, float *v);
    bool (*save)(const char *name, float v);
    bool (*erase)(const char *name);
    bool (*commit)(void);
} tp_store_t;

void tp_init(const tp_store_t *store);          // empties the table; store may be NULL (nothing saved)
// Returns the index, or -1: table full, bad name, name taken, min > max, no apply.
int tp_register(const tp_def_t *def);
int tp_count(void);
int tp_find(const char *name);
const tp_def_t *tp_def(int index);
float tp_value(int index);                      // the value in use (read() when the parameter has one)
// Applies v (clamped, an int or bool rounded) to the parameter; returns the value now in use (NAN for a bad index).
float tp_set(int index, float v);
// "p ..." without the leading "p": writes the reply text into out (always NUL-terminated); returns false for a bad
// request (the reply then says what is wrong).
bool tp_command(const char *args, char *out, size_t cap);
// One parameter's line (no newline) into out; returns its length.
int tp_format(int index, char *out, size_t cap);
