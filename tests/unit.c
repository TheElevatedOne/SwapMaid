/*
 * Unit tests. The parsers and the clean logic are the real ones; src/sys.c, the only code that
 * changes anything, is replaced by a made-up machine whose /proc files live in a temp directory.
 */
#include "../src/swapmaid.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <unistd.h>

static int checks, failures;

#define CHECK(condition)                                                    \
    do {                                                                    \
        checks++;                                                           \
        if (!(condition)) {                                                 \
            failures++;                                                     \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);     \
        }                                                                   \
    } while (0)

/* ---- the made-up machine ---- */

static struct {
    char dir[256];
    struct meminfo mem;
    struct swapdev devs[8], gone;
    int count;
    struct {
        char name[16];
        uint64_t swap;
        int dev; /* the device its swap is in */
    } programs[16];
    int programs_count;
    int fail_off;        /* errno swapoff fails with */
    bool vanish;         /* the device does not come back after swapoff */
    int swapon_failures; /* this many sys_swapon() calls fail first */
    bool unusable;
    char log[1024];
} world;

static const char *const no_dirs[] = {NULL};
static char fstab_path[300];
static struct env env;

static void put(const char *name, const char *text) {
    char path[400];
    FILE *file;

    snprintf(path, sizeof path, "%s/%s", world.dir, name);
    file = fopen(path, "w");
    if (!file) {
        perror(path);
        exit(2);
    }
    fputs(text, file);
    fclose(file);
}

static void write_world(void) {
    char text[4096];
    uint64_t total = 0, free_swap = 0;
    int length;

    for (int i = 0; i < world.count; i++) {
        total += world.devs[i].size;
        free_swap += world.devs[i].size - world.devs[i].used;
    }
    snprintf(text, sizeof text,
             "MemTotal:       %llu kB\nMemFree:        1024 kB\nMemAvailable:   %llu kB\nSwapCached:     0 kB\n"
             "SwapTotal:      %llu kB\nSwapFree:       %llu kB\n",
             (unsigned long long)(world.mem.total / 1024), (unsigned long long)(world.mem.available / 1024),
             (unsigned long long)(total / 1024), (unsigned long long)(free_swap / 1024));
    put("meminfo", text);

    length = snprintf(text, sizeof text, "Filename\t\t\t\tType\t\tSize\t\tUsed\t\tPriority\n");
    for (int i = 0; i < world.count; i++) {
        for (const char *c = world.devs[i].path; *c; c++)
            length += snprintf(text + length, sizeof text - (size_t)length, *c == ' ' ? "\\040" : "%c", *c);
        length += snprintf(text + length, sizeof text - (size_t)length, "    %s\t%llu\t%llu\t%d\n",
                           world.devs[i].block ? "partition" : "file\t",
                           (unsigned long long)(world.devs[i].size / 1024),
                           (unsigned long long)(world.devs[i].used / 1024), world.devs[i].priority);
    }
    put("swaps", text);

    /* /proc/PID/status of every program, and of a kernel thread, which has no VmSwap line. */
    for (int i = 0; i < 16; i++) {
        char name[64];

        snprintf(name, sizeof name, "%d", 100 + i);
        snprintf(text, sizeof text, "%s/%s", world.dir, name);
        if (i >= world.programs_count) {
            snprintf(text, sizeof text, "%s/%s/status", world.dir, name);
            unlink(text);
            snprintf(text, sizeof text, "%s/%s", world.dir, name);
            rmdir(text);
            continue;
        }
        mkdir(text, 0700);
        snprintf(name, sizeof name, "%d/status", 100 + i);
        snprintf(text, sizeof text, "Name:\t%s\nUmask:\t0022\nState:\tS (sleeping)\nVmRSS:\t    2048 kB\n"
                                    "VmSwap:\t%8llu kB\nThreads:\t1\n",
                 world.programs[i].name, (unsigned long long)(world.programs[i].swap / 1024));
        put(name, text);
    }
    snprintf(text, sizeof text, "%s/2", world.dir);
    mkdir(text, 0700);
    put("2/status", "Name:\tkthreadd\nState:\tS (sleeping)\nThreads:\t1\n");
}

static void machine(uint64_t ram, uint64_t available) {
    world.mem = (struct meminfo){ram, available, 0, 0};
    world.count = 0;
    world.programs_count = 0;
    world.fail_off = 0;
    world.vanish = false;
    world.swapon_failures = 0;
    world.unusable = false;
    world.log[0] = '\0';
    stop_requested = 0;
    write_world();
}

