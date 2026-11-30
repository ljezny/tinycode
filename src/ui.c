/* ui.c - terminal output helpers */
#include "ui.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static int use_color = 0;
static int print_mode = 0;
static int show_think = 1;
/* Column state per stream: 1 = at start of line. */
static int out_bol = 1, log_bol = 1;
static int in_thinking = 0;

void ui_init(int color, int pmode, int show_thinking)
{
    use_color = color;
    print_mode = pmode;
    show_think = show_thinking;
}

int ui_color(void) { return use_color; }

#define COL(name, code) \
    const char *name(void) { return use_color ? code : ""; }
COL(c_reset, "\033[0m")
COL(c_dim, "\033[2m")
COL(c_bold, "\033[1m")
COL(c_red, "\033[31m")
COL(c_green, "\033[32m")
COL(c_yellow, "\033[33m")
COL(c_cyan, "\033[36m")
COL(c_magenta, "\033[35m")

static FILE *logf_(void) { return print_mode ? stderr : stdout; }

static void track(FILE *f, const char *s, size_t n)
{
    if (!n) return;
    if (f == stdout) {
        out_bol = s[n - 1] == '\n';
        if (!print_mode) log_bol = out_bol;
    } else {
        log_bol = s[n - 1] == '\n';
    }
}

void ui_newline(void)
{
    if (!out_bol) {
        fputc('\n', stdout);
        out_bol = 1;
        if (!print_mode) log_bol = 1;
    }
    if (print_mode && !log_bol) {
        fputc('\n', stderr);
        log_bol = 1;
    }
    fflush(stdout);
}

static void end_thinking(void)
{
    if (in_thinking) {
        FILE *f = logf_();
        fputs(c_reset(), f);
        if (f == stdout ? !out_bol : !log_bol) fputc('\n', f);
        if (f == stdout) out_bol = 1;
        log_bol = 1;
        in_thinking = 0;
        fflush(f);
    }
}

void ui_text(const char *s, size_t n)
{
    end_thinking();
    fwrite(s, 1, n, stdout);
    track(stdout, s, n);
    fflush(stdout);
}

void ui_thinking(const char *s, size_t n)
{
    FILE *f = logf_();
    if (!show_think || n == 0) return;
    if (!in_thinking) {
        ui_newline();
        fputs(c_dim(), f);
        fputs("thinking: ", f);
        in_thinking = 1;
    }
    fwrite(s, 1, n, f);
    track(f, s, n);
    fflush(f);
}

void ui_end_response(void)
{
    end_thinking();
    ui_newline();
}

static void vlog(FILE *f, const char *pre, const char *fmt, va_list ap) TC_PRINTF(3, 0);

static void vlog(FILE *f, const char *pre, const char *fmt, va_list ap)
{
    char tmp[4096];
    end_thinking();
    ui_newline();
    vsnprintf(tmp, sizeof tmp, fmt, ap);
    fputs(pre, f);
    fputs(tmp, f);
    fputs(c_reset(), f);
    fputc('\n', f);
    fflush(f);
}

void ui_info(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vlog(logf_(), c_dim(), fmt, ap);
    va_end(ap);
}

void ui_error(const char *fmt, ...)
{
    va_list ap;
    char pre[32];
    snprintf(pre, sizeof pre, "%serror: ", c_red());
    va_start(ap, fmt);
    vlog(stderr, pre, fmt, ap);
    va_end(ap);
}

void ui_tool_call(const char *summary)
{
    FILE *f = logf_();
    end_thinking();
    ui_newline();
    fprintf(f, "%s* %s%s%s\n", c_cyan(), c_bold(), summary, c_reset());
    fflush(f);
}

void ui_tool_result(const char *text, int is_error)
{
    FILE *f = logf_();
    const char *s = text;
    int lines = 0, total = 0;
    const char *p;
    for (p = text; *p; p++)
        if (*p == '\n') total++;
    if (*text && text[strlen(text) - 1] != '\n') total++;
    while (*s && lines < 6) {
        const char *nl = strchr(s, '\n');
        size_t n = nl ? (size_t)(nl - s) : strlen(s);
        if (n > 160) n = 160;
        fprintf(f, "  %s%s%.*s%s\n", is_error ? c_red() : c_dim(), lines ? "  " : "- ",
                (int)n, s, c_reset());
        lines++;
        if (!nl) break;
        s = nl + 1;
    }
    if (total > lines)
        fprintf(f, "  %s  ... +%d lines%s\n", c_dim(), total - lines, c_reset());
    fflush(f);
}
