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
} perm_t;

void perm_init(perm_t *p, int auto_mode, int interactive, perm_readline_fn rl);
/* 1 = allowed, 0 = denied. reason gets a message when denied. */
int perm_check(perm_t *p, const char *tool, int readonly, const json_value *input,
               char *reason, unsigned long reason_len);

#endif