static void add_swap(const char *path, bool block, uint64_t size, uint64_t used, int priority) {
    struct swapdev *dev = &world.devs[world.count++];

    memset(dev, 0, sizeof *dev);
    strcpy(dev->path, path);
    dev->block = block;
    dev->size = size;
    dev->used = used;
    dev->priority = priority;
    write_world();
}

/* A program with this much in the swap device that was added last. */
static void add_program(const char *name, uint64_t swap) {
    strcpy(world.programs[world.programs_count].name, name);
    world.programs[world.programs_count].swap = swap;
    world.programs[world.programs_count].dev = world.count - 1;
    world.programs_count++;
    write_world();
}

static void record(const char *what, const char *path, int flags) {
    size_t length = strlen(world.log);

    snprintf(world.log + length, sizeof world.log - length, "%s:%s:%x ", what, path, (unsigned)flags);
}

bool sys_usable(const struct swapdev *dev, int *err) {
    (void)dev;
    if (world.unusable)
        *err = EROFS;
    return !world.unusable;
}

int sys_swapon(const char *path, int flags) {
    record("on", path, flags);
    if (world.swapon_failures != 0) {
        world.swapon_failures--;
        return EPERM;
    }
    if (strcmp(world.gone.path, path) == 0) {
        world.devs[world.count++] = world.gone;
        world.gone.path[0] = '\0';
        write_world();
    }
    return 0;
}

static void take(uint64_t *from, uint64_t amount) {
    *from -= amount;
    world.mem.available = world.mem.available > amount ? world.mem.available - amount : 0;
}

/*
 * swapoff as the kernel does it: first everything that belongs to no program, then one program
 * after the other, and it only looks for the signal between two programs. The signal comes
 * when the real clean_must_stop() says so.
 */
enum cycle sys_cycle(const struct env *unused, const struct swapdev *dev, int flags, uint64_t floor, int *err) {
    struct swapdev *found = NULL;
    uint64_t owned = 0;
    int index = -1;

    (void)unused;
    record("cycle", dev->path, flags);
    for (int i = 0; i < world.count; i++) {
        if (strcmp(world.devs[i].path, dev->path) == 0) {
            found = &world.devs[i];
            index = i;
        }
    }
    if (!found || world.fail_off) {
        *err = found ? world.fail_off : ENOENT;
        return CYCLE_FAILED;
    }
    for (int i = 0; i < world.programs_count; i++)
        if (world.programs[i].dev == index)
            owned += world.programs[i].swap;
    take(&found->used, found->used - owned);
    for (int i = 0; i < world.programs_count; i++) {
        uint64_t biggest = 0;

        if (world.programs[i].dev != index)
            continue;
        for (int j = 0; j < world.programs_count; j++)
            if (world.programs[j].swap > biggest)
                biggest = world.programs[j].swap;
        if (clean_must_stop(world.mem.available, floor, found->used, biggest)) {
            write_world();
            return CYCLE_STOPPED;
        }
        take(&found->used, world.programs[i].swap);
        world.programs[i].swap = 0;
    }
    if (world.vanish) {
        world.gone = *found;
        *found = world.devs[--world.count];
    }
    write_world();
    return CYCLE_DONE;
}

/* ---- tests ---- */

