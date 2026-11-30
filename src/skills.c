/* skills.c - user/project skills */
#include "skills.h"
#include "compat.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static skill_t skills[TC_MAX_SKILLS];
static int nskills = 0;

void skills_clear(void) { nskills = 0; }
int skills_count(void) { return nskills; }
const skill_t *skills_at(int i) { return (i >= 0 && i < nskills) ? &skills[i] : NULL; }

const skill_t *skills_find(const char *name)
{
    int i;
    for (i = 0; i < nskills; i++)
        if (strcmp(skills[i].name, name) == 0) return &skills[i];
    return NULL;
}

static void copy_value(char *dst, size_t dlen, const char *s, size_t n)
{
    while (n && (*s == ' ' || *s == '\t')) { s++; n--; }
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r')) n--;
    if (n >= 2 && ((s[0] == '"' && s[n - 1] == '"') || (s[0] == '\'' && s[n - 1] == '\''))) {
        s++;
        n -= 2;
    }
    if (n >= dlen) n = dlen - 1;
    memcpy(dst, s, n);
    dst[n] = 0;
}

const char *skills_parse(const char *text, char *name, size_t nlen, char *desc, size_t dlen)
{
    const char *p = text, *end;
    name[0] = desc[0] = 0;
    if (strncmp(p, "---", 3) != 0) return text;
    p = strchr(p, '\n');
    if (!p) return text;
    p++;
    for (;;) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (len >= 3 && strncmp(p, "---", 3) == 0) {
            end = nl ? nl + 1 : p + len;
            while (*end == '\n' || *end == '\r') end++;
            return end;
        }
        if (len > 5 && strncmp(p, "name:", 5) == 0) copy_value(name, nlen, p + 5, len - 5);
        else if (len > 12 && strncmp(p, "description:", 12) == 0)
            copy_value(desc, dlen, p + 12, len - 12);
        if (!nl) break;
        p = nl + 1;
    }
    /* unterminated header: treat whole file as body */
    return text;
}

static int valid_name(const char *n)
{
    if (!*n) return 0;
    for (; *n; n++)
        if (!((*n >= 'a' && *n <= 'z') || (*n >= 'A' && *n <= 'Z') ||
              (*n >= '0' && *n <= '9') || *n == '-' || *n == '_' || *n == '.'))
            return 0;
    return 1;
}

int skills_scan_dir(const char *dir, int project)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    int added = 0;
    if (!d) return 0;
    while ((e = readdir(d)) != NULL) {
        char sdir[1024], file[1100], name[64], desc[512];
        char *text;
        skill_t *s;
        const skill_t *existing;
        if (e->d_name[0] == '.') continue;
        snprintf(sdir, sizeof sdir, "%s/%s", dir, e->d_name);
        snprintf(file, sizeof file, "%s/SKILL.md", sdir);
        text = tc_read_file(file, NULL);
        if (!text) continue;
        skills_parse(text, name, sizeof name, desc, sizeof desc);
        free(text);
        if (!name[0]) tc_strlcpy(name, e->d_name, sizeof name);
        if (!valid_name(name)) continue;
        existing = skills_find(name);
        if (existing) s = (skill_t *)existing;
        else if (nskills < TC_MAX_SKILLS) s = &skills[nskills++];
        else continue;
        memset(s, 0, sizeof *s);
        tc_strlcpy(s->name, name, sizeof s->name);
        tc_strlcpy(s->description, desc[0] ? desc : "(no description)", sizeof s->description);
        tc_strlcpy(s->dir, sdir, sizeof s->dir);
        tc_strlcpy(s->file, file, sizeof s->file);
        s->project = project;
        added++;
    }
    closedir(d);
    return added;
}

static int cmp_skill(const void *a, const void *b)
{
    return strcmp(((const skill_t *)a)->name, ((const skill_t *)b)->name);
}

int skills_reload(void)
{
    const char *home = getenv("HOME");
    char path[1100];
    skills_clear();
    if (home) {
        snprintf(path, sizeof path, "%s/.tinycode/skills", home);
        skills_scan_dir(path, 0);
    }
    skills_scan_dir(".tinycode/skills", 1);
    if (nskills > 1) qsort(skills, (size_t)nskills, sizeof skills[0], cmp_skill);
    return nskills;
}

char *skills_body(const skill_t *s)
{
    char *text = tc_read_file(s->file, NULL);
    char name[64], desc[512];
    const char *body;
    buf_t b;
    if (!text) return NULL;
    body = skills_parse(text, name, sizeof name, desc, sizeof desc);
    buf_init(&b);
    buf_puts(&b, body);
    buf_printf(&b, "\n\n(Skill directory: %s - helper files referenced above are relative to it.)",
               s->dir);
    free(text);
    return buf_detach(&b);
}

int tool_skill(const json_value *in, buf_t *out)
{
    const char *name = json_get_str(in, "name", NULL);
    const skill_t *s;
    char *body;
    if (!name || !*name) {
        buf_puts(out, "Error: missing required string parameter 'name'");
        return -1;
    }
    s = skills_find(name);
    if (!s) {
        int i;
        buf_printf(out, "Error: unknown skill '%s'. Available:", name);
        for (i = 0; i < nskills; i++) buf_printf(out, " %s", skills[i].name);
        return -1;
    }
    body = skills_body(s);
    if (!body) {
        buf_printf(out, "Error: cannot read %s", s->file);
        return -1;
    }
    buf_puts(out, body);
    free(body);
    return 0;
}
