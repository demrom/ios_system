#ifndef IOS_SPAWN_H
#define IOS_SPAWN_H

#include <sys/types.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <sys/resource.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    IOS_SPAWN_CANCEL_INPUT = 1,
    IOS_SPAWN_CANCEL_OUTPUT = 2,
    IOS_SPAWN_CANCEL_ERROR = 4
};

typedef struct {
    int input;
    int output;
    int error;
    const char *directory;
    // Channels belonging to this child, eligible for shutdown on cancellation.
    unsigned cancelStreams;
} ios_spawn_options;

/* Isolated worker processes inherit only stdin, stdout and stderr. */
typedef struct { int source, target; } ios_spawn_action;
typedef struct {
    ios_spawn_action *actions;
    size_t count;
    char *cwd;
} ios_posix_spawn_file_actions_t;
int ios_posix_spawn_file_actions_init(ios_posix_spawn_file_actions_t *);
int ios_posix_spawn_file_actions_destroy(ios_posix_spawn_file_actions_t *);
int ios_posix_spawn_file_actions_adddup2(ios_posix_spawn_file_actions_t *, int, int);
int ios_posix_spawn_file_actions_addclose(ios_posix_spawn_file_actions_t *, int);
int ios_posix_spawn_file_actions_addchdir_np(ios_posix_spawn_file_actions_t *, const char *);
/* Accepts SETPGROUP, SETSID, SETSIGMASK, and SETSIGDEF. RESETIDS, scheduler,
 * SETEXEC and Darwin-specific launch policies are not worker attributes. */
int ios_posix_spawn(pid_t *, const char *, const ios_posix_spawn_file_actions_t *, const posix_spawnattr_t *,
                    char *const [], char *const []);

/* Private native worker bridge ABI. These are Darwin sigsets, not WASI sets. */
enum { IOS_WORKER_INHERIT_GROUP, IOS_WORKER_SET_GROUP, IOS_WORKER_SET_SESSION };
typedef struct {
    int group_mode;
    pid_t pgid;
    sigset_t signal_mask, default_signals, ignored_signals;
} ios_worker_spawn_setup;

enum { IOS_WORKER_GETPID, IOS_WORKER_GETPPID, IOS_WORKER_GETPGID, IOS_WORKER_SETPGID,
       IOS_WORKER_GETSID, IOS_WORKER_SETSID, IOS_WORKER_SIGNAL };
/* Native terminal bridge. ENOTTY from the worker leaves the descriptor to Darwin. */
enum { IOS_WORKER_TTY_GETATTR, IOS_WORKER_TTY_SETATTR, IOS_WORKER_TTY_GETPGRP, IOS_WORKER_TTY_SETPGRP };
/* Probe an unreaped worker with signal 0, or request broker cancellation with
 * SIGHUP, SIGINT, SIGQUIT, SIGKILL or SIGTERM. Returns an errno value (0 on
 * success). Never sends a host signal. Like wait, this requires ownership of
 * the returned PID and an unreaped child. */
#define IOS_WORKER_KILL_SUPPORTED 1
int ios_kill_worker(pid_t, int);
/* Report readiness of an owned, unreaped worker without consuming its
 * status or PID. Returns PID, 0 while active, or -1 with errno. */
#define IOS_WORKER_PEEK_SUPPORTED 1
pid_t ios_peek_worker(pid_t pid);
/* Reap an ios_posix_spawn PID; options is 0 or WNOHANG. Returns PID, 0 while
 * running, or -1 with errno. Even after cancellation, the caller must reap the
 * child to release its PID. For status without usage, waitpid and
 * ios_full_waitpid also reap a positive worker PID. They accept WUNTRACED
 * and WCONTINUED, but workers report termination only. ios_waitpid only
 * blocks. Only one waiter may reap a child; repeating waitpid on a reaped
 * worker gives ECHILD until its PID is reused. Status uses waitpid
 * encoding (acknowledged ios_kill_worker cancellation: signal termination;
 * legacy ios_killpid cancellation: exit 128 + signal; worker transport
 * failure: exit 125).
 * Optional usage is the isolated worker's RUSAGE_SELF snapshot at command exit,
 * including process startup. availability is required when usage is requested;
 * zero means unavailable (including cancellation), never a measured zero. */
pid_t ios_wait4(pid_t, int *, int, struct rusage *, int *availability);

// Launch from a running native command; path must equal argv[0].
// NULL options borrow its streams and inherit cwd; NULL envp inherits environment.
// Explicit stream descriptors are duplicated; the caller retains its originals.
// Arguments are copied without shell parsing. The current directory is per-process,
// like other ios_system commands. A supplied directory is restored at child cleanup;
// concurrent commands and session changes share it. Use absolute paths when needed.
// Return 0 after launch or an error number; reap once with ios_full_waitpid.
int ios_spawn(pid_t *pid, const char *path, const ios_spawn_options *options,
              char *const argv[], char *const envp[]);

// Same in-process launch, but select an exact registered image key independently
// of argv[0]. No shell or PATH lookup; the argument vector is passed as data.
// An absent image returns ENOENT; an image requiring isolated execution returns
// ENOTSUP. Neither publishes a child PID or falls back to the shell transport.
int ios_spawn_registered(pid_t *, const char *image, const ios_spawn_options *,
                         char *const argv[], char *const envp[]);

// Check exact registration and symbol without loading a new image. Only MAIN
// and SELF can be prepared this way; unloaded frameworks return ENOTSUP.
int ios_check_registered_worker_image(const char *image);

// For an isolated executor's runner, after session setup and admission. Unlike
// ios_spawn_registered, this requires no current command and can run images
// that themselves require a worker. No implicit second hop or shell fallback.
int ios_spawn_registered_worker_root(pid_t *, const char *image, char *const argv[], char *const envp[]);
// From a running registered worker root, prepare an already-loaded image,
// its private PID and parked thread without relinquishing the old image.
// The runner must decide exactly once, then wait for the returned private PID.
int ios_prepare_registered_worker_exec(pid_t *, void **ticket, const char *image,
                                       char *const argv[], char *const envp[]);
void ios_decide_registered_worker_exec(void *ticket, int commit);

// Create a cancellable byte channel: descriptors[0] reads, descriptors[1] writes.
// The caller owns both descriptors. Cancel shuts down the child stream endpoints.
int ios_spawn_pipe(int descriptors[2]);

// Cancel command channels and the command tree; wait still reaps the command.
int ios_spawn_cancel(pid_t pid);

// Return whether the running command was cancelled or is finishing. Helpers may
// disable pthread cancellation and poll this at points where they hold no locks.
int ios_command_cancelled(void);

// Borrow the running command's environment until its next environment mutation.
// Unforked roots use the host environment rather than another session's PID.
char **ios_command_environment(void);

// Create a library helper thread with the current command's PID, environment,
// session and borrowed streams. The command retains its context until helpers
// exit and cancels them during command cleanup. Normal pthread join/attr rules apply.
int ios_command_thread_create(pthread_t *thread, const pthread_attr_t *attributes,
                              void *(*function)(void *), void *argument);

#ifdef __cplusplus
}
#endif

#endif
