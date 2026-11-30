/* perm.c - permission prompts for side-effecting tools */
#include "perm.h"
#include "ui.h"
#include "compat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void perm_init(perm_t *p, int auto_mode, int interactive, perm_readline_fn rl)
{
    memset(p, 0, sizeof *p);
    p->auto_mode = auto_mode;
    p->interactive = interactive;
    p->readline = rl;
}

static void show_lines(const char *prefix, const char *color, const char *s, int max)
{
    int n = 0;
    while (*s && n < max) {
        const char *nl = strchr(s, '\n');
        int len = nl ? (int)(nl - s) : (int)strlen(s);
        if (len > 150) len = 150;
        printf("    %s%s%.*s%s\n", color, prefix, len, s, c_reset());
        n++;
        if (!nl) return;
        s = nl + 1;
    }
    if (*s) printf("    %s...%s\n", c_dim(), c_reset());
}

static void show_details(const char *tool, const json_value *in)
{
    if (strcmp(tool, "bash") == 0) {
        show_lines("$ ", c_yellow(), json_get_str(in, "command", ""), 10);
    } else if (strcmp(tool, "write_file") == 0) {
        printf("    %swrite %s%s\n", c_yellow(), json_get_str(in, "path", "?"), c_reset());
        show_lines("+ ", c_green(), json_get_str(in, "content", ""), 8);
    } else if (strcmp(tool, "edit_file") == 0) {
        printf("    %sedit %s%s\n", c_yellow(), json_get_str(in, "path", "?"), c_reset());
        show_lines("- ", c_red(), json_get_str(in, "old_string", ""), 8);
        show_lines("+ ", c_green(), json_get_str(in, "new_string", ""), 8);
    }
}

int perm_check(perm_t *p, const char *tool, int readonly, const json_value *input,
               char *reason, unsigned long reason_len)
{
    int i;
    if (readonly || p->auto_mode) return 1;
    for (i = 0; i < p->nalways; i++)
        if (strcmp(p->always[i], tool) == 0) return 1;
    if (!p->interactive || !p->readline) {
        snprintf(reason, reason_len,
                 "Permission denied: '%s' needs approval but tinycode is running "
                 "non-interactively (use --mode auto to allow).", tool);
        return 0;
    }
    show_details(tool, input);
    for (;;) {
        char *ans = p->readline("  Allow? [y]es / [n]o / [a]lways for this tool: ");
        char c;
        if (!ans) {
            snprintf(reason, reason_len, "The user denied permission for %s.", tool);
            return 0;
        }
        c = ans[0];
        free(ans);
        if (c == 'y' || c == 'Y') return 1;
        if (c == 'a' || c == 'A') {
            if (p->nalways < 16) tc_strlcpy(p->always[p->nalways++], tool, 32);
            return 1;
        }
        if (c == 'n' || c == 'N') {
            snprintf(reason, reason_len,
                     "The user denied permission for this %s call. Ask the user how to "
                     "proceed instead of retrying.", tool);
            return 0;
        }
    }
}
