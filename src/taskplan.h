/* taskplan.h - structured, step-by-step plans kept and enforced by tinycode */
#ifndef TC_TASKPLAN_H
#define TC_TASKPLAN_H

#include "buf.h"
#include "json.h"

enum { STEP_PENDING, STEP_ACTIVE, STEP_DONE, STEP_SKIPPED, STEP_BLOCKED };
enum { REQ_PENDING, REQ_VERIFIED, REQ_FAILED, REQ_DEFERRED };

#define TPLAN_MAX_STEPS 120
#define TPLAN_MAX_REQS 40
#define TPLAN_MAX_STAGES 8
#define TPLAN_MAX_ITERS 16

#define TPLAN_MAX_PHASES 16
#define TPLAN_MAX_CMDS 6

typedef struct {
    char key[32];        /* e.g. "environment" */
    char title[96];      /* e.g. "Environment check" */
    char desc[800];
    int optional;        /* "- key?: ..." in the template */
    int review;          /* "(review)": accepted for old templates, no effect */
    int iterative;       /* "(iterative)": steps generated from create_plan iterations */
    int verify;          /* "(verify)": generated step checking every requirement */
    int run;             /* "(run)" stage: needs a successful command in the step */
    int readcode;        /* "(readcode)" stage: code review of the iteration's files */
    int runfail;         /* "(run-fail)": a command must FAIL in the phase (reproduction) */
    int repro;           /* "(repro)": the reproduction command must now pass */
    int autorun;         /* "(auto)" stage: tinycode runs the step's check command first and
                            calls the model only when it fails */
    int sources;         /* "(sources)" on a verify phase: evidence must cite a source */
    int selftest;        /* "(selftest)" stage: the product's self-test is extended in the
                            step and decides about it; its command is kept in the plan and
                            run by tinycode. On a phase (older plans): a generated step that
                            writes the self-test first */
    char doc[96];        /* "(doc analysis: A; B)": plans/<plan>.<doc>.md, or a path with
                            '/' relative to the working directory ({plan} = plan name) */
    char sections[200];  /* required "## " sections of that document, ';'-separated */
    char tools[64];      /* "(tools: read, write, bash, web)": tool groups offered while a
                            step of this phase/stage runs ("" = all) */
} phase_t;

typedef struct {
    char id[16];
    char *text;
    char *acceptance;
    int status;
    char *evidence;
    int manual;          /* only the user can judge it: tinycode asks them */
} req_t;

typedef struct {
    int id;
    char phase[32];
    char *title;
    char *detail;
    char *done_when;
    int status;
    char *note;      /* evidence (done) or reason (skipped/blocked) */
    char *log;       /* journal kept by tinycode: files touched, commands run */
    int iter;        /* iteration number (1..) for generated iteration steps */
    char stage[32];  /* iteration stage key (implement, build, test, review...) */
    char covers[128];/* requirement ids, "R1,R2" */
    char *check;     /* command tinycode runs to check the step (exit 0 = pass), or NULL */
    char *ask;       /* question the user answers after the step (manual check), or NULL */
    char base[48];   /* git commit of the work tree when the step started, or "" */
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
    char *notes;           /* free notes (older plans: plan_note entries) */
    char type[32];         /* plan type (feature, bugfix, research, refactor, task, custom) */
    char repro[200];       /* reproduction command (bugfix), as logged in the journal */
    char selftest[600];    /* command that runs the product's self-test: it prints one line
                              per requirement, "R1 PASS" or "R1 FAIL: why" */
    req_t reqs[TPLAN_MAX_REQS];
    int nreq;
    phase_t stages[TPLAN_MAX_STAGES];
    int nstages;
    char *iter_titles[TPLAN_MAX_ITERS];
    int niters;
    struct { char name[24]; char cmd[300]; } cmds[TPLAN_MAX_CMDS];
    int ncmds;             /* the project's agreed commands (build, test, run): the model
                              starts them by name with the tool "run" */
} tplan_t;

/* Agreed command of that name, or NULL. */
const char *tplan_cmd(const tplan_t *tp, const char *name);
/* Set it ("" removes); steps of the iteration stage of that name without a check get the
   command as their check. */
void tplan_cmd_set(tplan_t *tp, const char *name, const char *cmd);

tplan_t *tplan_new(void);
void tplan_free(tplan_t *tp);

/* Fill from a create_plan tool input {title, steps:[{phase,title,detail,done_when}]}.
   With phases (from the template) every step needs a known phase, phases must be in
   order and every required phase needs at least one step.
   Returns 0, or -1 with a model-readable message in err. */
int tplan_from_input(tplan_t *tp, const json_value *in, const phase_t *phases, int nphases,
                     char *err, size_t errlen);
/* Parse "## Phases" list ("- key: Title - description", "- key?: ..." optional,
   flags "(review)", "(iterative)", "(verify)"). */
int tplan_parse_phases(const char *tmpl, phase_t *out, int max);
/* Parse "## Iteration stages" list (flags "(run)", "(readcode)"). */
int tplan_parse_stages(const char *tmpl, phase_t *out, int max);
/* Iteration stages to use when expanding create_plan iterations (call before
   tplan_from_input). */
void tplan_set_stages(tplan_t *tp, const phase_t *stages, int n);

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

