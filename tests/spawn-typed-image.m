// SPDX-License-Identifier: 0BSD
#import <Foundation/Foundation.h>
#import "ios_system.h"
#include "ios_spawn.h"
#include <dlfcn.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>

static char *const arguments[] = {"ssh", "", "two words; $HOME", "both'\"quotes\\\n", NULL};

int typed_image_fixture(int argc, char **argv) {
    if (argc != 4 || argv[argc]) return 98;
    for (int i = 0; i < argc; ++i) if (strcmp(argv[i], arguments[i])) return 99;
    const char *exact = ios_getenv("TYPED_ROOT_SENTINEL");
    if (exact && (strcmp(exact, "value 'with quotes'") || ios_getenv("TYPED_PARENT_SENTINEL"))) return 101;
    if (fputs(exact ? "typed-worker-root-observed\n" : "typed-image-observed\n", thread_stdout) < 0 ||
        fflush(thread_stdout)) return 100;
    return 127;
}

int typed_image_parent(int argc, char **argv) {
    (void)argc;
    (void)argv;
    // Use the public symbol so the same fixture can run on the prior framework.
    __typeof__(&ios_spawn_registered) spawn = dlsym(RTLD_DEFAULT, "ios_spawn_registered");
    if (!spawn) {
        dprintf(2, "registered image launch unavailable\n");
        return 89;
    }
    pid_t child = -1;
    int error = spawn(&child, "typed-image-absent", NULL, arguments, NULL);
    if (error != ENOENT || child != -1) {
        dprintf(2, "typed image absent: error=%d pid=%d\n", error, child);
        return 90;
    }
    error = spawn(&child, "typed-image-invalid", NULL, arguments, NULL);
    if (error != ENOENT || child != -1) {
        dprintf(2, "typed image unusable: error=%d pid=%d\n", error, child);
        return 91;
    }
    // Routing authority belongs to the image key, not the supplied argv[0].
    char *unrelated[] = {"harmless argv zero", NULL};
    error = spawn(&child, "ssh", NULL, unrelated, NULL);
    if (error != ENOTSUP || child != -1) {
        if (!error) ios_waitpid(child);
        dprintf(2, "typed image worker-only: error=%d pid=%d\n", error, child);
        return 96;
    }
    char *isolated[] = {"ASHELL_WORKER_COMMANDS=typed-image-registered", NULL};
    error = spawn(&child, "typed-image-registered", NULL, arguments, isolated);
    if (error != ENOTSUP || child != -1) {
        if (!error) ios_waitpid(child);
        dprintf(2, "typed image environment policy: error=%d pid=%d\n", error, child);
        return 97;
    }
    error = spawn(&child, "typed-image-registered", NULL, arguments, NULL);
    if (error || child <= 0) {
        dprintf(2, "typed image registered: error=%d pid=%d\n", error, child);
        return 92;
    }
    int status = -1;
    pid_t observed = ios_full_waitpid(child, &status, 0);
    if (observed != child || !WIFEXITED(status) || WEXITSTATUS(status) != 127) {
        dprintf(2, "typed image wait: child=%d observed=%d status=%d\n", child, observed, status);
        return 93;
    }
    return 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        initializeEnvironment();
        ios_switchSession("spawn-typed-image");
        ios_setStreams(stdin, stdout, stderr);
        joinMainThread = false;
        if (argc == 2 && !strcmp(argv[1], "worker-root")) {
            __typeof__(&ios_spawn_registered_worker_root) root = dlsym(RTLD_DEFAULT, "ios_spawn_registered_worker_root");
            if (!root) {
                dprintf(2, "registered worker root unavailable\n");
                return 89;
            }
            if (setenv("TYPED_PARENT_SENTINEL", "not in envp", 1)) return 90;
            pid_t child = -1;
            if (root(&child, "typed-image-registered", arguments, NULL) != EINVAL || child != -1) return 95;
            thread_stdin = stdin;
            thread_stdout = stdout;
            thread_stderr = stderr;
            char *envp[] = {"TYPED_ROOT_SENTINEL=value 'with quotes'",
                            "ASHELL_WORKER_COMMANDS=typed-image-registered", NULL};
            if (root(&child, "typed-image-absent", arguments, envp) != ENOENT || child != -1) return 91;
            if (root(&child, "typed-image-invalid", arguments, envp) != ENOENT || child != -1) return 92;
            int error = root(&child, "typed-image-registered", arguments, envp);
            if (error || child <= 0) {
                dprintf(2, "typed worker root: error=%d pid=%d\n", error, child);
                return 93;
            }
            int status = -1;
            if (ios_full_waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) != 127) return 94;
            // This is the runner's private runtime PID, not a waitable broker PID.
            ios_releaseThreadId(child);
            return 0;
        }
        pid_t parent = ios_fork();
        if (parent <= 0) return 94;
        ios_system("typed-image-parent");
        int status = -1;
        if (ios_full_waitpid(parent, &status, 0) != parent || !WIFEXITED(status)) return 95;
        return WEXITSTATUS(status);
    }
}