static void test_amounts(void) {
    struct amount amount;
    unsigned seconds;

    CHECK(parse_amount("4G", &amount) && !amount.percent && amount.value == 4 * GIB);
    CHECK(parse_amount("4GB", &amount) && amount.value == 4 * GIB);
    CHECK(parse_amount(" 4 GiB ", &amount) == false); /* the caller trims */
    CHECK(parse_amount("4 gib", &amount) && amount.value == 4 * GIB);
    CHECK(parse_amount("512M", &amount) && amount.value == 512 * MIB);
    CHECK(parse_amount("1.5G", &amount) && amount.value == GIB + 512 * MIB);
    CHECK(parse_amount("100K", &amount) && amount.value == 102400);
    CHECK(parse_amount("50%", &amount) && amount.percent && amount.value == 50);
    CHECK(parse_amount("0", &amount) && !amount.percent && amount.value == 0);
    CHECK(!parse_amount("4", &amount));
    CHECK(!parse_amount("101%", &amount));
    CHECK(!parse_amount("1.5%", &amount));
    CHECK(!parse_amount("", &amount));
    CHECK(!parse_amount("G", &amount));
    CHECK(!parse_amount("-1G", &amount));
    CHECK(!parse_amount("4X", &amount));
    CHECK(!parse_amount("99999999999999999999G", &amount));
    CHECK(!parse_amount("99999999999T", &amount));

    CHECK(parse_duration("60", &seconds) && seconds == 60);
    CHECK(parse_duration("60s", &seconds) && seconds == 60);
    CHECK(parse_duration("2m", &seconds) && seconds == 120);
    CHECK(parse_duration("1h", &seconds) && seconds == 3600);
    CHECK(parse_duration("0", &seconds) && seconds == 0);
    CHECK(!parse_duration("", &seconds));
    CHECK(!parse_duration("1d", &seconds));
    CHECK(!parse_duration("-5", &seconds));
    CHECK(!parse_duration("999h", &seconds));

    CHECK(amount_of((struct amount){true, 50}, 32 * GIB) == 16 * GIB);
    CHECK(amount_of((struct amount){true, 10}, 1000) == 100);
    CHECK(amount_of((struct amount){false, 123}, 32 * GIB) == 123);
    CHECK(strcmp(size_text(7 * GIB + 512 * MIB), "7.5 GiB") == 0);
    CHECK(strcmp(size_text(512 * MIB), "512 MiB") == 0);
    CHECK(strcmp(size_text(0), "0 B") == 0);
    CHECK(percent_of(1, 2) == 50 && percent_of(5, 0) == 0);
}

static void test_config(void) {
    struct config config;
    char path[400];

    snprintf(path, sizeof path, "%s/conf", world.dir);
    config_defaults(&config);
    CHECK(config.min_swap.value == 4 * GIB && config.max_ram.percent && config.max_ram.value == 50);
    CHECK(config.reserve.value == 10 && config.settle == 60 && config.interval == 10);

    put("conf", "# comment\n\nmin_swap = 2G   # trailing\nmax_ram=40%\n  settle = 2m\ninterval = 5\nreserve = 1G\n");
    CHECK(config_load(path, true, &config) == 0);
    CHECK(config.min_swap.value == 2 * GIB && config.max_ram.value == 40 && config.settle == 120);
    CHECK(config.interval == 5 && !config.reserve.percent && config.reserve.value == GIB);

    /* A bad file changes nothing. */
    put("conf", "min_swap = 8G\nmax_ram = lots\n");
    CHECK(config_load(path, true, &config) == -1);
    CHECK(config.min_swap.value == 2 * GIB);
    put("conf", "speed = 9000\n");
    CHECK(config_load(path, true, &config) == -1);
    put("conf", "min_swap 4G\n");
    CHECK(config_load(path, true, &config) == -1);
    put("conf", "interval = 0\n");
    CHECK(config_load(path, true, &config) == -1);
    put("conf", "reserve = 95%\n");
    CHECK(config_load(path, true, &config) == -1);
    put("conf", "max_ram = 0%\n");
    CHECK(config_load(path, true, &config) == -1);

    /* Settings that are left out go back to the defaults. */
    put("conf", "settle = 5s\n");
    CHECK(config_load(path, true, &config) == 0 && config.min_swap.value == 4 * GIB && config.settle == 5);

    unlink(path);
    CHECK(config_load(path, false, &config) == 0);
    CHECK(config_load(path, true, &config) == -1);
}

