#include "json.h"
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

typedef struct {
    const char* p;
    int depth;
    int err;
} jp_t;

static void jskip(jp_t* s) {
    while (*s->p == ' ' || *s->p == '\t' || *s->p == '\n' || *s->p == '\r') s->p++;
}

static int hexv(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return 0;
}

static void put_utf8(char* out, size_t* n, unsigned cp) {
    if (cp < 0x80) {
        out[(*n)++] = (char)cp;
    } else if (cp < 0x800) {
        out[(*n)++] = (char)(0xC0 | (cp >> 6));
        out[(*n)++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out[(*n)++] = (char)(0xE0 | (cp >> 12));
        out[(*n)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[(*n)++] = (char)(0x80 | (cp & 0x3F));
    } else {
        out[(*n)++] = (char)(0xF0 | (cp >> 18));
        out[(*n)++] = (char)(0x80 | ((cp >> 12) & 0x3F));
        out[(*n)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[(*n)++] = (char)(0x80 | (cp & 0x3F));
    }
}

static char* parse_str(jp_t* s) {
    /* s->p points at the opening quote */
    s->p++;
    size_t cap = strlen(s->p) + 8;
    char* out = (char*)malloc(cap);
    if (!out) { s->err = 1; return NULL; }
    size_t n = 0;
    while (*s->p && *s->p != '"') {
        unsigned char c = (unsigned char)*s->p++;
        if (c == '\\') {
            char e = *s->p;
            if (!e) break;
            s->p++;
            switch (e) {
                case 'n': out[n++] = '\n'; break;
                case 't': out[n++] = '\t'; break;
                case 'r': out[n++] = '\r'; break;
                case 'b': out[n++] = '\b'; break;
                case 'f': out[n++] = '\f'; break;
                case 'u': {
                    unsigned cp = 0;
                    for (int k = 0; k < 4 && isxdigit((unsigned char)*s->p); k++) {
                        cp <<= 4;
                        cp |= (unsigned)hexv(*s->p++);
                    }
                    if (cp >= 0xD800 && cp <= 0xDBFF && s->p[0] == '\\' && s->p[1] == 'u') {
                        const char* save = s->p;
                        s->p += 2;
                        unsigned lo = 0;
                        for (int k = 0; k < 4 && isxdigit((unsigned char)*s->p); k++) {
                            lo <<= 4;
                            lo |= (unsigned)hexv(*s->p++);
                        }
                        if (lo >= 0xDC00 && lo <= 0xDFFF)
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        else
                            s->p = save;
                    }
                    put_utf8(out, &n, cp);
                    break;
                }
                default: out[n++] = e; break;
            }
        } else {
            out[n++] = (char)c;
        }
    }
    if (*s->p != '"') s->err = 1;
    else s->p++;
    out[n] = 0;
    return out;
}

static void add_item(jval* v, char* key, jval* child) {
    int cap = v->n + 1;
    v->items = (jval**)realloc(v->items, sizeof(jval*) * (size_t)cap);
    if (v->type == 5) v->keys = (char**)realloc(v->keys, sizeof(char*) * (size_t)cap);
    if (!v->items || (v->type == 5 && !v->keys)) {
        free(child);
        free(key);
        return;
    }
    v->items[v->n] = child;
    if (v->type == 5) v->keys[v->n] = key;
    v->n++;
}

static jval* parse_val(jp_t* s) {
    if (s->err) return NULL;
    if (s->depth > 40) { s->err = 1; return NULL; }
    jskip(s);
    char c = *s->p;
    if (c == '{' || c == '[') {
        int isobj = (c == '{');
        s->p++;
        s->depth++;
        jval* v = (jval*)calloc(1, sizeof(jval));
        if (!v) { s->err = 1; return NULL; }
        v->type = isobj ? 5 : 4;
        jskip(s);
        if (*s->p == (isobj ? '}' : ']')) { s->p++; s->depth--; return v; }
        for (;;) {
            char* key = NULL;
            if (isobj) {
                jskip(s);
                if (*s->p != '"') { s->err = 1; break; }
                key = parse_str(s);
                if (!key) break;
                jskip(s);
                if (*s->p != ':') { free(key); s->err = 1; break; }
                s->p++;
            }
            jval* child = parse_val(s);
            if (!child) { free(key); break; }
            add_item(v, key, child);
            jskip(s);
            if (*s->p == ',') { s->p++; continue; }
            if (*s->p == (isobj ? '}' : ']')) { s->p++; break; }
            s->err = 1;
            break;
        }
        s->depth--;
        if (s->err) { json_free(v); return NULL; }
        return v;
    }
    if (c == '"') {
        char* str = parse_str(s);
        if (!str) return NULL;
        jval* v = (jval*)calloc(1, sizeof(jval));
        if (!v) { free(str); s->err = 1; return NULL; }
        v->type = 3;
        v->str = str;
        return v;
    }
    if (!strncmp(s->p, "true", 4)) {
        s->p += 4;
        jval* v = (jval*)calloc(1, sizeof(jval));
        if (!v) { s->err = 1; return NULL; }
        v->type = 1; v->b = 1;
        return v;
    }
    if (!strncmp(s->p, "false", 5)) {
        s->p += 5;
        jval* v = (jval*)calloc(1, sizeof(jval));
        if (!v) { s->err = 1; return NULL; }
        v->type = 1; v->b = 0;
        return v;
    }
    if (!strncmp(s->p, "null", 4)) {
        s->p += 4;
        jval* v = (jval*)calloc(1, sizeof(jval));
        if (!v) { s->err = 1; return NULL; }
        v->type = 0;
        return v;
    }
    if (c == '-' || isdigit((unsigned char)c)) {
        char* end = NULL;
        double d = strtod(s->p, &end);
        if (end == s->p) { s->err = 1; return NULL; }
        s->p = end;
        jval* v = (jval*)calloc(1, sizeof(jval));
        if (!v) { s->err = 1; return NULL; }
        v->type = 2; v->num = d;
        return v;
    }
    s->err = 1;
    return NULL;
}

jval* json_parse(const char* text) {
    if (!text) return NULL;
    jp_t s;
    s.p = text;
    s.depth = 0;
    s.err = 0;
    jval* v = parse_val(&s);
    if (s.err) { json_free(v); return NULL; }
    return v;
}

void json_free(jval* v) {
    if (!v) return;
    if (v->type == 3) free(v->str);
    if (v->items) {
        for (int i = 0; i < v->n; i++) {
            json_free(v->items[i]);
            if (v->keys) free(v->keys[i]);
        }
        free(v->items);
        free(v->keys);
    }
    free(v);
}

jval* jget(jval* o, const char* key) {
    if (!o || o->type != 5 || !o->keys) return NULL;
    for (int i = 0; i < o->n; i++) {
        if (o->keys[i] && !strcmp(o->keys[i], key)) return o->items[i];
    }
    return NULL;
}

jval* jat(jval* a, int i) {
    if (!a || (a->type != 4 && a->type != 5) || i < 0 || i >= a->n) return NULL;
    return a->items[i];
}

const char* jstr(jval* v, const char* def) {
    if (v && v->type == 3 && v->str) return v->str;
    return def;
}

double jnum(jval* v, double def) {
    if (v && v->type == 2) return v->num;
    if (v && v->type == 3) { double d = atof(v->str); return d; }
    return def;
}

int jint(jval* v, int def) {
    if (v && v->type == 2) return (int)v->num;
    return def;
}

int jbool(jval* v, int def) {
    if (v && v->type == 1) return v->b;
    if (v && v->type == 2) return v->num != 0;
    return def;
}

int jlen(jval* v) {
    if (!v) return 0;
    if (v->type == 4 || v->type == 5) return v->n;
    return 0;
}
