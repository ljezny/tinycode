/* repomap.h - compact map of a project: source files and their top-level definitions */
#ifndef TC_REPOMAP_H
#define TC_REPOMAP_H

#include <stddef.h>
#include "buf.h"

/* Map of the source files under root/sub (sub may be "" or NULL).
   budget = rough limit in bytes; the map degrades (fewer symbols per file, then
   only directories) to fit. with_lines adds ":line" to every symbol.
   Returns the number of source files found. */
int repomap_build(const char *root, const char *sub, size_t budget, int with_lines,
                  buf_t *out);

/* Top-level definitions of one file's text ("name:line" when with_lines),
   comma-separated, appended to out; returns the count. ext without the dot. */
int repomap_symbols(const char *ext, const char *text, size_t len, int with_lines,
                    int max, buf_t *out);

/* 1 when the path's extension is one of the source files the map knows. */
int repomap_is_source(const char *path);

#endif
