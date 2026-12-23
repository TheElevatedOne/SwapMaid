#include "swapmaid.h"

#include <stdarg.h>
#include <stdio.h>
#include <time.h>

bool quiet = false;
/* stderr goes to the systemd journal: mark errors with their priority. */
bool journal = false;
volatile sig_atomic_t stop_requested = 0;
volatile sig_atomic_t reload_requested = 0;

void say(const char *fmt, ...) {
    va_list args;

    if (quiet)
        return;
    va_start(args, fmt);
    vprintf(fmt, args);
    va_end(args);
    putchar('\n');
    fflush(stdout);
}

void complain(const char *fmt, ...) {
    va_list args;

    fflush(stdout);
    fputs(journal ? "<3>" : "swapmaid: ", stderr);
    va_start(args, fmt);
    vfprintf(stderr, fmt, args);
    va_end(args);
    fputc('\n', stderr);
}

/* Good for a handful of sizes in one message; the buffers are reused after that. */
const char *size_text(uint64_t bytes) {
    static char texts[8][32];
    static unsigned next;
    char *text = texts[next++ % 8];

    if (bytes >= GIB)
        snprintf(text, sizeof texts[0], "%.1f GiB", (double)bytes / (double)GIB);
    else if (bytes >= MIB)
        snprintf(text, sizeof texts[0], "%llu MiB", (unsigned long long)(bytes / MIB));
    else if (bytes >= 1024)
        snprintf(text, sizeof texts[0], "%llu KiB", (unsigned long long)(bytes / 1024));
    else
        snprintf(text, sizeof texts[0], "%llu B", (unsigned long long)bytes);
    return text;
}

const char *amount_text(struct amount amount) {
    static char texts[4][32];
    static unsigned next;
    char *text;

    if (!amount.percent)
        return size_text(amount.value);
    text = texts[next++ % 4];
    snprintf(text, sizeof texts[0], "%llu%%", (unsigned long long)amount.value);
    return text;
}

uint64_t amount_of(struct amount amount, uint64_t whole) {
    if (!amount.percent)
        return amount.value;
    return whole / 100 * amount.value + whole % 100 * amount.value / 100;
}

unsigned percent_of(uint64_t part, uint64_t whole) {
    if (whole == 0)
        return 0;
    return (unsigned)((double)part * 100.0 / (double)whole + 0.5);
}

uint64_t now_seconds(void) {
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec;
}

void nap(unsigned milliseconds) {
    struct timespec time = {milliseconds / 1000, (long)(milliseconds % 1000) * 1000000L};

    nanosleep(&time, NULL);
}