static void test_proc(void) {
    struct swapdev devs[MAX_SWAPS];
    struct meminfo mem;
    char name[400];

    machine(32 * GIB, 14 * GIB);
    add_swap("/dev/nvme0n1p3", true, 8 * GIB, 7 * GIB + 512 * MIB, -2);
    add_swap("/swap file", false, 2 * GIB, 0, 5);
    add_swap("/dev/zram0", true, 4 * GIB, GIB, 100);

    CHECK(read_meminfo(&env, &mem) == 0);
    CHECK(mem.total == 32 * GIB && mem.available == 14 * GIB);
    CHECK(mem.swap_total == 14 * GIB && mem.swap_total - mem.swap_free == 8 * GIB + 512 * MIB);

    CHECK(read_swaps(&env, devs, MAX_SWAPS) == 3);
    CHECK(strcmp(devs[0].path, "/dev/nvme0n1p3") == 0 && devs[0].block && devs[0].priority == -2);
    CHECK(devs[0].size == 8 * GIB && devs[0].used == 7 * GIB + 512 * MIB);
    CHECK(strcmp(devs[1].path, "/swap file") == 0 && !devs[1].block && devs[1].priority == 5);
    CHECK(swap_used(devs, 3) == 8 * GIB + 512 * MIB);
    CHECK(read_swaps(&env, devs, 2) == 2);

    sort_by_priority(devs, 3);
    CHECK(read_swaps(&env, devs, MAX_SWAPS) == 3);
    sort_by_priority(devs, 3);
    CHECK(devs[0].priority == 100 && devs[1].priority == 5 && devs[2].priority == -2);

    /* The exact text of a real /proc/swaps. */
    put("swaps", "Filename\t\t\t\tType\t\tSize\t\tUsed\t\tPriority\n"
                 "/dev/nvme0n1p3                          partition\t8388604\t\t7864320\t\t-1\n"
                 "/var/swap\\040one                         file\t\t1048572\t\t0\t\t-2\n");
    CHECK(read_swaps(&env, devs, MAX_SWAPS) == 2);
    CHECK(devs[0].block && devs[0].size == 8388604ULL * 1024 && devs[0].used == 7864320ULL * 1024);
    CHECK(strcmp(devs[1].path, "/var/swap one") == 0 && !devs[1].block && devs[1].priority == -2);

    put("swaps", "Filename\t\t\t\tType\t\tSize\t\tUsed\t\tPriority\n");
    CHECK(read_swaps(&env, devs, MAX_SWAPS) == 0);

    put("meminfo", "MemTotal: 100 kB\nSwapTotal: 0 kB\nSwapFree: 0 kB\n");
    CHECK(read_meminfo(&env, &mem) == -1);
    snprintf(name, sizeof name, "%s/meminfo", world.dir);
    unlink(name);
    CHECK(read_meminfo(&env, &mem) == -1);
}

static void test_flags(void) {
    struct swapdev dev;
    char units[400], text[1024], command[PATH_LEN + 64];
    const char *dirs[] = {units, NULL};
    struct env with_units = env;
    int prefer5 = SWAP_FLAG_PREFER | 5;

    CHECK(discard_flags("defaults") == 0);
    CHECK(discard_flags("") == 0);
    CHECK(discard_flags("defaults,discard,pri=5") == SWAP_FLAG_DISCARD);
    CHECK(discard_flags("discard=once") == (SWAP_FLAG_DISCARD | 0x20000));
    CHECK(discard_flags("pri=1,discard=pages") == (SWAP_FLAG_DISCARD | 0x40000));
    CHECK(discard_flags("discard,nodiscard") == 0);
    CHECK(discard_flags("nodiscards,xdiscard") == 0);

    /* A device that is not in fstab: the priority only. */
    memset(&dev, 0, sizeof dev);
    strcpy(dev.path, "/dev/does-not-exist");
    dev.priority = -2;
    CHECK(swapon_flags(&env, &dev) == 0);
    dev.priority = 5;
    CHECK(swapon_flags(&env, &dev) == prefer5);
    dev.priority = 0;
    CHECK(swapon_flags(&env, &dev) == SWAP_FLAG_PREFER);
    dev.priority = 32767;
    CHECK(swapon_flags(&env, &dev) == (SWAP_FLAG_PREFER | 32767));

    /* A swap file that fstab knows. */
    put("swapfile", "x");
    put("other", "x");
    snprintf(dev.path, sizeof dev.path, "%s/swapfile", world.dir);
    dev.priority = 5;
    snprintf(text, sizeof text, "# fstab\n/dev/nothing none swap discard 0 0\n%s/other none swap discard=pages 0 0\n"
                                "%s/swapfile none swap defaults,discard=once,pri=5 0 0\n",
             world.dir, world.dir);
    put("fstab", text);
    CHECK(swapon_flags(&env, &dev) == (prefer5 | SWAP_FLAG_DISCARD | 0x20000));
    swapon_command(dev.path, swapon_flags(&env, &dev), command, sizeof command);
    snprintf(text, sizeof text, "swapon -p 5 --discard=once '%s/swapfile'", world.dir);
    CHECK(strcmp(command, text) == 0);
    swapon_command("/dev/sda2", 0, command, sizeof command);
    CHECK(strcmp(command, "swapon '/dev/sda2'") == 0);

    /* Not a swap line: ignored. */
    snprintf(text, sizeof text, "%s/swapfile /mnt ext4 discard 0 0\n", world.dir);
    put("fstab", text);
    CHECK(swapon_flags(&env, &dev) == prefer5);

    /* One that only a systemd unit knows. */
    snprintf(units, sizeof units, "%s/units", world.dir);
    mkdir(units, 0700);
    snprintf(text, sizeof text, "[Unit]\nDescription=x\n\n[Swap]\nWhat=%s/swapfile\nPriority=5\nOptions=discard\n",
             world.dir);
    put("units/dev-test.swap", text);
    put("units/other.service", text);
    with_units.unit_dirs = dirs;
    CHECK(swapon_flags(&with_units, &dev) == (prefer5 | SWAP_FLAG_DISCARD));
    snprintf(dev.path, sizeof dev.path, "%s/other", world.dir);
    CHECK(swapon_flags(&with_units, &dev) == prefer5);

    snprintf(text, sizeof text, "%s/units/dev-test.swap", world.dir);
    unlink(text);
    snprintf(text, sizeof text, "%s/units/other.service", world.dir);
    unlink(text);
    rmdir(units);
    put("fstab", "");
}

