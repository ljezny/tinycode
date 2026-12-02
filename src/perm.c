/* perm.c - permission prompts for side-effecting tools */
#include "perm.h"
#include "ui.h"
#include "compat.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef PATH_MAX
#define PATH_MAX 1024
#endif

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
    } else if (strcmp(tool, "remember") == 0) {
        printf("    %sremember in TINYCODE.md%s\n", c_yellow(), c_reset());
        show_lines("+ ", c_green(), json_get_str(in, "note", ""), 8);
    } else if (strcmp(tool, "write_file") == 0) {
        printf("    %swrite %s%s\n", c_yellow(), json_get_str(in, "path", "?"), c_reset());
        show_lines("+ ", c_green(), json_get_str(in, "content", ""), 8);
    } else if (strcmp(tool, "edit_file") == 0) {
        printf("    %sedit %s%s\n", c_yellow(), json_get_str(in, "path", "?"), c_reset());
        show_lines("- ", c_red(), json_get_str(in, "old_string", ""), 8);
        show_lines("+ ", c_green(), json_get_str(in, "new_string", ""), 8);
    }
}


/* ---------------- workspace mode ---------------- */

/* Absolute, normalized path; symlinks of the longest existing prefix resolved. */
static void norm_path(const char *path, char *out, size_t outlen)
{
    char tmp[4096], cwd[PATH_MAX], real[PATH_MAX];
    const char *home = getenv("HOME");
    char *parts[512];
    int np = 0, i;
    char *s, *save;
    size_t n;
    if (path[0] == '~' && (path[1] == '/' || !path[1]) && home)
        snprintf(tmp, sizeof tmp, "%s%s", home, path + 1);
    else if (path[0] == '/')
        snprintf(tmp, sizeof tmp, "%s", path);
    else {
        if (!getcwd(cwd, sizeof cwd)) tc_strlcpy(cwd, ".", sizeof cwd);
        snprintf(tmp, sizeof tmp, "%s/%s", cwd, path);
    }
    for (s = strtok_r(tmp, "/", &save); s && np < 512; s = strtok_r(NULL, "/", &save)) {
        if (!strcmp(s, ".")) continue;
        if (!strcmp(s, "..")) {
            if (np) np--;
            continue;
        }
        parts[np++] = s;
    }
    out[0] = 0;
    n = 0;
    for (i = 0; i < np; i++) n += (size_t)snprintf(out + n, n < outlen ? outlen - n : 0, "/%s", parts[i]);
    if (!np) tc_strlcpy(out, "/", outlen);
    /* resolve symlinks of the longest existing prefix */
    {
        char pre[4096];
        size_t len = strlen(out);
        tc_strlcpy(pre, out, sizeof pre);
        while (len > 0) {
            if (realpath(pre, real)) {
                char res[4096];
                snprintf(res, sizeof res, "%s%s", real, out + len);
                tc_strlcpy(out, res, outlen);
                return;
            }
            while (len > 0 && pre[len - 1] != '/') len--;
            if (len > 0) len--;
            pre[len] = 0;
        }
    }
}

int perm_path_inside(const char *root, const char *path)
{
    char np[4096];
    size_t n = strlen(root);
    if (!root[0] || !path || !*path) return 0;
    norm_path(path, np, sizeof np);
    return strncmp(np, root, n) == 0 && (np[n] == '/' || np[n] == 0);
}

static int has_word(const char *cmd, const char *w)
{
    size_t n = strlen(w);
    const char *p = cmd;
    while ((p = strstr(p, w)) != NULL) {
        int before = p == cmd || strchr(" \t;|&(`\n", p[-1]) != NULL;
        int after = !p[n] || strchr(" \t;|&)`\n", p[n]) != NULL;
        if (before && after) return 1;
        p += n;
    }
    return 0;
}

int perm_bash_inside(const char *root, const char *cmd, char *why, unsigned long whylen)
{
    static const char *const RISKY[] = {"sudo", "su", "git push", "ssh", "scp", "sftp",
        "shutdown", "reboot", "halt", "mkfs", "diskutil", "launchctl", "crontab", "osascript",
        "brew install", "brew uninstall", "brew upgrade", "npm install -g", "npm i -g",
        "gem install", "defaults write", "killall", "chown", NULL};
    static const char *const PIPE_SH[] = {"| sh", "|sh", "| bash", "|bash", "| zsh", NULL};
    static const char *const READ_OK[] = {"/usr/", "/bin/", "/sbin/", "/opt/", "/Library/",
        "/System/", "/Applications/", "/Developer/", "/etc/", "/private/etc/", "/dev/null",
        "/dev/stdout", "/dev/stderr", "/dev/stdin", "/dev/zero", "/dev/urandom", "/dev/tty",
        NULL};
    static const char *const WRITERS[] = {"rm", "mv", "cp", "ln", "mkdir", "rmdir", "touch",
        "chmod", "install", "tee", "rsync", "dd", "truncate", "unzip", "patch", "sed -i",
        "git clone", "make install", NULL};
    char tok[4096];
    const char *p = cmd;
    int i, writes = 0;
    for (i = 0; RISKY[i]; i++)
        if (has_word(cmd, RISKY[i])) {
            snprintf(why, whylen, "'%s' is outside the workspace rules", RISKY[i]);
            return 0;
        }
    for (i = 0; PIPE_SH[i]; i++)
        if (strstr(cmd, PIPE_SH[i])) {
            snprintf(why, whylen, "piping into a shell");
            return 0;
        }
    if (strstr(cmd, "$HOME") || strstr(cmd, "${HOME}")) {
        snprintf(why, whylen, "uses $HOME (outside the workspace)");
        return 0;
    }
    for (i = 0; WRITERS[i]; i++)
        if (has_word(cmd, WRITERS[i])) writes = 1;
    /* every path-like token must stay inside the workspace (system dirs may be read) */
    while (*p) {
        size_t n = 0;
        int redirect = 0;
        while (*p && strchr(" \t\n;|&()<`\"'=", *p)) p++;
        if (*p == '>') {
            redirect = 1;
            while (*p == '>' || *p == '&' || *p == ' ' || *p == '|') p++;
        }
        while (*p && !strchr(" \t\n;|&()<>`\"'", *p) && n < sizeof tok - 1) tok[n++] = *p++;
        tok[n] = 0;
        if (!n) {
            if (*p == '>') continue;
            if (*p) p++;
            continue;
        }
        {
            const char *t = tok;
            const char *eq = strchr(tok, '=');
            if (t[0] == '-' && eq) t = eq + 1; /* --prefix=/x */
            if (t[0] == '/' || t[0] == '~' || strstr(t, "..")) {
                int ok = perm_path_inside(root, t), j;
                if (!ok && !redirect && !writes)
                    for (j = 0; READ_OK[j]; j++)
                        if (!strncmp(t, READ_OK[j], strlen(READ_OK[j])) ||
                            !strcmp(t, READ_OK[j])) ok = 1;
                if (!ok && redirect && !strncmp(t, "/dev/", 5)) ok = 1;
                if (!ok) {
                    snprintf(why, whylen, "touches %s outside the workspace", t);
                    return 0;
                }
            }
        }
    }
    return 1;
}

