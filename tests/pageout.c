/*
 * Helper for tests/integration.sh: fills memory with a pattern, pushes it into swap, waits for
 * SIGUSR1, then says how much of it is still in swap and whether every byte is what it was.
 *
 * Usage: pageout SIZE_MIB NAME
 * Writes "NAME.ready" (kB in swap) when the memory is paged out, "NAME.done" (kB in swap, then
 * "intact" or "corrupt") after SIGUSR1.
 */
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#ifndef MADV_PAGEOUT
#define MADV_PAGEOUT 21
#endif

static uint64_t next(uint64_t *state) {
    *state ^= *state << 13;
    *state ^= *state >> 7;
    *state ^= *state << 17;
    return *state;
}

static long in_swap_kb(void) {
    char line[256];
    long kb = -1;
    FILE *file = fopen("/proc/self/status", "r");

    if (!file)
        return -1;
    while (fgets(line, sizeof line, file))
        if (sscanf(line, "VmSwap: %ld kB", &kb) == 1)
            break;
    fclose(file);
    return kb;
}

static void leave(const char *name, const char *suffix, const char *text) {
    char path[4200], final[4096];
    FILE *file;

    snprintf(final, sizeof final, "%s.%s", name, suffix);
    snprintf(path, sizeof path, "%s.tmp", final);
    file = fopen(path, "w");
    if (!file) {
        perror(path);
        exit(2);
    }
    fputs(text, file);
    fclose(file);
    rename(path, final);
}

int main(int argc, char **argv) {
    size_t words, size;
    uint64_t *memory, state = 0x9e3779b97f4a7c15ULL;
    char text[64];
    sigset_t wake;
    int signal_number;
    long kb = 0;
    int corrupt = 0;

    if (argc != 3 || atol(argv[1]) <= 0) {
        fprintf(stderr, "Usage: pageout SIZE_MIB NAME\n");
        return 2;
    }
    size = (size_t)atol(argv[1]) * 1024 * 1024;
    words = size / sizeof(uint64_t);

    sigemptyset(&wake);
    sigaddset(&wake, SIGUSR1);
    sigaddset(&wake, SIGTERM);
    sigprocmask(SIG_BLOCK, &wake, NULL);

    memory = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED) {
        perror("mmap");
        return 2;
    }
    for (size_t i = 0; i < words; i++)
        memory[i] = next(&state);

    /* Pages that only just arrived are not all on the kernel's lists yet: ask a few times. */
    for (int round = 0; round < 50; round++) {
        if (madvise(memory, size, MADV_PAGEOUT) != 0) {
            perror("madvise(MADV_PAGEOUT)");
            return 2;
        }
        kb = in_swap_kb();
        if (kb >= (long)(size / 1024 / 10 * 9))
            break;
        usleep(100000);
    }
    snprintf(text, sizeof text, "%ld\n", kb);
    leave(argv[2], "ready", text);

    if (sigwait(&wake, &signal_number) != 0 || signal_number != SIGUSR1)
        return 1;

    kb = in_swap_kb();
    state = 0x9e3779b97f4a7c15ULL;
    for (size_t i = 0; i < words; i++)
        if (memory[i] != next(&state))
            corrupt = 1;
    snprintf(text, sizeof text, "%ld %s\n", kb, corrupt ? "corrupt" : "intact");
    leave(argv[2], "done", text);
    return corrupt;
}
