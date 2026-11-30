/* ui.h - terminal output helpers (ANSI colors, streaming text) */
#ifndef TC_UI_H
#define TC_UI_H

#include <stddef.h>
#include "buf.h"

/* print_mode: assistant text -> stdout, everything else -> stderr */
void ui_init(int color, int print_mode, int show_thinking);
int ui_color(void);

const char *c_reset(void);
const char *c_dim(void);
const char *c_bold(void);
const char *c_red(void);
const char *c_green(void);
const char *c_yellow(void);
const char *c_cyan(void);
const char *c_magenta(void);

void ui_text(const char *s, size_t n);
void ui_thinking(const char *s, size_t n);
/* Ensure the next output starts on a fresh line. */
void ui_newline(void);
void ui_info(const char *fmt, ...) TC_PRINTF(1, 2);
void ui_error(const char *fmt, ...) TC_PRINTF(1, 2);
void ui_tool_call(const char *summary);
void ui_tool_result(const char *text, int is_error);
void ui_end_response(void);

#endif
