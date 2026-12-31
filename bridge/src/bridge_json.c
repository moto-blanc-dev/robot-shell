#include "bridge.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void sbuf_init(sbuf_t *b, size_t initial_cap) {
    if (initial_cap < 64) initial_cap = 64;
    b->data = malloc(initial_cap);
    b->len = 0;
    b->cap = b->data ? initial_cap : 0;
    if (b->data) b->data[0] = '\0';
}

void sbuf_free(sbuf_t *b) {
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

char *sbuf_detach(sbuf_t *b) {
    char *p = b->data;
    if (!p) return strdup("");
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
    return p;
}

static bool sbuf_reserve(sbuf_t *b, size_t extra) {
    if (b->len + extra + 1 <= b->cap) return true;
    size_t ncap = b->cap ? b->cap * 2 : 128;
    while (ncap < b->len + extra + 1) ncap *= 2;
    char *nd = realloc(b->data, ncap);
    if (!nd) return false;
    b->data = nd;
    b->cap = ncap;
    return true;
}

void sbuf_append_n(sbuf_t *b, const char *s, size_t n) {
    if (!s || n == 0) return;
    if (!sbuf_reserve(b, n)) return;
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

void sbuf_append(sbuf_t *b, const char *s) {
    if (!s) return;
    sbuf_append_n(b, s, strlen(s));
}

void sbuf_append_char(sbuf_t *b, char c) {
    if (!sbuf_reserve(b, 1)) return;
    b->data[b->len++] = c;
    b->data[b->len] = '\0';
}

void sbuf_printf(sbuf_t *b, const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n > 0 && sbuf_reserve(b, (size_t)n)) {
        vsnprintf(b->data + b->len, (size_t)n + 1, fmt, ap2);
        b->len += (size_t)n;
    }
    va_end(ap2);
}

void sbuf_append_json_str(sbuf_t *b, const char *s) {
    if (!s) s = "";
    sbuf_append_char(b, '"');
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        unsigned char c = *p;
        if (c == '"' || c == '\\') {
            sbuf_append_char(b, '\\');
            sbuf_append_char(b, (char)c);
        } else if (c == '\n') {
            sbuf_append_n(b, "\\n", 2);
        } else if (c == '\r') {
            sbuf_append_n(b, "\\r", 2);
        } else if (c == '\t') {
            sbuf_append_n(b, "\\t", 2);
        } else if (c < 0x20) {
            sbuf_printf(b, "\\u%04x", c);
        } else {
            sbuf_append_char(b, (char)c);
        }
    }
    sbuf_append_char(b, '"');
}

void sbuf_append_base64(sbuf_t *b, const uint8_t *data, size_t len) {
    static const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    if (!b || !data || len == 0) return;
    size_t out_len = ((len + 2) / 3) * 4;
    if (!sbuf_reserve(b, out_len)) return;
    char *dst = b->data + b->len;
    size_t i = 0;
    while (i + 3 <= len) {
        uint32_t v = ((uint32_t)data[i] << 16) | ((uint32_t)data[i + 1] << 8) | (uint32_t)data[i + 2];
        *dst++ = kB64[(v >> 18) & 0x3F];
        *dst++ = kB64[(v >> 12) & 0x3F];
        *dst++ = kB64[(v >> 6) & 0x3F];
        *dst++ = kB64[v & 0x3F];
        i += 3;
    }
    if (i < len) {
        uint32_t v = (uint32_t)data[i] << 16;
        if (i + 1 < len) v |= (uint32_t)data[i + 1] << 8;
        *dst++ = kB64[(v >> 18) & 0x3F];
        *dst++ = kB64[(v >> 12) & 0x3F];
        *dst++ = (i + 1 < len) ? kB64[(v >> 6) & 0x3F] : '=';
        *dst++ = '=';
    }
    b->len += out_len;
    b->data[b->len] = '\0';
}

