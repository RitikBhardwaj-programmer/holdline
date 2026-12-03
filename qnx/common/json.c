#include "json.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

/* ---- whole-line check (Codex pre-ship Low: an unterminated object was
 * accepted and forwarded) ---- */

static const char *skip_sp(const char *p)
{
    while (*p == ' ') {
        p++;
    }
    return p;
}

/* A JSON string from its opening quote. Returns the byte after the closing
 * quote, or NULL. Raw control bytes are not allowed inside. */
static const char *scan_string(const char *p)
{
    if (*p != '"') {
        return NULL;
    }
    p++;
    while (*p != '"') {
        if (*p == '\0' || (unsigned char)*p < 0x20) {
            return NULL;
        }
        if (*p == '\\') {
            p++;
            if (strchr("\"\\/bfnrtu", *p) == NULL || *p == '\0') {
                return NULL;
            }
        }
        p++;
    }
    return p + 1;
}

static const char *scan_value(const char *p)
{
    if (*p == '"') {
        return scan_string(p);
    }
    if (*p == '-' || (*p >= '0' && *p <= '9')) {
        if (*p == '-') {
            p++;
        }
        if (*p < '0' || *p > '9') {
            return NULL; /* '-' must start a number */
        }
        while (*p >= '0' && *p <= '9') {
            p++;
        }
        return p;
    }
    static const char *const lit[] = { "true", "false", "null" };
    for (size_t i = 0; i < sizeof lit / sizeof lit[0]; i++) {
        const size_t n = strlen(lit[i]);
        if (strncmp(p, lit[i], n) == 0) {
            return p + n;
        }
    }
    return NULL;
}

bool hl_json_line_ok(const char *line)
{
    const char *p = skip_sp(line);
    if (*p != '{') {
        return false;
    }
    p = skip_sp(p + 1);
    if (*p != '}') {
        for (;;) {
            p = scan_string(p);
            if (p == NULL) {
                return false;
            }
            p = skip_sp(p);
            if (*p != ':') {
                return false;
            }
            p = scan_value(skip_sp(p + 1));
            if (p == NULL) {
                return false;
            }
            p = skip_sp(p);
            if (*p == '}') {
                break;
            }
            if (*p != ',') {
                return false;
            }
            p = skip_sp(p + 1);
        }
    }
    p++; /* the closing brace */
    while (*p == ' ' || *p == '\t' || *p == '\r') {
        p++;
    }
    return *p == '\0';
}

/* ---- field lookup ----
 * jfind() walks the object pair by pair, so a key is matched only in key
 * position (a value or another key that merely contains the text is skipped). */
static const char *jfind(const char *line, const char *key)
{
    const char *p = line;
    while (*p == ' ') {
        p++;
    }
    if (*p != '{') {
        return NULL;
    }
    p++;
    for (;;) {
        while (*p == ' ' || *p == ',') {
            p++;
        }
        if (*p != '"') {
            return NULL; /* end of object or garbage */
        }
        const char *k = ++p;
        while (*p != '\0' && *p != '"') {
            if (*p == '\\' && p[1] != '\0') {
                p++;
            }
            p++;
        }
        if (*p != '"') {
            return NULL;
        }
        const size_t klen = (size_t)(p - k);
        p++;
        while (*p == ' ') {
            p++;
        }
        if (*p != ':') {
            return NULL;
        }
        p++;
        while (*p == ' ') {
            p++;
        }
        if (klen == strlen(key) && strncmp(k, key, klen) == 0) {
            return p;
        }
        if (*p == '"') { /* skip a string value */
            p++;
            while (*p != '\0' && *p != '"') {
                if (*p == '\\' && p[1] != '\0') {
                    p++;
                }
                p++;
            }
            if (*p == '"') {
                p++;
            }
        } else {
            while (*p != '\0' && *p != ',' && *p != '}') {
                p++;
            }
        }
    }
}

bool hl_json_has(const char *line, const char *key)
{
    return jfind(line, key) != NULL;
}

bool hl_json_str(const char *line, const char *key, char *out, size_t n)
{
    const char *p = jfind(line, key);
    if (p == NULL || *p != '"') {
        return false;
    }
    p++;
    size_t i = 0;
    while (*p != '\0' && *p != '"' && i + 1 < n) {
        out[i++] = *p++;
    }
    out[i] = '\0';
    return *p == '"';
}

bool hl_json_int(const char *line, const char *key, long *v)
{
    const char *p = jfind(line, key);
    if (p == NULL) {
        return false;
    }
    char *end;
    errno = 0;
    long x = strtol(p, &end, 10);
    if (end == p || errno != 0) {
        return false;
    }
    while (*end == ' ') {
        end++;
    }
    if (*end != ',' && *end != '}') {
        return false; /* also an unterminated object: '\0' after the number */
    }
    *v = x;
    return true;
}
