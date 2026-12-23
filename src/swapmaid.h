/* SwapMaid: moves what sits in swap back into RAM. */
#ifndef SWAPMAID_H
#define SWAPMAID_H

#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef SWAPMAID_VERSION
#define SWAPMAID_VERSION "unknown"
#endif
#ifndef SYSCONFDIR
#define SYSCONFDIR "/etc"
#endif

#define MAX_SWAPS 32
#define PATH_LEN 4096
#define MIB (1024ULL * 1024ULL)
#define GIB (1024ULL * MIB)

/* Room that is left spare on top of the biggest program, for what moves between two looks. */
#define SLACK (128 * MIB)
/* The service waits this long after a clean that did not go through. */
#define BACKOFF 300

/* Exit codes. */
enum {
    RC_OK = 0,       /* everything moved, or nothing to do */
    RC_ERROR = 1,
    RC_USAGE = 2,
    RC_PARTIAL = 3,  /* some or all of it stays in swap: no room, or stopped */
    RC_SWAP_OFF = 4, /* a swap device is off and did not come back */
};

/* Bytes, or a percentage of something. */
struct amount {
    bool percent;
    uint64_t value;
};

struct config {
    struct amount min_swap; /* the service acts above this much used swap */
    struct amount max_ram;  /* ... once RAM use has stayed below this */
    struct amount reserve;  /* RAM that has to stay available */
    unsigned settle;        /* seconds RAM use has to stay below max_ram */
    unsigned interval;      /* seconds between two looks */
};

/* All in bytes. */
struct meminfo {
    uint64_t total, available;
    uint64_t swap_total, swap_free;
};

struct swapdev {
    char path[PATH_LEN];
    bool block; /* a partition, not a file */
    uint64_t size, used;
    int priority;
};

/* What the programs have in swap. Shared memory and tmpfs files in swap belong to none of them. */
struct swappers {
    uint64_t sum, biggest;
    int pid;       /* the one with the most */
    char name[32];
};

/* Where things are read from. The tests point these at made-up files. */
struct env {
    const char *proc;
    const char *fstab;
    const char *const *unit_dirs; /* systemd unit directories, NULL-terminated */
};

/* util.c */
extern bool quiet;
extern bool journal;
extern volatile sig_atomic_t stop_requested;
extern volatile sig_atomic_t reload_requested;

void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void complain(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
const char *size_text(uint64_t bytes);
const char *amount_text(struct amount amount);
uint64_t amount_of(struct amount amount, uint64_t whole);
unsigned percent_of(uint64_t part, uint64_t whole);
uint64_t now_seconds(void);
void nap(unsigned milliseconds);

/* config.c */
void config_defaults(struct config *config);
bool parse_amount(const char *text, struct amount *out);
bool parse_duration(const char *text, unsigned *out);
int config_load(const char *path, bool required, struct config *config);

/* proc.c */
int read_meminfo(const struct env *env, struct meminfo *out);
int read_swaps(const struct env *env, struct swapdev *devs, int max);
void sort_by_priority(struct swapdev *devs, int count);
uint64_t swap_used(const struct swapdev *devs, int count);
int read_swappers(const struct env *env, struct swappers *out);
int discard_flags(const char *options);
int swapon_flags(const struct env *env, const struct swapdev *dev);
void swapon_command(const char *path, int flags, char *buf, size_t len);

/* sys.c: the only code that changes anything. The unit tests replace it. */
enum cycle {
    CYCLE_DONE,        /* emptied and turned on again */
    CYCLE_STOPPED,     /* available RAM reached the floor; the device stayed on */
    CYCLE_INTERRUPTED, /* a signal came; the device stayed on */
    CYCLE_FAILED,      /* swapoff refused; the device stayed on */
};

bool sys_usable(const struct swapdev *dev, int *err);
enum cycle sys_cycle(const struct env *env, const struct swapdev *dev, int flags, uint64_t floor, int *err);
int sys_swapon(const char *path, int flags);

/* clean.c */
struct clean_result {
    uint64_t before, after; /* used swap */
    int cycled;             /* devices emptied */
    bool partial;           /* stopped at the reserve, or there was no room */
    bool interrupted;
    bool failed;
    bool lost;              /* lost_path is off and did not come back */
    char lost_path[PATH_LEN];
    int lost_flags;
};

struct estimate {
    uint64_t moved;      /* at most this much would move */
    bool partial;        /* not all of it */
    uint64_t room, step; /* when it stops: the RAM that can be used, and what the next step takes */
};

uint64_t clean_step(uint64_t dev_used, uint64_t loose, uint64_t biggest);
bool clean_must_stop(uint64_t available, uint64_t floor, uint64_t dev_used, uint64_t biggest);
void clean_estimate(const struct config *config, const struct meminfo *mem, const struct swapdev *devs, int count,
                    const struct swappers *swappers, struct estimate *out);
int clean_swap(const struct env *env, const struct config *config, bool dry_run, struct clean_result *result);

/* watch.c */
enum verdict {
    WAIT_RAM,     /* RAM use is at or above max_ram */
    WAIT_SWAP,    /* not enough in swap to bother */
    WAIT_SETTLE,  /* RAM use is low, but not for long enough yet */
    WAIT_BACKOFF, /* the last clean did not go through */
    GO,
};

struct watcher {
    bool calm;
    uint64_t calm_since;
    uint64_t not_before;
};

enum verdict watch_step(struct watcher *watcher, const struct config *config, const struct meminfo *mem,
                        uint64_t now);
int watch_loop(const struct env *env, const char *config_path, bool config_required, struct config *config,
               bool dry_run);

#endif