const char *json_skip_ws(const char *p) {
    while (p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
    return p;
}

static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

bool json_parse_string_at(const char **pp, char *out, size_t out_sz) {
    const char *p = *pp;
    if (!p || *p != '"') return false;
    p++;
    size_t i = 0;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) {
            p++;
            char ch = *p++;
            if (ch == 'n') {
                if (out && i + 1 < out_sz) out[i++] = '\n';
            } else if (ch == 'r') {
                if (out && i + 1 < out_sz) out[i++] = '\r';
            } else if (ch == 't') {
                if (out && i + 1 < out_sz) out[i++] = '\t';
            } else if (ch == 'b') {
                if (out && i + 1 < out_sz) out[i++] = '\b';
            } else if (ch == 'f') {
                if (out && i + 1 < out_sz) out[i++] = '\f';
            } else if (ch == 'u' && p[0] && p[1] && p[2] && p[3]) {
                int h0 = hex_nibble(p[0]), h1 = hex_nibble(p[1]);
                int h2 = hex_nibble(p[2]), h3 = hex_nibble(p[3]);
                if (h0 >= 0 && h1 >= 0 && h2 >= 0 && h3 >= 0) {
                    uint32_t cp = (uint32_t)((h0 << 12) | (h1 << 8) | (h2 << 4) | h3);
                    p += 4;
                    if (out) {
                        if (cp < 0x80) {
                            if (i + 1 < out_sz) out[i++] = (char)cp;
                        } else if (cp < 0x800) {
                            if (i + 2 < out_sz) {
                                out[i++] = (char)(0xC0 | (cp >> 6));
                                out[i++] = (char)(0x80 | (cp & 0x3F));
                            }
                        } else {
                            if (i + 3 < out_sz) {
                                out[i++] = (char)(0xE0 | (cp >> 12));
                                out[i++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                                out[i++] = (char)(0x80 | (cp & 0x3F));
                            }
                        }
                    }
                }
            } else {
                if (out && i + 1 < out_sz) out[i++] = ch;
            }
        } else {
            if (out && i + 1 < out_sz) out[i++] = *p;
            p++;
        }
    }
    if (out && out_sz > 0) out[i] = '\0';
    if (*p == '"') p++;
    *pp = p;
    return true;
}

const char *json_skip_value(const char *p) {
    p = json_skip_ws(p);
    if (!p || !*p) return p;
    if (*p == '"') {
        json_parse_string_at(&p, NULL, 0);
        return p;
    }
    if (*p == '{' || *p == '[') {
        char open = *p;
        char close = (open == '{') ? '}' : ']';
        int depth = 1;
        p++;
        while (*p && depth > 0) {
            if (*p == '"') {
                json_parse_string_at(&p, NULL, 0);
                continue;
            }
            if (*p == open) depth++;
            else if (*p == close) depth--;
            p++;
        }
        return p;
    }
    while (*p && *p != ',' && *p != '}' && *p != ']' &&
           *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
        p++;
    }
    return p;
}

const char *json_obj_find_val(const char *obj_start, const char *target_key) {
    if (!obj_start || !target_key) return NULL;
    const char *p = json_skip_ws(obj_start);
    if (!p || *p != '{') return NULL;
    p++;
    while (*p) {
        p = json_skip_ws(p);
        if (!*p || *p == '}') return NULL;
        if (*p == ',') { p++; continue; }
        if (*p != '"') return NULL;
        char key[128];
        if (!json_parse_string_at(&p, key, sizeof(key))) return NULL;
        p = json_skip_ws(p);
        if (*p != ':') return NULL;
        p = json_skip_ws(p + 1);
        if (strcmp(key, target_key) == 0) {
            return p;
        }
        p = json_skip_value(p);
    }
    return NULL;
}

bool json_get_string(const char *json, const char *key, char *out, size_t out_sz) {
    const char *v = json_obj_find_val(json, key);
    if (!v || *v != '"') return false;
    return json_parse_string_at(&v, out, out_sz);
}

bool json_get_string_any_occ(const char *json, const char *target_key, char *out, size_t out_sz) {
    if (!json || !target_key) return false;
    const char *p = json_skip_ws(json);
    if (!p || *p != '{') return false;
    p++;
    while (*p) {
        p = json_skip_ws(p);
        if (!*p || *p == '}') return false;
        if (*p == ',') { p++; continue; }
        if (*p != '"') return false;
        char key[128];
        if (!json_parse_string_at(&p, key, sizeof(key))) return false;
        p = json_skip_ws(p);
        if (*p != ':') return false;
        p = json_skip_ws(p + 1);
        if (strcmp(key, target_key) == 0 && *p == '"') {
            return json_parse_string_at(&p, out, out_sz);
        }
        p = json_skip_value(p);
    }
    return false;
}

bool json_get_int(const char *json, const char *key, int *out) {
    const char *v = json_obj_find_val(json, key);
    if (!v || !out) return false;
    char *end = NULL;
    long n = strtol(v, &end, 10);
    if (end == v) return false;
    *out = (int)n;
    return true;
}

