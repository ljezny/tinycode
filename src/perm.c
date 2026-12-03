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

/* quotes: a quote also bounds the word, as in sh -c "rm x" */
static int has_word(const char *cmd, const char *w, int quotes)
{
    size_t n = strlen(w);
    const char *p = cmd;
    while ((p = strstr(p, w)) != NULL) {
        int before = p == cmd || strchr(" \t;|&(`\n", p[-1]) != NULL;
        int after = !p[n] || strchr(" \t;|&)`\n", p[n]) != NULL;
        if (quotes && p != cmd && (p[-1] == '"' || p[-1] == '\'')) before = 1;
        if (quotes && (p[n] == '"' || p[n] == '\'')) after = 1;
        if (before && after) return 1;
        p += n;
    }
    return 0;
}

/* ---- program text inside a command that is not shell words ---- */

/* a word that runs its input or arguments as shell commands */
static int is_shell_word(const char *w)
{
    static const char *const SH[] = {"sh", "bash", "zsh", "dash", "ksh", "fish", "csh", "tcsh",
        "eval", "source", ".", "xargs", NULL};
    const char *b = strrchr(w, '/');
    int i;
    b = b ? b + 1 : w;
    for (i = 0; SH[i]; i++)
        if (!strcmp(b, SH[i])) return 1;
    return 0;
}

/* the letter of the "inline code" option of a known interpreter, or 0 */
static int interp_flag(const char *w)
{
    const char *b = strrchr(w, '/');
    b = b ? b + 1 : w;
    if (!strncmp(b, "python", 6)) {
        for (b += 6; *b; b++)
            if (!strchr("0123456789.", *b)) return 0;
        return 'c';
    }
    if (!strcmp(b, "node") || !strcmp(b, "nodejs") || !strcmp(b, "perl") || !strcmp(b, "ruby"))
        return 'e';
    return 0;
}

/* words that may stand in front of the command name: VAR=value and keywords */
static int is_prefix_word(const char *w)
{
    static const char *const KW[] = {"then", "do", "else", "elif", "if", "while", "until", "!",
        "{", "time", NULL};
    int i;
    for (i = 0; KW[i]; i++)
        if (!strcmp(w, KW[i])) return 1;
    if (w[0] != '_' && !(w[0] >= 'a' && w[0] <= 'z') && !(w[0] >= 'A' && w[0] <= 'Z')) return 0;
    for (i = 1; w[i] && w[i] != '='; i++)
        if (w[i] != '_' && !(w[i] >= 'a' && w[i] <= 'z') && !(w[i] >= 'A' && w[i] <= 'Z') &&
            !(w[i] >= '0' && w[i] <= '9')) return 0;
    return w[i] == '=';
}

/* Copy of cmd for the path scan: heredoc bodies and the inline code of python -c, node -e,
   perl -e and ruby -e are blanked, because they are program text, not shell words. Strict on
   purpose: nothing is blanked when a shell (sh, bash, eval, xargs ...) appears anywhere in
   the command, a body or code with $( ) or backticks stays, and the lexer stops at shell
   syntax it does not follow (${ }, $' ', (( )), backticks, $( ) inside double quotes) -
   everything from there on is scanned as before. NULL when out of memory. */
