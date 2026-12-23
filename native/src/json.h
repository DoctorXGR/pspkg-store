// Tiny JSON DOM for the pspkg app. Handles objects, arrays, strings
// (with \uXXXX escapes), numbers, booleans and null. Enough for the store API.
#pragma once
#include <stddef.h>

typedef struct jval {
    int type; /* 0 null, 1 bool, 2 number, 3 string, 4 array, 5 object */
    double num;
    int b;
    char* str;
    struct jval** items; /* array items or object values */
    char** keys;         /* object keys (NULL for arrays) */
    int n;
} jval;

jval* json_parse(const char* text);
void json_free(jval* v);
jval* jget(jval* o, const char* key);
jval* jat(jval* a, int i);
const char* jstr(jval* v, const char* def);
double jnum(jval* v, double def);
int jint(jval* v, int def);
int jbool(jval* v, int def);
int jlen(jval* v);
