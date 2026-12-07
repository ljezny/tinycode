/* config.h - endpoint profiles and settings (~/.tinycode/config) */
#ifndef TC_CONFIG_H
#define TC_CONFIG_H

#define TC_MAX_PROFILES 8

typedef struct {
    char name[32];
    char base_url[512];
    char api_key[256];
    char model[128];
    int max_tokens;
    int cache_control;     /* send cache_control: ephemeral (Anthropic) */
    int require_key;       /* refuse to send without api_key */
    long context_limit;    /* tokens; triggers auto-compact at compact_at % */
    int context_set;       /* context_limit given explicitly in config */
    int detect_context;    /* ask an Ollama server (/api/ps, /api/show) for the limit */
    char context_source[24]; /* "default", "config", "server" */
    char detected_for[160];  /* model the server limit was detected for */
    char effort[16];       /* thinking effort name sent as output_config.effort; "" = omit */
    char think[8];         /* "model" (default: omit), "auto", "on", "off" */
    double price_in;       /* USD per million input tokens */
    double price_out;      /* USD per million output tokens */
    char web_search[12];   /* "auto" (default), "local" (DuckDuckGo), "anthropic" (server tool) */
    char web_search_type[48]; /* Anthropic tool version, e.g. web_search_20260209 */
} profile_t;

typedef struct {
    profile_t profiles[TC_MAX_PROFILES];
    int nprofiles;
    char active[32];
    char mode[8];          /* "ask" | "auto" */
    int max_turns;         /* tool-use iterations per user turn */
    int goal_max_turns;    /* continuation nudges while pursuing a /goal */
    int show_thinking;
    int compact_at;
    int plan_remind;       /* (unused, kept so old configs load) */
    int plan_ask;          /* 1 = ask the user (approval, stuck steps, user checks); 0 = autonomous */
    int plan_budget;       /* lookups (read/search/web) planning may use; 0 = no limit */
    int step_budget;       /* tool calls a plan step may use before the user is asked */
    int plan_look;         /* 1 = the model must look at the screenshot the self-test saves
                              (selftest.png); 0 for models that cannot see images */
    int web_tools;         /* GitHub / web_fetch tools enabled */
    char github_token[256];
    char github_label[64]; /* tinycode --github: issues with this label are worked on */
    int github_poll;       /* ...and GitHub is asked every so many seconds */
    int phase_tools_set;   /* phase_tools given in the config */
    int phase_tools;       /* 0 off, 1 filter (enforce on call), 2 hide (also unlisted) */
    char step_context[8];  /* "auto", "keep", "fresh": reset context at plan step ends */
    int repo_map;          /* put a project map into the system prompt */
    int update_check;      /* look for a newer tinycode on GitHub at start (daily) */
    int trust_prompt;      /* ask at start whether tinycode may work freely in the folder */
    int timeout_ms;        /* network idle timeout */
    char ca_file[1024];
    char plans_dir[512];   /* where /plan writes plans (relative to cwd) */
    char loaded_from[1024];
} config_t;

void config_defaults(config_t *c);
/* Load key=value file. Returns 0 if loaded, 1 if missing, -1 on error. */
int config_load(config_t *c, const char *path, char *err, unsigned long errlen);
/* Default path: $TINYCODE_CONFIG or ~/.tinycode/config */
const char *config_default_path(void);
void config_apply_env(config_t *c);
/* Set one key (e.g. "mode", "ollama.base_url"). Returns 0 ok, -1 unknown key. */
int config_set(config_t *c, const char *key, const char *value);
profile_t *config_profile(config_t *c, const char *name);
profile_t *config_active(config_t *c);
/* Does this profile search the web with Anthropic's server tool (run by the API itself)?
   "auto": yes when it talks to api.anthropic.com. */
int config_server_search(const profile_t *p);

#endif
