/* Tiny JSON helpers for the gateway's request lines (docs/protocol.md): one
 * flat object per line, string and integer values. Pure C, no I/O, so the
 * host tests cover it (scripts/test-host.sh). */
#ifndef HOLDLINE_JSON_H
#define HOLDLINE_JSON_H

#include <stdbool.h>
#include <stddef.h>

/* True only if the whole line is exactly one flat JSON object: '{', zero or
 * more "key": value pairs split by ',', a closing '}', then nothing but
 * trailing space, tab or CR. Values are strings, integers, true, false or
 * null; nested objects and arrays are refused. Spaces may appear between
 * tokens (as Python's json.dumps writes them). */
bool hl_json_line_ok(const char *line);

/* True if `key` appears in key position, whatever its value. */
bool hl_json_has(const char *line, const char *key);

/* The string value of `key`, copied into out (at most n-1 bytes). False if
 * the key is missing, the value is not a string, or it does not fit. */
bool hl_json_str(const char *line, const char *key, char *out, size_t n);

/* The integer value of `key`. False if missing or not a whole integer
 * (only spaces, then ',' or '}' may follow it). */
bool hl_json_int(const char *line, const char *key, long *v);

#endif
