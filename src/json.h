/* json.h - small JSON tree parser / serializer */
#ifndef TC_JSON_H
#define TC_JSON_H

#include <stddef.h>
#include "buf.h"

typedef enum {
    JSON_NULL,
    JSON_BOOL,
    JSON_NUMBER,
    JSON_STRING,
    JSON_ARRAY,
    JSON_OBJECT
} json_type;

typedef struct json_value json_value;
struct json_value {
    json_type type;
    char *key;          /* member name when inside an object */
    json_value *next;   /* sibling in parent array/object */
    union {
        int b;
        double n;
        struct { char *s; size_t len; } str;
        struct { json_value *head, *tail; size_t count; } kids;
    } u;
};

/* Parse. Returns NULL on error and writes a message to err. */
json_value *json_parse(const char *text, size_t len, char *err, size_t errlen);
void json_free(json_value *v);
json_value *json_clone(const json_value *v);

/* Constructors */
json_value *json_null(void);
json_value *json_bool(int b);
json_value *json_number(double n);
json_value *json_string(const char *s);
json_value *json_stringn(const char *s, size_t n);
json_value *json_array(void);
json_value *json_object(void);

/* Containers. Ownership of val is transferred. */
void json_push(json_value *arr, json_value *val);
void json_set(json_value *obj, const char *key, json_value *val); /* replaces */
void json_remove(json_value *obj, const char *key);
json_value *json_get(const json_value *obj, const char *key);
json_value *json_at(const json_value *arr, size_t idx);
size_t json_count(const json_value *v);
json_value *json_last(const json_value *arr);
/* Detach and free the last element of an array. */
void json_pop(json_value *arr);

/* Accessors with defaults */
const char *json_str(const json_value *v, const char *def);
const char *json_get_str(const json_value *obj, const char *key, const char *def);
double json_get_num(const json_value *obj, const char *key, double def);
int json_get_bool(const json_value *obj, const char *key, int def);

/* Serialize compactly into b. */
void json_write(buf_t *b, const json_value *v);
char *json_to_string(const json_value *v);
/* Write a JSON string literal; invalid UTF-8 is replaced with U+FFFD. */
void json_write_string(buf_t *b, const char *s, size_t len);
/* Replace invalid UTF-8 sequences; returns malloc'd string. */
char *utf8_sanitize(const char *s, size_t len, size_t *out_len);

#endif
