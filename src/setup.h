/* setup.h - `tinycode --setup`: find Ollama models, ask for a Claude API key,
   write ~/.tinycode/config */
#ifndef TC_SETUP_H
#define TC_SETUP_H

/* Interactive; returns a process exit code. */
int setup_run(const char *config_path);

#endif