static char *bash_scan_copy(const char *cmd)
{
    static const char BRK[] = " \t\n;|&()<>";
    struct { size_t a, b; } rg[16];
    struct { char d[64]; size_t n; int strip, quoted; } hd[8];
    char w[256];
    size_t len = strlen(cmd), i = 0, j, wn = 0, ws = 0;
    int nrg = 0, nhd = 0, k;
    int inword = 0, cmdpos = 1, flag = 0, want = 0, redir = 0, shell = 0, giveup = 0;
    char *out = malloc(len + 1);
    if (!out) return NULL;
    memcpy(out, cmd, len + 1);
    while (!giveup) {
        char c = cmd[i];
        if (!c || strchr(BRK, c)) {
            if (inword) { /* a word ends here */
                w[wn] = 0;
                inword = 0;
                if (want) { /* the code after python -c / node -e */
                    if (nrg < 16) {
                        rg[nrg].a = ws;
                        rg[nrg++].b = i;
                    }
                    want = flag = 0;
                } else {
                    if (is_shell_word(w)) shell = 1;
                    if (redir) redir = 0; /* redirect target: a plain path */
                    else if (cmdpos) {
                        if (!is_prefix_word(w)) {
                            flag = interp_flag(w);
                            cmdpos = 0;
                        }
                    } else if (flag) {
                        if (w[0] == '-' && w[1] == flag && !w[2]) want = 1;
                        else if (w[0] != '-') flag = 0; /* a script: the rest are its args */
                    }
                }
            }
            if (!c) break;
            if (c == '<' && cmd[i + 1] == '<' && cmd[i + 2] != '<') { /* heredoc */
                if (nhd >= 8) { giveup = 1; break; }
                hd[nhd].n = 0;
                hd[nhd].strip = hd[nhd].quoted = 0;
                j = i + 2;
                if (cmd[j] == '-') {
                    hd[nhd].strip = 1;
                    j++;
                }
                while (cmd[j] == ' ' || cmd[j] == '\t') j++;
                while (cmd[j] && !strchr(BRK, cmd[j]) && !giveup) {
                    char q = 0;
                    if (cmd[j] == '\'' || cmd[j] == '"') q = cmd[j++];
                    else if (cmd[j] == '\\') j++;
                    else if (cmd[j] == '$' || cmd[j] == '`') giveup = 1;
                    if (q || cmd[j - 1] == '\\') hd[nhd].quoted = 1;
                    do { /* one character, or all up to the closing quote */
                        if (q && cmd[j] == q) break;
                        if (!cmd[j] || hd[nhd].n >= sizeof hd[nhd].d - 1) {
                            giveup = 1;
                            break;
                        }
                        hd[nhd].d[hd[nhd].n++] = cmd[j++];
                    } while (q);
                    if (q && !giveup) j++;
                }
                if (giveup || !hd[nhd].n) { giveup = 1; break; }
                nhd++;
                flag = want = 0;
                i = j;
                continue;
            }
            if (c == '<' || c == '>') { /* redirect: the next word is its target */
                i++;
                while (cmd[i] == '<' || cmd[i] == '>' || cmd[i] == '&' || cmd[i] == '|') i++;
                redir = 1;
                flag = want = 0;
                continue;
            }
            if (c == '(' && cmd[i + 1] == '(') { giveup = 1; break; }
            if (c == '\n' && nhd) { /* the heredoc bodies start on the next line */
                size_t pos = i + 1;
                for (k = 0; k < nhd; k++) {
                    size_t ls = pos, le = pos;
                    int found = 0, sub = 0;
                    for (;;) {
                        const char *t = cmd + ls;
                        le = ls;
                        while (cmd[le] && cmd[le] != '\n') le++;
                        if (hd[k].strip)
                            while (*t == '\t') t++;
                        if ((size_t)(cmd + le - t) == hd[k].n && !memcmp(t, hd[k].d, hd[k].n)) {
                            found = 1;
                            break;
                        }
                        if (!cmd[le]) break;
                        ls = le + 1;
                    }
                    if (!found) { giveup = 1; break; } /* no terminator: scan it all */
                    if (!hd[k].quoted) /* the shell expands $( ) and ` ` in the body */
                        for (j = pos; j < ls; j++)
                            if (cmd[j] == '`' || (cmd[j] == '$' && cmd[j + 1] == '(')) sub = 1;
                    if (!sub && nrg < 16) {
                        rg[nrg].a = pos;
                        rg[nrg++].b = ls;
                    }
                    pos = cmd[le] ? le + 1 : le;
                }
                if (giveup) break;
                nhd = 0;
                i = pos;
                cmdpos = 1;
                flag = want = redir = 0;
                continue;
            }
            if (c != ' ' && c != '\t') {
                cmdpos = 1;
                flag = want = redir = 0;
            }
            i++;
            continue;
        }
        if (c == '#' && !inword) { /* comment */
            while (cmd[i] && cmd[i] != '\n') i++;
            continue;
        }
        if (c == '`' || (c == '$' && (cmd[i + 1] == '\'' || cmd[i + 1] == '{'))) {
            giveup = 1;
            break;
        }
        if (!inword) {
            inword = 1;
            ws = i;
            wn = 0;
        }
        if (c == '\\') {
            if (cmd[i + 1] && wn < sizeof w - 1) w[wn++] = cmd[i + 1];
            i += cmd[i + 1] ? 2 : 1;
        } else if (c == '\'') {
            for (j = i + 1; cmd[j] && cmd[j] != '\''; j++)
                if (wn < sizeof w - 1) w[wn++] = cmd[j];
            if (!cmd[j]) giveup = 1;
            i = j + 1;
        } else if (c == '"') {
            for (j = i + 1; cmd[j] && cmd[j] != '"' && !giveup; j++) {
                if (cmd[j] == '\\' && cmd[j + 1]) j++;
                else if (cmd[j] == '`' || (cmd[j] == '$' && strchr("({'", cmd[j + 1])))
                    giveup = 1;
                if (wn < sizeof w - 1) w[wn++] = cmd[j];
            }
            if (!cmd[j]) giveup = 1;
            i = j + 1;
        } else {
            if (wn < sizeof w - 1) w[wn++] = c;
            i++;
        }
    }
    if (giveup) { /* the rest was not followed: a shell anywhere in it counts */
        const char *p = cmd + (inword ? ws : i < len ? i : len);
        static const char DELIM[] = " \t\n;|&()<>`\"'/$={}\\";
        while (*p) {
            wn = 0;
            while (*p && strchr(DELIM, *p)) p++;
            while (*p && !strchr(DELIM, *p)) {
                if (wn < sizeof w - 1) w[wn++] = *p;
                p++;
            }
            w[wn] = 0;
            if (wn && is_shell_word(w)) shell = 1;
        }
    }
    if (!shell)
        for (k = 0; k < nrg; k++)
            for (j = rg[k].a; j < rg[k].b; j++)
                if (out[j] != '\n') out[j] = ' ';
    return out;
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
    char *scan;
    const char *p;
    int i, writes = 0;
    for (i = 0; RISKY[i]; i++)
        if (has_word(cmd, RISKY[i], 0)) {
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
        if (has_word(cmd, WRITERS[i], 1)) writes = 1;
    /* every path-like token must stay inside the workspace (system dirs may be read);
       heredoc bodies and inline interpreter code are not shell words */
    scan = bash_scan_copy(cmd);
    p = scan ? scan : cmd;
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
                    free(scan);
                    return 0;
                }
            }
        }
    }
    free(scan);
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
