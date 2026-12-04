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

#endif
