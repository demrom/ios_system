// A worker's root command must run in that worker, not be dispatched to another one.
// The executable exports the ashell_pane_* worker API that ios_system finds with dlsym;
// that host boundary is the only substitute. Dispatch, environment and ssh selection are real.
#import <Foundation/Foundation.h>
#import "ios_system.h"
#include <errno.h>
#include <signal.h>
#include <stdatomic.h>
#include <unistd.h>

extern int ios_setenv_pid(const char *name, const char *value, int overwrite, pid_t pid);

static _Atomic int spawns;
static _Atomic int localRuns;

// A host whose pool is full: every admission is refused, as on the phone.
__attribute__((visibility("default"))) int ashell_pane_spawn_ex(const char *command, const char *cwd, unsigned cols, unsigned rows, const char *const *envp, void *options, int *fd, void **job) {
    atomic_fetch_add(&spawns, 1);
    *fd = -1;
    *job = NULL;
    return ENOSPC;
}
__attribute__((visibility("default"))) int ashell_pane_poll(void *job, int *status) { return -EINVAL; }
__attribute__((visibility("default"))) int ashell_pane_close_stdin(void *job) { return 0; }

int ssh_local_main(int argc, char **argv) {
    atomic_fetch_add(&localRuns, 1);
    return 0;
}

static int run(pid_t pid) {
    ios_system("ssh -V");
    ios_waitpid(pid);
    return ios_getCommandStatus();
}

static void timedOut(int signal) { _Exit(124); }

int main(int argc, char **argv) {
    @autoreleasepool {
        signal(SIGALRM, timedOut);
        alarm(10);
        initializeEnvironment();
        ios_switchSession("worker-root-dispatch");
        ios_setStreams(stdin, stdout, stderr);
        replaceCommand(@"ssh", @"ssh_local_main", false);

        // The worker marks its admitted root command by its reserved PID (herdr_pane.m).
        pid_t root = ios_fork();
        char marker[32];
        snprintf(marker, sizeof(marker), "%d", root);
        ios_setenv_pid("ASHELL_WORKER_ROOT_PID", marker, 1, root);
        setenv("ASHELL_WORKER_ROOT_PID", marker, 1);
        int rootStatus = run(root);
        int rootSpawns = atomic_load(&spawns), rootLocal = atomic_load(&localRuns);

        // Any other ssh in the same worker still requires a fresh worker.
        pid_t nested = ios_fork();
        int nestedStatus = run(nested);
        int nestedSpawns = atomic_load(&spawns) - rootSpawns, nestedLocal = atomic_load(&localRuns) - rootLocal;

        bool passed = rootStatus == 0 && rootSpawns == 0 && rootLocal == 1 &&
            nestedStatus == 127 && nestedSpawns == 1 && nestedLocal == 0;
        fprintf(stderr, "root: status=%d spawns=%d local=%d nested: status=%d spawns=%d local=%d %s\n",
            rootStatus, rootSpawns, rootLocal, nestedStatus, nestedSpawns, nestedLocal, passed ? "PASS" : "FAIL");
        alarm(0);
        return passed ? 0 : 1;
    }
}
