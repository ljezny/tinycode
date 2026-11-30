/* skills.h - user/project skills: <dir>/<name>/SKILL.md with a name/description header */
#ifndef TC_SKILLS_H
#define TC_SKILLS_H

#include "buf.h"
#include "json.h"

#define TC_MAX_SKILLS 64

typedef struct {
    char name[64];
    char description[512];
    char dir[1024];      /* skill directory */
    char file[1100];     /* path of SKILL.md */
    int project;         /* from ./.tinycode/skills (overrides user skills) */
} skill_t;

/* Rescan ~/.tinycode/skills and ./.tinycode/skills. Returns number of skills. */
int skills_reload(void);
/* Scan one directory, adding skills (later calls override same names). */
int skills_scan_dir(const char *dir, int project);
void skills_clear(void);
int skills_count(void);
const skill_t *skills_at(int i);
const skill_t *skills_find(const char *name);
/* Parse header fields from SKILL.md text; returns pointer to the body. */
const char *skills_parse(const char *text, char *name, size_t nlen, char *desc, size_t dlen);
/* Full instructions (body without header) + directory note. Caller frees. */
char *skills_body(const skill_t *s);
/* Tool implementation: {"name": "..."} */
int tool_skill(const json_value *in, buf_t *out);

#endif