static void test_watch(void) {
    struct config config;
    struct watcher watcher = {0};
    struct meminfo busy = {32 * GIB, 12 * GIB, 8 * GIB, GIB};      /* 62% RAM, 7 GiB in swap */
    struct meminfo calm = {32 * GIB, 20 * GIB, 8 * GIB, GIB};      /* 37% RAM, 7 GiB in swap */
    struct meminfo empty = {32 * GIB, 20 * GIB, 8 * GIB, 6 * GIB}; /* 37% RAM, 2 GiB in swap */
    struct meminfo edge = {32 * GIB, 16 * GIB, 8 * GIB, 4 * GIB};  /* exactly 50% and exactly 4 GiB */

    config_defaults(&config);
    CHECK(watch_step(&watcher, &config, &busy, 1000) == WAIT_RAM);
    CHECK(watch_step(&watcher, &config, &calm, 1010) == WAIT_SETTLE);
    CHECK(watch_step(&watcher, &config, &calm, 1069) == WAIT_SETTLE);
    CHECK(watch_step(&watcher, &config, &calm, 1070) == GO);
    /* One look above the limit starts the wait again. */
    CHECK(watch_step(&watcher, &config, &busy, 1080) == WAIT_RAM);
    CHECK(watch_step(&watcher, &config, &calm, 1090) == WAIT_SETTLE);
    CHECK(watch_step(&watcher, &config, &calm, 1149) == WAIT_SETTLE);
    CHECK(watch_step(&watcher, &config, &calm, 1150) == GO);
    /* Little in swap: nothing to do, but the calm time keeps counting. */
    CHECK(watch_step(&watcher, &config, &empty, 1160) == WAIT_SWAP);
    CHECK(watch_step(&watcher, &config, &calm, 1170) == GO);
    /* "More than 4 GiB" and "under half" are both strict. */
    CHECK(watch_step(&watcher, &config, &edge, 1180) == WAIT_RAM);
    edge.available = 17 * GIB;
    CHECK(watch_step(&watcher, &config, &edge, 1190) == WAIT_SWAP);
    /* After a clean that did not go through. */
    watcher.not_before = 2000;
    CHECK(watch_step(&watcher, &config, &calm, 1300) == WAIT_BACKOFF);
    CHECK(watch_step(&watcher, &config, &calm, 2000) == GO);
    /* Sizes instead of percentages, and no settle time. */
    config.max_ram = (struct amount){false, 8 * GIB};
    config.min_swap = (struct amount){true, 50};
    config.settle = 0;
    watcher = (struct watcher){0};
    CHECK(watch_step(&watcher, &config, &calm, 10) == WAIT_RAM);
    calm.available = 25 * GIB;
    CHECK(watch_step(&watcher, &config, &calm, 20) == GO);
    calm.swap_free = 4 * GIB;
    CHECK(watch_step(&watcher, &config, &calm, 30) == WAIT_SWAP);
}

