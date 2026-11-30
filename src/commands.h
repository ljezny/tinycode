/* commands.h - slash commands */
#ifndef TC_COMMANDS_H
#define TC_COMMANDS_H

#include "agent.h"

#define CMD_OK     0
#define CMD_EXIT   1
#define CMD_ERROR  2

/* Run a line starting with '/'. */
int command_run(agent_t *a, const char *line);
/* Fetch model names for the active profile into out (one per line). */
int command_list_models(agent_t *a, buf_t *out, char *err, unsigned long errlen);

#endif
