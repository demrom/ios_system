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
    if (fputs("typed-image-observed\n", thread_stdout) < 0 || fflush(thread_stdout)) return 100;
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

int main(void) {
    @autoreleasepool {
        initializeEnvironment();
        ios_switchSession("spawn-typed-image");
        ios_setStreams(stdin, stdout, stderr);
        joinMainThread = false;
        pid_t parent = ios_fork();
        if (parent <= 0) return 94;
        ios_system("typed-image-parent");
        int status = -1;
        if (ios_full_waitpid(parent, &status, 0) != parent || !WIFEXITED(status)) return 95;
        return WEXITSTATUS(status);
    }
}
