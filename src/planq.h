/* planq.h - planning as a questionnaire: tinycode asks the model one narrow question at a
   time, each answered through a form, and assembles the plan itself */
#ifndef TC_PLANQ_H
#define TC_PLANQ_H

#include "agent.h"

/* Prepare a plan for the request (a->plan_type may name the kind of work already; with a
   plan of this planning round saved, the text is feedback on it). Asks the model, saves
   the plan and asks for approval. 0 ok (a->approved_reset set when the plan is to be
   run), LLM_EINTR interrupted, -1 error. */
int planq_run(agent_t *a, const char *text);

/* A step that ends a phase with a document: tinycode asks for the document section by
   section (each in a small context, with a few read-only lookups), writes the file and
   closes the step. 0 done, LLM_EINTR interrupted, -1 not done (the step then runs the
   ordinary way). */
int planq_doc_step(agent_t *a, step_t *s, const phase_t *ph);

/* End of the environment check: fix the commands the project is built, tested and
   started with (the plan's commands; later steps start them with the tool run).
   0 ok (also when none was agreed), LLM_EINTR interrupted. */
int planq_env_commands(agent_t *a, const step_t *s);

#endif