void perm_set_workspace(perm_t *p, const char *root, int on)
{
    char real[PATH_MAX];
    p->trusted = 0;
    p->root[0] = 0;
    if (!on || !root) return;
    if (!realpath(root, real)) return;
    tc_strlcpy(p->root, real, sizeof p->root);
    p->trusted = 1;
    {
        /* temporary files stay inside the workspace */
        char tmp[1200];
        snprintf(tmp, sizeof tmp, "%s/.tinycode/tmp/x", p->root);
        tc_mkdirs_for(tmp);
        tmp[strlen(tmp) - 2] = 0;
        setenv("TMPDIR", tmp, 1);
        setenv("TMP", tmp, 1);
        setenv("TEMP", tmp, 1);
    }
}

static void trusted_file(char *out, size_t n)
{
    const char *home = getenv("HOME");
    snprintf(out, n, "%s/.tinycode/trusted", home ? home : ".");
}

int perm_is_trusted_dir(const char *dir)
{
    char f[1100], real[PATH_MAX];
    char *t, *s;
    size_t len;
    int found = 0;
    if (!realpath(dir, real)) return 0;
    trusted_file(f, sizeof f);
    t = tc_read_file(f, &len);
    if (!t) return 0;
    for (s = strtok(t, "\n"); s; s = strtok(NULL, "\n"))
        if (!strcmp(s, real)) found = 1;
    free(t);
    return found;
}

int perm_trust_dir(const char *dir, int add)
{
    char f[1100], real[PATH_MAX];
    char *t, *s;
    size_t len;
    buf_t b;
    int rc;
    if (!realpath(dir, real)) return -1;
    trusted_file(f, sizeof f);
    t = tc_read_file(f, &len);
    buf_init(&b);
    if (t)
        for (s = strtok(t, "\n"); s; s = strtok(NULL, "\n"))
            if (strcmp(s, real) != 0) buf_printf(&b, "%s\n", s);
    free(t);
    if (add) buf_printf(&b, "%s\n", real);
    tc_mkdirs_for(f);
    rc = tc_write_file(f, b.p ? b.p : "", b.len);
    buf_free(&b);
    return rc;
}

int perm_check(perm_t *p, const char *tool, int readonly, const json_value *input,
               char *reason, unsigned long reason_len)
{
    int i;
    char why[600] = "";
    if (readonly || p->auto_mode) return 1;
    if (p->trusted) {
        const char *path = json_get_str(input, "path", NULL);
        if (!strcmp(tool, "bash")) {
            if (perm_bash_inside(p->root, json_get_str(input, "command", ""), why, sizeof why))
                return 1;
        } else if (!strcmp(tool, "remember")) {
            return 1; /* writes only TINYCODE.md of the working directory */
        } else if (path) {
            if (perm_path_inside(p->root, path)) return 1;
            snprintf(why, sizeof why, "%s is outside the workspace", path);
        }
    }
    for (i = 0; i < p->nalways; i++)
        if (strcmp(p->always[i], tool) == 0 && !why[0]) return 1;
    if (p->no_ask && p->trusted && why[0]) {
        snprintf(reason, reason_len,
                 "Not allowed: %s (%s). This run works only inside the workspace %s - find "
                 "another way that stays inside it.", tool, why, p->root);
        return 0;
    }
    if (!p->interactive || !p->readline) {
        if (why[0])
            snprintf(reason, reason_len,
                     "Permission denied: %s (%s) and tinycode cannot ask the user. Stay "
                     "inside the workspace %s.", tool, why, p->root);
        else
            snprintf(reason, reason_len,
                     "Permission denied: '%s' needs approval but tinycode is running "
                     "non-interactively (use --mode auto to allow).", tool);
        return 0;
    }
    if (why[0]) printf("    %s[outside the workspace: %s]%s\n", c_yellow(), why, c_reset());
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