static void test_steps(void) {
    struct swappers swappers;

    /* All that is left fits: go on, however big the programs are. */
    CHECK(clean_step(GIB, 0, 4 * GIB) == GIB);
    CHECK(!clean_must_stop(3 * GIB, GIB, GIB, 4 * GIB));
    CHECK(!clean_must_stop(2 * GIB, GIB, GIB, 4 * GIB));
    CHECK(clean_must_stop(2 * GIB - 1, GIB, GIB, 4 * GIB));
    /* It does not all fit: the biggest program has to, with some to spare. */
    CHECK(clean_step(8 * GIB, 0, 2 * GIB) == 2 * GIB + SLACK);
    CHECK(clean_step(8 * GIB, GIB, 2 * GIB) == 3 * GIB + SLACK);
    CHECK(!clean_must_stop(4 * GIB, GIB, 8 * GIB, 2 * GIB));
    CHECK(!clean_must_stop(3 * GIB + SLACK, GIB, 8 * GIB, 2 * GIB));
    CHECK(clean_must_stop(3 * GIB + SLACK - 1, GIB, 8 * GIB, 2 * GIB));
    /* Under the floor already. */
    CHECK(clean_must_stop(GIB / 2, GIB, 8 * GIB, 0));
    /* Nothing left: never. */
    CHECK(!clean_must_stop(0, GIB, 0, 2 * GIB));

    machine(8 * GIB, 5 * GIB);
    add_swap("/dev/sda2", true, 16 * GIB, 6 * GIB, -2);
    CHECK(read_swappers(&env, &swappers) == 0 && swappers.sum == 0 && swappers.biggest == 0);
    add_program("small", 512 * MIB);
    add_program("Web Content", 2 * GIB);
    add_program("other", GIB);
    CHECK(read_swappers(&env, &swappers) == 0);
    CHECK(swappers.sum == 3 * GIB + 512 * MIB && swappers.biggest == 2 * GIB);
    CHECK(swappers.pid == 101 && strcmp(swappers.name, "Web Content") == 0);
}

