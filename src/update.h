/* update.h - "is there a newer tinycode on GitHub?" check and self-update */
#ifndef TC_UPDATE_H
#define TC_UPDATE_H

#define TC_REPO        "ljezny/tinycode"
#define TC_BRANCH      "main"
#define TC_INSTALL_URL "https://raw.githubusercontent.com/" TC_REPO "/" TC_BRANCH "/install.sh"

/* Git commit this binary was built from ("" when unknown). */
const char *update_commit(void);

/* At most once a day: ask GitHub whether main has commits this build lacks and
   print a one-line notice if so. Quiet on any error; never blocks for long. */
void update_notify(void);

/* tinycode --update: git pull + make for a source checkout, otherwise rerun
   the installer into the directory of the running binary. Returns exit code. */
int update_run(void);

#endif
