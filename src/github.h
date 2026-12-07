/* github.h - tinycode --github: work on the repository's GitHub issues unattended */
#ifndef TC_GITHUB_H
#define TC_GITHUB_H

#include "config.h"

/* Watch the issues and pull requests of the repository in the current directory and work
   on them (see github.c). once: look one time, do what there is, and return. */
int github_run(config_t *cfg, int once);

#endif