static void test_clean(void) {
    struct config config;
    struct clean_result result;
    struct swapdev devs[MAX_SWAPS];
    struct swappers swappers;
    struct estimate estimate;
    struct meminfo mem;
    uint64_t reserve8 = 0;

    config_defaults(&config);
    reserve8 = amount_of(config.reserve, 8 * GIB);

    /* It all fits: this machine as it is. */
    machine(31 * GIB, 14 * GIB);
    add_swap("/dev/nvme0n1p3", true, 8 * GIB, 7 * GIB + 512 * MIB, -1);
    add_program("firefox", 3 * GIB);
    add_program("clangd", GIB);
    CHECK(clean_swap(&env, &config, false, &result) == RC_OK);
    CHECK(result.before == 7 * GIB + 512 * MIB && result.after == 0 && result.cycled == 1 && !result.partial);
    CHECK(strcmp(world.log, "cycle:/dev/nvme0n1p3:0 ") == 0);
    CHECK(world.mem.available == 6 * GIB + 512 * MIB);

    /* Nothing in swap, and no swap at all. */
    world.log[0] = '\0';
    CHECK(clean_swap(&env, &config, false, &result) == RC_OK && world.log[0] == '\0');
    machine(31 * GIB, 14 * GIB);
    CHECK(clean_swap(&env, &config, false, &result) == RC_OK && world.log[0] == '\0');

    /* Swap bigger than the RAM with little in it: its size does not matter. */
    machine(16 * GIB, 10 * GIB);
    add_swap("/dev/sda2", true, 64 * GIB, 2 * GIB, -2);
    add_program("one", 2 * GIB);
    CHECK(clean_swap(&env, &config, false, &result) == RC_OK && result.after == 0);

    /* More in swap than RAM has room for: whole programs come back while the biggest still fits. */
    machine(8 * GIB, 5 * GIB);
    add_swap("/dev/sda2", true, 16 * GIB, 6 * GIB, -2);
    add_program("a", 2 * GIB);
    add_program("b", GIB);
    add_program("c", GIB);
    add_program("d", 2 * GIB);
    read_meminfo(&env, &mem);
    read_swaps(&env, devs, MAX_SWAPS);
    read_swappers(&env, &swappers);
    clean_estimate(&config, &mem, devs, 1, &swappers, &estimate);
    CHECK(estimate.partial && estimate.moved == 5 * GIB - reserve8);
    CHECK(clean_swap(&env, &config, false, &result) == RC_PARTIAL);
    CHECK(result.partial && result.cycled == 0 && !result.lost && world.count == 1);
    /* a and b came back; c would fit, but d, the biggest one left, would not. */
    CHECK(result.after == 3 * GIB && world.mem.available == 2 * GIB);
    CHECK(world.mem.available >= reserve8);
    /* Again right away: no room for the next step, so nothing is touched. */
    world.log[0] = '\0';
    CHECK(clean_swap(&env, &config, false, &result) == RC_PARTIAL && world.log[0] == '\0');
    CHECK(result.after == result.before);
    read_meminfo(&env, &mem);
    read_swaps(&env, devs, MAX_SWAPS);
    read_swappers(&env, &swappers);
    clean_estimate(&config, &mem, devs, 1, &swappers, &estimate);
    CHECK(estimate.partial && estimate.moved == 0 && estimate.step == 2 * GIB + SLACK);
    CHECK(estimate.room == 2 * GIB - reserve8);

    /* One program has more in swap than there is room: it cannot come back in part, so nothing does. */
    machine(8 * GIB, 5 * GIB);
    add_swap("/dev/sda2", true, 16 * GIB, 6 * GIB, -2);
    add_program("huge", 6 * GIB);
    CHECK(clean_swap(&env, &config, false, &result) == RC_PARTIAL && world.log[0] == '\0');
    CHECK(world.mem.available == 5 * GIB);

    /* Shared memory in swap belongs to no program and comes back first, in one piece. */
    machine(8 * GIB, 5 * GIB);
    add_swap("/dev/sda2", true, 16 * GIB, 6 * GIB, -2);
    CHECK(clean_swap(&env, &config, false, &result) == RC_PARTIAL && world.log[0] == '\0');
    add_program("a", GIB);
    add_program("b", GIB);
    add_program("c", GIB);
    add_program("d", GIB);
    CHECK(clean_swap(&env, &config, false, &result) == RC_PARTIAL && world.log[0] != '\0');
    /* 2 GiB of shared memory, then a and b. */
    CHECK(result.after == 2 * GIB && world.mem.available == GIB && world.mem.available >= reserve8);

    /* More used swap than the whole RAM. */
    machine(4 * GIB, 3 * GIB);
    add_swap("/dev/sda2", true, 32 * GIB, 20 * GIB, -2);
    for (int i = 0; i < 10; i++)
        add_program("worker", 2 * GIB);
    CHECK(clean_swap(&env, &config, false, &result) == RC_PARTIAL && world.count == 1);
    CHECK(result.after == 18 * GIB && world.mem.available == GIB);
    CHECK(world.mem.available >= amount_of(config.reserve, 4 * GIB));

    /* A reserve given as a size. */
    config.reserve = (struct amount){false, 2 * GIB};
    machine(8 * GIB, 5 * GIB);
    add_swap("/dev/sda2", true, 16 * GIB, 6 * GIB, -2);
    for (int i = 0; i < 6; i++)
        add_program("worker", GIB);
    CHECK(clean_swap(&env, &config, false, &result) == RC_PARTIAL && world.mem.available >= 2 * GIB);
    CHECK(result.after == 4 * GIB);
    config_defaults(&config);

    /* Several devices: highest priority first, each back with its own priority. */
    machine(32 * GIB, 20 * GIB);
    add_swap("/swapfile", false, 4 * GIB, GIB, 5);
    add_swap("/dev/zram0", true, 4 * GIB, 2 * GIB, 100);
    add_swap("/dev/sdb1", true, 4 * GIB, 0, 7);
    CHECK(clean_swap(&env, &config, false, &result) == RC_OK && result.cycled == 2);
    CHECK(strcmp(world.log, "cycle:/dev/zram0:8064 cycle:/swapfile:8005 ") == 0);

    /* Two devices, room for the first and part of the second. */
    machine(16 * GIB, 6 * GIB);
    add_swap("/dev/a", true, 8 * GIB, 2 * GIB, 10);
    add_program("a1", GIB);
    add_program("a2", GIB);
    add_swap("/dev/b", true, 8 * GIB, 5 * GIB, 5);
    for (int i = 0; i < 5; i++)
        add_program("b", GIB);
    CHECK(clean_swap(&env, &config, false, &result) == RC_PARTIAL && result.cycled == 1);
    CHECK(world.devs[0].used == 0 && world.devs[1].used == 3 * GIB);
    CHECK(world.mem.available >= amount_of(config.reserve, 16 * GIB));

    /* Default priorities: an emptied device goes to the back, so the ones after it follow. */
    machine(32 * GIB, 20 * GIB);
    add_swap("/dev/a", true, 4 * GIB, GIB, -2);
    add_swap("/dev/b", true, 4 * GIB, 0, -3);
    add_swap("/dev/c", true, 4 * GIB, 0, 5);
    CHECK(clean_swap(&env, &config, false, &result) == RC_OK);
    CHECK(strcmp(world.log, "cycle:/dev/a:0 cycle:/dev/b:0 ") == 0);
    /* ... but an empty one in front stays where it is. */
    machine(32 * GIB, 20 * GIB);
    add_swap("/dev/a", true, 4 * GIB, 0, -2);
    add_swap("/dev/b", true, 4 * GIB, GIB, -3);
    CHECK(clean_swap(&env, &config, false, &result) == RC_OK);
    CHECK(strcmp(world.log, "cycle:/dev/b:0 ") == 0);

    /* The device is off after its turn: it is turned on here. */
    machine(32 * GIB, 20 * GIB);
    add_swap("/dev/a", true, 4 * GIB, GIB, 3);
    world.vanish = true;
    world.swapon_failures = 2;
    CHECK(clean_swap(&env, &config, false, &result) == RC_OK && !result.lost && world.count == 1);
    CHECK(strcmp(world.log, "cycle:/dev/a:8003 on:/dev/a:8003 on:/dev/a:8003 on:/dev/a:8003 ") == 0);
    /* ... and when that does not work either, it says so and stops. */
    machine(32 * GIB, 20 * GIB);
    add_swap("/dev/a", true, 4 * GIB, GIB, 3);
    add_swap("/dev/b", true, 4 * GIB, GIB, 2);
    world.vanish = true;
    world.swapon_failures = -1;
    CHECK(clean_swap(&env, &config, false, &result) == RC_SWAP_OFF && result.lost);
    CHECK(strcmp(result.lost_path, "/dev/a") == 0 && result.lost_flags == (SWAP_FLAG_PREFER | 3));
    CHECK(strstr(world.log, "/dev/b") == NULL);

    /* swapoff refuses. */
    machine(32 * GIB, 20 * GIB);
    add_swap("/dev/a", true, 4 * GIB, GIB, -2);
    world.fail_off = ENOMEM;
    CHECK(clean_swap(&env, &config, false, &result) == RC_ERROR && result.failed && world.count == 1);
    CHECK(result.after == GIB);

    /* A device that could not be turned on again from here is not turned off. */
    machine(32 * GIB, 20 * GIB);
    add_swap("/swapfile", false, 4 * GIB, GIB, -2);
    world.unusable = true;
    CHECK(clean_swap(&env, &config, false, &result) == RC_ERROR && world.log[0] == '\0');

    /* Told to stop before it starts. */
    machine(32 * GIB, 20 * GIB);
    add_swap("/dev/a", true, 4 * GIB, GIB, -2);
    stop_requested = 1;
    CHECK(clean_swap(&env, &config, false, &result) == RC_PARTIAL && result.interrupted && world.log[0] == '\0');
    stop_requested = 0;

    /* A dry run calls nothing; for a partial clean it gives the most that could move. */
    machine(8 * GIB, 5 * GIB);
    add_swap("/dev/sda2", true, 16 * GIB, 6 * GIB, -2);
    for (int i = 0; i < 6; i++)
        add_program("worker", GIB);
    CHECK(clean_swap(&env, &config, true, &result) == RC_PARTIAL && world.log[0] == '\0');
    CHECK(result.after == 6 * GIB - (5 * GIB - reserve8));
    CHECK(world.mem.available == 5 * GIB && world.devs[0].used == 6 * GIB);
    machine(31 * GIB, 14 * GIB);
    add_swap("/dev/nvme0n1p3", true, 8 * GIB, 7 * GIB, -1);
    CHECK(clean_swap(&env, &config, true, &result) == RC_OK && result.after == 0 && world.log[0] == '\0');
    machine(8 * GIB, 5 * GIB);
}