bool json_get_int64(const char *json, const char *key, int64_t *out) {
    const char *v = json_obj_find_val(json, key);
    if (!v || !out) return false;
    char *end = NULL;
    long long n = strtoll(v, &end, 10);
    if (end == v) return false;
    *out = (int64_t)n;
    return true;
}

bool json_get_double(const char *json, const char *key, double *out) {
    const char *v = json_obj_find_val(json, key);
    if (!v || !out) return false;
    char *end = NULL;
    double d = strtod(v, &end);
    if (end == v) return false;
    *out = d;
    return true;
}

bool json_get_bool(const char *json, const char *key, bool *out) {
    const char *v = json_obj_find_val(json, key);
    if (!v || !out) return false;
    if (strncmp(v, "true", 4) == 0) { *out = true; return true; }
    if (strncmp(v, "false", 5) == 0) { *out = false; return true; }
    return false;
}

bool json_array_contains(const char *arr_start, const char *needle) {
    if (!arr_start || !needle) return false;
    const char *p = json_skip_ws(arr_start);
    if (!p || *p != '[') return false;
    p++;
    while (*p) {
        p = json_skip_ws(p);
        if (!*p || *p == ']') return false;
        if (*p == ',') { p++; continue; }
        if (*p == '"') {
            char item[128];
            if (json_parse_string_at(&p, item, sizeof(item)) &&
                strcmp(item, needle) == 0) {
                return true;
            }
        } else {
            p = json_skip_value(p);
        }
    }
    return false;
}

int json_parse_string_array(const char *arr_start, char ***out_items, int max_items) {
    if (out_items) *out_items = NULL;
    if (!arr_start || !out_items || max_items <= 0) return 0;
    const char *p = json_skip_ws(arr_start);
    if (!p || *p != '[') return 0;
    p++;

    char **items = NULL;
    int count = 0, cap = 0;
    while (*p && count < max_items) {
        p = json_skip_ws(p);
        if (!*p || *p == ']') break;
        if (*p == ',') { p++; continue; }
        if (*p == '"') {
            char buf[1024];
            if (!json_parse_string_at(&p, buf, sizeof(buf))) break;
            if (count == cap) {
                int ncap = cap ? cap * 2 : 8;
                char **ni = realloc(items, (size_t)ncap * sizeof(*ni));
                if (!ni) break;
                items = ni;
                cap = ncap;
            }
            items[count] = strdup(buf);
            if (!items[count]) break;
            count++;
        } else {
            p = json_skip_value(p);
        }
    }
    *out_items = items;
    return count;
}

int json_parse_string_map(const char *obj_start, char ***out_keys, char ***out_vals, int max_pairs) {
    if (out_keys) *out_keys = NULL;
    if (out_vals) *out_vals = NULL;
    if (!obj_start || !out_keys || !out_vals || max_pairs <= 0) return 0;
    const char *p = json_skip_ws(obj_start);
    if (!p || *p != '{') return 0;
    p++;

    char **keys = NULL, **vals = NULL;
    int count = 0, cap = 0;
    while (*p && count < max_pairs) {
        p = json_skip_ws(p);
        if (!*p || *p == '}') break;
        if (*p == ',') { p++; continue; }
        if (*p != '"') break;
        char kbuf[128];
        if (!json_parse_string_at(&p, kbuf, sizeof(kbuf))) break;
        p = json_skip_ws(p);
        if (*p != ':') break;
        p = json_skip_ws(p + 1);
        if (*p == '"') {
            char vbuf[1024];
            if (!json_parse_string_at(&p, vbuf, sizeof(vbuf))) break;
            if (count == cap) {
                int ncap = cap ? cap * 2 : 8;
                char **nk = realloc(keys, (size_t)ncap * sizeof(*nk));
                char **nv = realloc(vals, (size_t)ncap * sizeof(*nv));
                if (!nk || !nv) {
                    if (nk) keys = nk;
                    if (nv) vals = nv;
                    break;
                }
                keys = nk;
                vals = nv;
                cap = ncap;
            }
            keys[count] = strdup(kbuf);
            vals[count] = strdup(vbuf);
            if (!keys[count] || !vals[count]) {
                free(keys[count]);
                free(vals[count]);
                break;
            }
            count++;
        } else {
            p = json_skip_value(p);
        }
    }
    *out_keys = keys;
    *out_vals = vals;
    return count;
}
