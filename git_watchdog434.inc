/* Local diagnostic candidate only. Never include in the public runtime PR. */
#include <mach/mach.h>
#include <mach/arm/thread_status.h>
#include <mach-o/dyld_images.h>
#include <mach-o/loader.h>
#include <execinfo.h>
#include <time.h>
#include <sys/stat.h>
#include <limits.h>

#define WD434_FRAMES 128
#define WD434_IMAGES 1024

typedef struct wd434_command {
    void *key;
    int descriptors[2];
    struct stat previous[2];
    double lastProgress;
    bool reported;
    char name[80];
    struct wd434_command *next;
} wd434_command;
static pthread_mutex_t wd434_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t wd434_once = PTHREAD_ONCE_INIT;
static wd434_command *wd434_commands;
static char wd434_directory[PATH_MAX];

typedef struct {
    kern_return_t suspendResult, stateResult, resumeResult;
    bool suspended;
    uint64_t pc, sp, fp, lr, frames[WD434_FRAMES];
    unsigned count;
} wd434_stack;
typedef struct {
    uint64_t address, preferredAddress;
    unsigned char uuid[16];
    char path[PATH_MAX];
} wd434_image;

static double wd434_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}
static bool wd434_read(uint64_t address, void *buffer, size_t size) {
    vm_size_t copied = 0;
    return vm_read_overwrite(mach_task_self(), (vm_address_t)address, size,
        (vm_address_t)buffer, &copied) == KERN_SUCCESS && copied == size;
}
static uint64_t wd434_address(uint64_t address) {
    /* Strip arm64 return-address authentication bits for offline symbolication. */
    return address & UINT64_C(0x0000ffffffffffff);
}
static unsigned wd434_images(wd434_image *images) {
    struct task_dyld_info task;
    mach_msg_type_number_t n = TASK_DYLD_INFO_COUNT;
    struct dyld_all_image_infos all;
    if (task_info(mach_task_self(), TASK_DYLD_INFO, (task_info_t)&task, &n) ||
        !wd434_read(task.all_image_info_addr, &all, sizeof(all))) return 0;
    unsigned count = all.infoArrayCount < WD434_IMAGES ? all.infoArrayCount : WD434_IMAGES;
    for (unsigned i = 0; i < count; i++) {
        struct dyld_image_info info;
        if (!wd434_read((uint64_t)(all.infoArray + i), &info, sizeof(info))) continue;
        wd434_image *image = &images[i];
        image->address = (uint64_t)info.imageLoadAddress;
        /* Page-bounded reads also handle names at the end of a mapped region. */
        size_t offset = 0;
        while (offset < sizeof(image->path) - 1) {
            uint64_t address = (uint64_t)info.imageFilePath + offset;
            size_t length = 4096 - (address & 4095);
            if (length > sizeof(image->path) - 1 - offset) length = sizeof(image->path) - 1 - offset;
            if (!wd434_read(address, image->path + offset, length)) break;
            if (memchr(image->path + offset, 0, length)) break;
            offset += length;
        }
        image->path[sizeof(image->path) - 1] = 0;
        struct mach_header_64 header;
        if (!wd434_read(image->address, &header, sizeof(header)) || header.magic != MH_MAGIC_64) continue;
        uint64_t address = image->address + sizeof(header), end = address + header.sizeofcmds;
        for (unsigned j = 0; j < header.ncmds && address + sizeof(struct load_command) <= end; j++) {
            struct load_command load;
            if (!wd434_read(address, &load, sizeof(load)) || load.cmdsize < sizeof(load) || load.cmdsize > end - address) break;
            if (load.cmd == LC_UUID) {
                struct uuid_command uuid;
                if (wd434_read(address, &uuid, sizeof(uuid))) memcpy(image->uuid, uuid.uuid, 16);
            } else if (load.cmd == LC_SEGMENT_64) {
                struct segment_command_64 segment;
                if (wd434_read(address, &segment, sizeof(segment)) && !strcmp(segment.segname, "__TEXT"))
                    image->preferredAddress = segment.vmaddr;
            }
            address += load.cmdsize;
        }
    }
    return count;
}
static void wd434_dump(const char *command) {
    thread_act_array_t threads = NULL;
    mach_msg_type_number_t count = 0;
    if (task_threads(mach_task_self(), &threads, &count)) return;
    wd434_stack *stacks = calloc(count, sizeof(*stacks));
    wd434_image *images = calloc(WD434_IMAGES, sizeof(*images));
    mach_port_t self = mach_thread_self();
    unsigned imageCount = 0;
    if (!stacks || !images) goto release;
    void *ownFrames[WD434_FRAMES];
    unsigned ownCount = (unsigned)backtrace(ownFrames, WD434_FRAMES);
    /* Allocate everything first; never allocate, log, symbolize or write with peers suspended. */
    for (unsigned i = 0; i < count; i++) {
        if (threads[i] == self) {
            stacks[i].count = ownCount;
            for (unsigned j = 0; j < ownCount; j++) stacks[i].frames[j] = (uint64_t)ownFrames[j];
            continue;
        }
        stacks[i].suspendResult = thread_suspend(threads[i]);
        stacks[i].suspended = stacks[i].suspendResult == KERN_SUCCESS;
    }
    for (unsigned i = 0; i < count; i++) {
        wd434_stack *stack = &stacks[i];
        if (!stack->suspended) continue;
        arm_thread_state64_t state;
        mach_msg_type_number_t n = ARM_THREAD_STATE64_COUNT;
        stack->stateResult = thread_get_state(threads[i], ARM_THREAD_STATE64, (thread_state_t)&state, &n);
        if (stack->stateResult) continue;
        stack->pc = arm_thread_state64_get_pc(state);
        stack->sp = arm_thread_state64_get_sp(state);
        stack->fp = arm_thread_state64_get_fp(state);
        stack->lr = arm_thread_state64_get_lr(state);
        stack->frames[stack->count++] = wd434_address(stack->pc);
        stack->frames[stack->count++] = wd434_address(stack->lr);
        uint64_t fp = stack->fp;
        while (stack->count < WD434_FRAMES && fp >= stack->sp && fp - stack->sp < 64 * 1024 * 1024 && !(fp & 15)) {
            uint64_t frame[2];
            if (!wd434_read(fp, frame, sizeof(frame))) break;
            stack->frames[stack->count++] = wd434_address(frame[1]);
            if (frame[0] <= fp || frame[0] - fp > 1024 * 1024) break;
            fp = frame[0];
        }
    }
    imageCount = wd434_images(images);
    for (unsigned i = 0; i < count; i++)
        if (stacks[i].suspended) stacks[i].resumeResult = thread_resume(threads[i]);
    /* All suspend counts have been balanced before touching stdio or the file system. */
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/git-watchdog-%d.txt", wd434_directory, getpid());
    FILE *file = fopen(path, "a");
    if (file) {
        fprintf(file, "WATCHDOG434 process=%d command=%s no_stream_change_seconds=60 threads=%u\n", getpid(), command, count);
        fprintf(file, "Capture: arm64 registers and frame chains; omitted frame pointers may truncate unwinding. Peers resumed before this write.\n");
        for (unsigned i = 0; i < count; i++) {
            wd434_stack *stack = &stacks[i];
            fprintf(file, "THREAD %u port=%u suspend=%d state=%d resume=%d pc=0x%llx sp=0x%llx fp=0x%llx lr=0x%llx frames=%u\n", i, threads[i], stack->suspendResult, stack->stateResult, stack->resumeResult, stack->pc, stack->sp, stack->fp, stack->lr, stack->count);
            for (unsigned j = 0; j < stack->count; j++) fprintf(file, "  %u 0x%llx\n", j, stack->frames[j]);
        }
        fprintf(file, "IMAGES %u limit=%u\n", imageCount, WD434_IMAGES);
        for (unsigned i = 0; i < imageCount; i++) {
            fprintf(file, "IMAGE 0x%llx preferred=0x%llx uuid=", images[i].address, images[i].preferredAddress);
            for (unsigned j = 0; j < 16; j++) fprintf(file, "%02x", images[i].uuid[j]);
            fprintf(file, " %s\n", images[i].path);
        }
        fprintf(file, "END WATCHDOG434\n");
        fclose(file);
    }
release:
    for (unsigned i = 0; i < count; i++) mach_port_deallocate(mach_task_self(), threads[i]);
    vm_deallocate(mach_task_self(), (vm_address_t)threads, count * sizeof(*threads));
    mach_port_deallocate(mach_task_self(), self);
    free(stacks);
    free(images);
}
static void *wd434_monitor(void *unused) {
    (void)unused;
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL);
    for (;;) {
        sleep(1);
        char stalled[80] = {0};
        pthread_mutex_lock(&wd434_mutex);
        double now = wd434_now();
        for (wd434_command *command = wd434_commands; command; command = command->next) {
            for (unsigned i = 0; i < 2; i++) {
                struct stat state;
                if (fstat(command->descriptors[i], &state)) continue;
                struct stat *previous = &command->previous[i];
                if (state.st_dev == previous->st_dev && state.st_ino == previous->st_ino &&
                    (state.st_size != previous->st_size || state.st_mtimespec.tv_sec != previous->st_mtimespec.tv_sec || state.st_mtimespec.tv_nsec != previous->st_mtimespec.tv_nsec))
                    command->lastProgress = now;
                *previous = state;
            }
            if (!command->reported && now - command->lastProgress >= 60) {
                command->reported = true;
                strlcpy(stalled, command->name, sizeof(stalled));
                break;
            }
        }
        pthread_mutex_unlock(&wd434_mutex);
        if (stalled[0]) wd434_dump(stalled);
    }
    return NULL;
}
static void wd434_initialize(void) {
    const char *home = getenv("HOME");
    if (!home) return;
    snprintf(wd434_directory, sizeof(wd434_directory), "%s/Documents", home);
    pthread_t thread;
    if (!pthread_create(&thread, NULL, wd434_monitor, NULL)) pthread_detach(thread);
}
static void wd434_begin(void *key, const char *name, FILE *output, FILE *error) {
    const char *base = strrchr(name, '/');
    base = base ? base + 1 : name;
    if (strcmp(base, "git") && strncmp(base, "git-", 4)) return;
    pthread_once(&wd434_once, wd434_initialize);
    wd434_command *command = calloc(1, sizeof(*command));
    if (!command) return;
    command->key = key;
    command->descriptors[0] = output ? fileno(output) : -1;
    command->descriptors[1] = error ? fileno(error) : -1;
    for (unsigned i = 0; i < 2; i++) fstat(command->descriptors[i], &command->previous[i]);
    command->lastProgress = wd434_now();
    strlcpy(command->name, base, sizeof(command->name));
    pthread_mutex_lock(&wd434_mutex);
    command->next = wd434_commands;
    wd434_commands = command;
    pthread_mutex_unlock(&wd434_mutex);
}
static void wd434_end(void *key) {
    pthread_mutex_lock(&wd434_mutex);
    wd434_command **command = &wd434_commands;
    while (*command && (*command)->key != key) command = &(*command)->next;
    if (*command) {
        wd434_command *old = *command;
        *command = old->next;
        free(old);
    }
    pthread_mutex_unlock(&wd434_mutex);
}