int main(void) {
    const char *tmp = getenv("TMPDIR");
    char path[400];

    snprintf(world.dir, sizeof world.dir, "%s/swapmaid-unit-XXXXXX", tmp && *tmp ? tmp : "/tmp");
    if (!mkdtemp(world.dir)) {
        perror(world.dir);
        return 2;
    }
    snprintf(fstab_path, sizeof fstab_path, "%s/fstab", world.dir);
    env = (struct env){world.dir, fstab_path, no_dirs};
    quiet = true;
    /* The error messages are expected here; only the checks speak. */
    if (!freopen("/dev/null", "w", stderr))
        return 2;

    put("fstab", "");
    test_amounts();
    test_config();
    test_proc();
    test_flags();
    test_watch();
    test_steps();
    test_clean();

    for (const char *const *name = (const char *const[]){"meminfo", "swaps", "fstab", "conf", "swapfile", "other", NULL};
         *name; name++) {
        snprintf(path, sizeof path, "%s/%s", world.dir, *name);
        unlink(path);
    }
    snprintf(path, sizeof path, "%s/2/status", world.dir);
    unlink(path);
    snprintf(path, sizeof path, "%s/2", world.dir);
    rmdir(path);
    if (rmdir(world.dir) != 0)
        printf("note: %s was not removed\n", world.dir);
    printf("unit: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
