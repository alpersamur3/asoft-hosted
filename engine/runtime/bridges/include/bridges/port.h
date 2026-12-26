// SPDX-License-Identifier: MIT
// The port file: the names and numbers of one phone (its sysfs nodes, input device names, HAL instances, thermal rules
// and so on) that the bridges would otherwise carry in their code. The engine reads one file at its start (xnuhost
// setting `port=FILE`, `--port FILE`, environment ASOFT_PORT) and every site asks this store for its key.
//
// The file is flat: one `key=value` per line, nothing else (no comment, no blank line, no space, no quote), LF line ends,
// the last line ends with LF. A key is `table.name`, [a-z][a-z0-9_]* on both sides of one dot. A value is empty or made of
// [A-Za-z0-9_./:@+,-] only, at most 600 characters; a line is at most 650. A list is its items joined by ','. A key may appear
// once; at most 120 lines and 8192 bytes. Anything else refuses the whole file. `port.format` is 1 or 2 (format 2 is format 1
// plus thermal.zone_skin); another number refuses the file, so an older engine never reads half of a newer file.
//
// A key that is ABSENT means "the code's own value" (what the engine had before ports existed); a key that is EMPTY means "this
// phone has no such thing" and the feature is left out. The accessors keep the two apart, and a value of the wrong shape or
// range is BAD (logged once, and the caller takes its own value). Nothing is loaded unless the setting is given: with no port,
// every accessor answers ABSENT.
#ifndef ASOFT_BRIDGE_PORT_H
#define ASOFT_BRIDGE_PORT_H

#include <stdbool.h>
#include <stddef.h>

#define BR_PORT_MAX_BYTES 8192u
#define BR_PORT_MAX_LINES 120u
#define BR_PORT_MAX_VALUE 600u
#define BR_PORT_MAX_LINE 650u
#define BR_PORT_ITEM 80u                // the longest item of a list of words (with its end)
#define BR_PORT_MAX_ITEMS 16u

typedef enum { BR_PORT_ABSENT = 0, BR_PORT_SET = 1, BR_PORT_EMPTY = 2, BR_PORT_BAD = 3 } br_port_state;

// The shapes of the text a key may carry (the roles of the schema). Each is checked whole, an item at a time for a list.
typedef enum {
  BR_SHAPE_ANY = 0,        // any value the reader lets through
  BR_SHAPE_ZONE,           // a thermal zone type or prefix: [a-z][a-z0-9_-]{1,31}
  BR_SHAPE_SYS_NODE,       // an absolute path under /sys/, [A-Za-z0-9_./-], no "..", no "//", no trailing "/"
  BR_SHAPE_SNAKE32,        // [a-z][a-z0-9_]{1,31}
  BR_SHAPE_SNAKE31,        // [a-z][a-z0-9_]{1,30}
  BR_SHAPE_POWER_NODE,     // /sys/class/power_supply/<n>/<n>, n = [A-Za-z0-9_.-]{1,40} but not ".."
  BR_SHAPE_INPUT_NAME,     // [A-Za-z0-9_.-]{2,40}
  BR_SHAPE_CLASS_DIR,      // /sys/class/<n>
  BR_SHAPE_CLASS_ENTRY,    // /sys/class/<n>/<n>
  BR_SHAPE_DEV_NODE,       // /dev/[a-z0-9_-]+
  BR_SHAPE_PREFIX16,       // [a-z0-9_]{1,16}
  BR_SHAPE_HOST_FILE,      // an absolute path under /mnt/, /vendor/, /data/ or /sys/, [A-Za-z0-9_./-], no "..", no "//"
  BR_SHAPE_IFNAME,         // a Linux interface name: [a-z][a-z0-9_.-]{1,14}
} br_port_shape;

// ---- the reader -----------------------------------------------------------------------------------
// Reads the whole file and keeps it as this process's port. 0, or -1 with `why` set to "line N: reason" (or "cannot read: ...",
// "file too big", "empty file"); then nothing is kept and the store is as it was. A second load replaces the first.
int br_port_load(const char *path, char *why, size_t size);
// The same from memory (tests and tools): `text` of `length` bytes, which need no NUL.
int br_port_load_text(const char *text, size_t length, char *why, size_t size);
// Back to "no port" (tests).
void br_port_clear(void);
// For the phone's test tools: loads the file named by the environment variable ASOFT_PORT, as the engine's `port` setting does. 0 when
// it is not set or was read; -1 (a line on stderr) when it was refused.
int br_port_load_env(void);

// ---- the store ------------------------------------------------------------------------------------
bool br_port_loaded(void);
unsigned br_port_count(void);                       // keys kept
const char *br_port_path(void);                     // the file the port came from ("" for text, NULL when none)
// Keys the reader did not know: kept and ignored. i < br_port_unknown_count().
unsigned br_port_unknown_count(void);
const char *br_port_unknown(unsigned i);

// One log line (or a few) naming the keys the sites have read since the load: which of the file's settings this run took.
void br_port_report(void);

// The raw value: ABSENT (*value NULL), EMPTY (*value ""), or SET.
br_port_state br_port_get(const char *key, const char **value);
// A whole decimal number in [lo, hi]: SET (*out), ABSENT, EMPTY, or BAD.
br_port_state br_port_int(const char *key, long lo, long hi, long *out);
// The text, checked against its shape: SET (*out), ABSENT, EMPTY, or BAD.
br_port_state br_port_text(const char *key, br_port_shape shape, const char **out);
// A list of numbers, each in [lo, hi], between nmin and nmax items: SET (out[0..*n)), ABSENT, EMPTY (no item), or BAD.
br_port_state br_port_ints(const char *key, long lo, long hi, unsigned nmin, unsigned nmax, long *out, unsigned *n);
// A list of words, each of `shape`, at most nmax of them (nmax <= BR_PORT_MAX_ITEMS): SET, ABSENT, EMPTY, or BAD.
br_port_state br_port_words(const char *key, br_port_shape shape, unsigned nmax, char items[][BR_PORT_ITEM], unsigned *n);

// For a site that only wants an answer: the text of the key when SET, "" when EMPTY (the feature is off), `builtin` when ABSENT or BAD.
const char *br_port_text_or(const char *key, br_port_shape shape, const char *builtin);
// The number of the key when SET, else `builtin` (ABSENT, EMPTY and BAD alike).
long br_port_int_or(const char *key, long lo, long hi, long builtin);

// Whether `value` has the shape (the checks above, for a caller that got its text elsewhere).
bool br_port_shape_ok(br_port_shape shape, const char *value);

#endif
