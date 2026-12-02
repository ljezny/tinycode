/* perm.h - permission prompts for side-effecting tools */
#ifndef TC_PERM_H
#define TC_PERM_H

#include "json.h"

/* Line reader used for prompts; returns malloc'd line or NULL on EOF. */
typedef char *(*perm_readline_fn)(const char *prompt);

typedef struct {
    int auto_mode;           /* allow everything */
    int interactive;         /* can ask the user */
    char always[16][32];     /* tools allowed for the rest of the session */
    int nalways;
    perm_readline_fn readline;
    int trusted;             /* workspace mode: free hand inside root */
    int no_ask;              /* workspace mode: refuse what is outside without asking */
    char root[1024];         /* workspace root (real path) */
} perm_t;

/* Workspace mode: writes, edits and commands inside root need no approval; anything
   outside (or risky: sudo, git push, ssh, | sh ...) is still asked. Also points
   TMPDIR to root/.tinycode/tmp. */
void perm_set_workspace(perm_t *p, const char *root, int on);
/* Is path (relative to the current directory, ~ allowed) inside root? */
int perm_path_inside(const char *root, const char *path);
/* Can this shell command run without asking in workspace mode? 0 + reason if not. */
int perm_bash_inside(const char *root, const char *cmd, char *why, unsigned long whylen);
/* ~/.tinycode/trusted: folders the user allowed permanently. */
int perm_is_trusted_dir(const char *dir);
int perm_trust_dir(const char *dir, int add);

void perm_init(perm_t *p, int auto_mode, int interactive, perm_readline_fn rl);
/* 1 = allowed, 0 = denied. reason gets a message when denied. */
int perm_check(perm_t *p, const char *tool, int readonly, const json_value *input,
               char *reason, unsigned long reason_len);

#endif
