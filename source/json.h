// A small pull-style JSON reader: just enough to walk index documents.
//
//   json_init(&j, text, len);
//   if (json_enter(&j, '{'))
//       while (json_next_member(&j, &key)) {
//           if (!strcmp(key.data, "name")) json_string(&j, &name);
//           else json_skip(&j);
//       }
//
// Every value must be consumed (parsed or skipped) before asking for the
// next member or element. Any syntax error sets j.err and ends iteration.
#pragma once
#include <stdbool.h>
#include <stddef.h>

#include "util.h"

typedef struct {
    const char *p, *end;
    bool err;
} Json;

void json_init(Json *j, const char *text, size_t len);
// Next significant character without consuming it; 0 at the end of input.
char json_peek(Json *j);
// Consumes an opening '{' or '['. False (without error) if the value is something else.
bool json_enter(Json *j, char open);
bool json_next_member(Json *j, Buf *key);
bool json_next_element(Json *j);
// out may be NULL to discard the string. out is NUL-terminated on success.
bool json_string(Json *j, Buf *out);
bool json_number(Json *j, double *out);
bool json_skip(Json *j);
