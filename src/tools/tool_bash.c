/* tool_bash.c - run shell commands with timeout and Ctrl-C support */
#include "tools.h"
#include "../compat.h"
#include "../net.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define BASH_COLLECT_MAX (8 * 1024 * 1024)

static void kill_group(pid_t pid)
{
    int i;
    kill(-pid, SIGTERM);
    for (i = 0; i < 20; i++) {
        if (waitpid(pid, NULL, WNOHANG) == pid) return;
        tc_sleep_ms(50);
    }
    kill(-pid, SIGKILL);
    waitpid(pid, NULL, 0);
}

/* background = true: start a program that keeps running (server, GUI app, watcher) and
   return at once with its pid and log file. Double fork: the program is not our child,
   so it survives tinycode and leaves no zombie. */
static int bash_background(const char *cmd, buf_t *out)
{
    static int seq = 0;
    char log[700];
    int pfd[2], status = 0, i, alive;
    pid_t pid, gpid = 0;
    char *text;
    snprintf(log, sizeof log, "%s/bg-%ld-%d.log", tool_output_dir(), (long)getpid(), ++seq);
    tc_mkdirs_for(log);
    if (pipe(pfd) != 0) {
        buf_printf(out, "Error: pipe failed: %s", strerror(errno));
        return -1;
    }
    fflush(stdout);
    fflush(stderr);
    pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        buf_printf(out, "Error: fork failed: %s", strerror(errno));
        return -1;
    }
    if (pid == 0) {
        pid_t g;
        close(pfd[0]);
        g = fork();
        if (g == 0) {
            int devnull = open("/dev/null", O_RDONLY);
            int fd = open(log, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            close(pfd[1]);
            setsid();
            signal(SIGINT, SIG_IGN); /* Ctrl-C in tinycode must not stop it */
            signal(SIGPIPE, SIG_DFL);
            signal(SIGQUIT, SIG_DFL);
            if (devnull >= 0) dup2(devnull, 0);
            if (fd >= 0) {
                dup2(fd, 1);
                dup2(fd, 2);
            }
            execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
            _exit(127);
        }
        if (write(pfd[1], &g, sizeof g) != (ssize_t)sizeof g) _exit(1);
        _exit(0);
    }
    close(pfd[1]);
    if (read(pfd[0], &gpid, sizeof gpid) != (ssize_t)sizeof gpid) gpid = 0;
    close(pfd[0]);
    waitpid(pid, &status, 0);
    if (gpid <= 0) {
        buf_puts(out, "Error: could not start the command in the background");
        return -1;
    }
    alive = 1;
    for (i = 0; i < 15 && alive; i++) { /* 1.5 s: catch a program that dies at once */
        tc_sleep_ms(100);
        if (kill(gpid, 0) != 0 && errno == ESRCH) alive = 0;
    }
    text = tc_read_file(log, NULL);
    if (text && strlen(text) > 2000) strcpy(text + 2000, "\n[...]");
    if (text && *text) {
        buf_puts(out, text);
        if (text[strlen(text) - 1] != '\n') buf_putc(out, '\n');
    }
    free(text);
    if (!alive) {
        buf_printf(out, "[the command ended within 1.5 s - it is NOT running in the background; "
                        "its output is above and in %s]", log);
        return -1;
    }
    buf_printf(out, "[running in the background, pid %ld; output goes to %s - read that file to "
                    "see it, stop the program with `kill %ld`]", (long)gpid, log, (long)gpid);
    return 0;
}

int tool_bash(const json_value *in, buf_t *out)
{
    const char *cmd = json_get_str(in, "command", NULL);
    long timeout_s = (long)json_get_num(in, "timeout", 120);
    int pfd[2], status = 0, timed_out = 0, interrupted = 0, reaped = 0;
    pid_t pid;
    long long deadline;
    buf_t col;

    if (!cmd || !*cmd) {
        buf_puts(out, "Error: missing required string parameter 'command'");
        return -1;
    }
    if (json_get_bool(in, "background", 0)) return bash_background(cmd, out);
    if (timeout_s <= 0) timeout_s = 120;
    if (timeout_s > 600) timeout_s = 600;
    if (pipe(pfd) != 0) {
        buf_printf(out, "Error: pipe failed: %s", strerror(errno));
        return -1;
    }
    fflush(stdout);
    fflush(stderr);
    pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        buf_printf(out, "Error: fork failed: %s", strerror(errno));
        return -1;
    }
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDONLY);
        setpgid(0, 0);
        signal(SIGINT, SIG_DFL);
        signal(SIGPIPE, SIG_DFL);
        signal(SIGQUIT, SIG_DFL);
        if (devnull >= 0) {
            dup2(devnull, 0);
            close(devnull);
        }
        dup2(pfd[1], 1);
        dup2(pfd[1], 2);
        close(pfd[0]);
        close(pfd[1]);
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    setpgid(pid, pid);
    close(pfd[1]);
    buf_init(&col);
    deadline = tc_now_ms() + timeout_s * 1000;
    for (;;) {
        fd_set fds;
        struct timeval tv;
        int r;
        if (tc_interrupted) {
            interrupted = 1;
            break;
        }
        if (tc_now_ms() > deadline) {
            timed_out = 1;
            break;
        }
        FD_ZERO(&fds);
        FD_SET(pfd[0], &fds);
        tv.tv_sec = 0;
        tv.tv_usec = 200000;
        r = select(pfd[0] + 1, &fds, NULL, NULL, &tv);
        if (r < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (r > 0) {
            char tmp[8192];
            ssize_t n = read(pfd[0], tmp, sizeof tmp);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break; /* EOF: all writers closed */
            if (col.len < BASH_COLLECT_MAX) buf_append(&col, tmp, (size_t)n);
        }
    }
    close(pfd[0]);
    if (timed_out || interrupted) {
        kill_group(pid);
        reaped = 1;
    }
    if (!reaped) {
        /* stdout closed; wait for exit (background children may linger) */
        long long until = tc_now_ms() + 5000;
        for (;;) {
            pid_t w = waitpid(pid, &status, WNOHANG);
            if (w == pid) break;
            if (w < 0 && errno != EINTR) break;
            if (tc_interrupted || tc_now_ms() > until) {
                kill_group(pid);
                status = -1;
                break;
            }
            tc_sleep_ms(20);
        }
    }
    tool_condense(&col, tool_output_limit(), 40, 80, NULL, 0);
    buf_append(out, buf_str(&col), col.len);
    if (col.len && col.p[col.len - 1] != '\n') buf_putc(out, '\n');
    buf_free(&col);
    if (timed_out) {
        buf_printf(out, "[command timed out after %lds and was killed. A program that keeps "
                        "running (server, GUI app, watcher) needs \"background\": true.]",
                   timeout_s);
        return -1;
    }
    if (interrupted) {
        buf_puts(out, "[command interrupted by user]");
        return -1;
    }
    if (status != -1 && WIFEXITED(status)) {
        int code = WEXITSTATUS(status);
        buf_printf(out, "[exit code %d]", code);
        return code == 0 ? 0 : -1;
    }
    if (status != -1 && WIFSIGNALED(status)) {
        buf_printf(out, "[killed by signal %d]", WTERMSIG(status));
        return -1;
    }
    buf_puts(out, "[exit status unknown]");
    return -1;
}