/* Step operations (used by the executor and /todo); return 0 or -1 with a message in err. */
int tplan_update(tplan_t *tp, int id, const char *status, const char *note,
                 char *err, size_t errlen);
int tplan_add(tplan_t *tp, int after, const char *title, const char *detail,
              const char *done_when, char *err, size_t errlen);
int tplan_edit(tplan_t *tp, int id, const char *title, const char *detail,
               const char *done_when, char *err, size_t errlen);

/* Replace all pending steps. 'in' is either an array of steps
   [{phase,title,detail,done_when}] or an object {steps, iterations}. */
int tplan_revise(tplan_t *tp, const json_value *in, char *err, size_t errlen);
/* Record the verification result of a requirement. */
int tplan_verify_req(tplan_t *tp, const char *id, const char *status, const char *evidence,
                     char *err, size_t errlen);
int tplan_reqs_verified(const tplan_t *tp); /* verified + deferred */

/* 1 when sh can parse cmd (`sh -n`). Models sometimes put a description of the check
   ("make passes (no warnings)") where the command belongs; such a check can never exit 0. */
int tplan_check_parses(const char *cmd);
/* Drop step checks that are not shell commands (plans saved by older versions); the text
   moves into done_when, so the model's own verdict covers it. Lists them in out (one line
   each); returns how many. */
int tplan_drop_bad_checks(tplan_t *tp, buf_t *out);

/* Self-test. The product checks itself: its self-test command prints "R1 PASS" or
   "R1 FAIL: why" for every requirement. tinycode reads those lines; the exit code of the
   command does not count. */
/* Is the step the generated "write the self-test" step? */
int tplan_is_selftest_step(const tplan_t *tp, const step_t *s);
/* What the output says about one requirement: 1 PASS, -1 FAIL, 0 no line. */
int tplan_selftest_req(const char *output, const char *id);
/* Requirements the self-test has to report (not manual, not deferred) that do not report
   PASS; covers = "R1,R2" limits it to those ids, NULL = all. Lists them in bad
   ("R3 (FAIL), R5 (no line)") when it is not NULL. 0 = every one of them passes. */
int tplan_selftest_eval(const tplan_t *tp, const char *output, const char *covers, buf_t *bad);
/* How many requirements the self-test has to report. */
int tplan_selftest_reqs(const tplan_t *tp);
/* The self-test decides about this step of an iteration (and is extended in it). */
int tplan_selftest_stage(const tplan_t *tp, const step_t *s);
/* Requirements of later iterations that report PASS already: ids to bad, returns how many. */
int tplan_selftest_early(const tplan_t *tp, const step_t *s, const char *output, buf_t *bad);

/* Phase (or iteration stage) definition of a step; NULL if unknown. */
const phase_t *tplan_step_phase(const tplan_t *tp, const step_t *s);
/* Remember the git state a fresh step starts from (nothing outside a git work tree). */
void tplan_mark_base(tplan_t *tp, int step_id);
/* A code review step whose changes git can show: the diff since the iteration (or the plan)
   started goes into the step's text and the files need not be read whole. */
int tplan_review_has_diff(const tplan_t *tp, const step_t *s);

/* Path of the document a phase writes ("" if none): plans/<plan>.<doc>.md */
void tplan_doc_path(const tplan_t *tp, const phase_t *ph, char *out, size_t outlen);

/* Journal: tinycode logs actions of the active step; the model adds notes. */
void tplan_log(tplan_t *tp, const char *entry);
void tplan_note(tplan_t *tp, const char *text);

void tplan_render_md(const tplan_t *tp, buf_t *out);
/* Checklist for the terminal; detailed adds detail/done_when/notes. */
void tplan_render_term(const tplan_t *tp, buf_t *out, int detailed);
/* Dynamic plan state (<plan>: list, journal, checkpoint, current step). It
 * changes on every step, so it is sent at the end of the latest message. */
/* Is the step the generated "verify every requirement" step? */
int tplan_is_verify_step(const tplan_t *tp, const step_t *s);
void tplan_render_status(tplan_t *tp, buf_t *out);
void tplan_render_status_stable(tplan_t *tp, buf_t *out); /* without what changes with every call */
/* Static execution rules (stable, part of the system prompt). */
void tplan_render_rules(buf_t *out);
/* status + rules (used by tests / one-shot rendering). */
void tplan_render_prompt(tplan_t *tp, buf_t *out);

/* Plan skeleton template of the feature type (see tplan_template_for). */
char *tplan_template(const char **src);
const char *tplan_default_template(void);

/* Plan types. Built-in: feature, bugfix, research, refactor, task; more from
   ~/.tinycode/plan-templates/<type>.md or .tinycode/plan-templates/<type>.md. */
/* Canonical type for a name or alias ("bug" -> "bugfix"); NULL if unknown. */
const char *tplan_type_name(const char *alias);
/* Template text for a type: project file, user file, (feature: legacy
   plan-template.md), built-in. Returns malloc'd text or NULL. */
char *tplan_template_for(const char *type, const char **src);
const char *tplan_builtin_template(const char *type);
/* "- type: description" lines of all available types. */
void tplan_types_catalogue(buf_t *out);

#endif
