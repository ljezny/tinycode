/* taskplan.h - structured, step-by-step plans kept and enforced by tinycode */
#ifndef TC_TASKPLAN_H
#define TC_TASKPLAN_H

#include "buf.h"
#include "json.h"

enum { STEP_PENDING, STEP_ACTIVE, STEP_DONE, STEP_SKIPPED, STEP_BLOCKED };

#define TPLAN_MAX_STEPS 60

#define TPLAN_MAX_PHASES 16

typedef struct {
    char key[32];        /* e.g. "environment" */
    char title[96];      /* e.g. "Environment check" */
    char desc[400];
    int optional;        /* "- key?: ..." in the template */
} phase_t;

typedef struct {
    int id;
    char phase[32];
    char *title;
    char *detail;
    char *done_when;
    int status;
    char *note;      /* evidence (done) or reason (skipped/blocked) */
} step_t;

typedef struct {
    char *title;
    char *task;            /* the user's original request */
    char path_json[1024];
    char path_md[1024];
    step_t steps[TPLAN_MAX_STEPS];
    int n;
    phase_t phases[TPLAN_MAX_PHASES];
    int nphases;
    int next_id;
} tplan_t;

tplan_t *tplan_new(void);
void tplan_free(tplan_t *tp);

/* Fill from a create_plan tool input {title, steps:[{phase,title,detail,done_when}]}.
   With phases (from the template) every step needs a known phase, phases must be in
   order and every required phase needs at least one step.
   Returns 0, or -1 with a model-readable message in err. */
int tplan_from_input(tplan_t *tp, const json_value *in, const phase_t *phases, int nphases,
                     char *err, size_t errlen);
/* Parse "## Phases" list ("- key: Title - description", "- key?: ..." optional). */
int tplan_parse_phases(const char *tmpl, phase_t *out, int max);

json_value *tplan_to_json(const tplan_t *tp);
tplan_t *tplan_from_json(const json_value *j, char *err, size_t errlen);
/* Write path_json and path_md. 0 on success. */
int tplan_save(const tplan_t *tp);
tplan_t *tplan_load(const char *json_path, char *err, size_t errlen);
/* Most recently modified plans/<x>.json in dir, or "" */
int tplan_latest(const char *dir, char *out, size_t outlen);

step_t *tplan_step(tplan_t *tp, int id);
/* Step in progress, else first pending, else NULL. */
step_t *tplan_current(tplan_t *tp);
int tplan_done_count(const tplan_t *tp);   /* done + skipped */
int tplan_is_open(const tplan_t *tp);      /* pending or active steps left */
step_t *tplan_blocked(tplan_t *tp);
const char *tplan_status_name(int st);
int tplan_status_parse(const char *s);

/* Model operations; return 0 or -1 with a message for the model in err. */
int tplan_update(tplan_t *tp, int id, const char *status, const char *note,
                 char *err, size_t errlen);
int tplan_add(tplan_t *tp, int after, const char *title, const char *detail,
              const char *done_when, char *err, size_t errlen);
int tplan_edit(tplan_t *tp, int id, const char *title, const char *detail,
               const char *done_when, char *err, size_t errlen);

void tplan_render_md(const tplan_t *tp, buf_t *out);
/* Checklist for the terminal; detailed adds detail/done_when/notes. */
void tplan_render_term(const tplan_t *tp, buf_t *out, int detailed);
/* Section for the system prompt: compact list + full current step. */
void tplan_render_prompt(tplan_t *tp, buf_t *out);

/* Plan skeleton template: .tinycode/plan-template.md, ~/.tinycode/plan-template.md,
   or the built-in default. Returns malloc'd text; *src names the source. */
char *tplan_template(const char **src);
const char *tplan_default_template(void);

#endif
