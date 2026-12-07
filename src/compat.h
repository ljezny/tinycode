/* compat.h - portability helpers (Mac OS X 10.4+, Linux, BSD) */
#ifndef TC_COMPAT_H
#define TC_COMPAT_H

#include <stddef.h>
#include <signal.h>

#define TC_VERSION "0.10.9"

/* Set by the SIGINT handler while the agent is busy. */
extern volatile sig_atomic_t tc_interrupted;

void *xmalloc(size_t n);
void *xcalloc(size_t n, size_t m);
void *xrealloc(void *p, size_t n);
char *xstrdup(const char *s);
char *xstrndup(const char *s, size_t n);

/* strlcpy-like: always NUL-terminates, returns strlen(src). */
size_t tc_strlcpy(char *dst, const char *src, size_t size);
int tc_strcasecmp_prefix(const char *s, const char *prefix);

/* Milliseconds since an arbitrary epoch (gettimeofday based). */
long long tc_now_ms(void);
void tc_sleep_ms(long ms);

/* Read whole file. Returns malloc'd buffer (NUL-terminated) or NULL. */
char *tc_read_file(const char *path, size_t *len_out);
int tc_write_file(const char *path, const char *data, size_t len);
/* mkdir -p for the parent directories of path. */
int tc_mkdirs_for(const char *path);
int tc_is_dir(const char *path);
int tc_file_exists(const char *path);

/* Fill buf with random bytes from /dev/urandom. 0 on success. */
int tc_random(void *buf, size_t n);

/* Directory of the running executable (from argv[0]); "" if unknown. */
void tc_set_argv0(const char *argv0);
const char *tc_exe_dir(void);

#endif
