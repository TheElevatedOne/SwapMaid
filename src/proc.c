#include "swapmaid.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <mntent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/swap.h>

#ifndef SWAP_FLAG_DISCARD_ONCE
#define SWAP_FLAG_DISCARD_ONCE 0x20000
#endif
#ifndef SWAP_FLAG_DISCARD_PAGES
#define SWAP_FLAG_DISCARD_PAGES 0x40000
#endif

int read_meminfo(const struct env *env, struct meminfo *out) {
    char path[PATH_LEN], line[256];
    unsigned long long total = 0, available = 0, swap_total = 0, swap_free = 0, kb;
    unsigned seen = 0;
    FILE *file;

    snprintf(path, sizeof path, "%s/meminfo", env->proc);
    if (!(file = fopen(path, "re"))) {
        complain("%s: %s", path, strerror(errno));
        return -1;
    }
    while (fgets(line, sizeof line, file)) {
        if (sscanf(line, "MemTotal: %llu kB", &kb) == 1) {
            total = kb;
            seen |= 1;
        } else if (sscanf(line, "MemAvailable: %llu kB", &kb) == 1) {
            available = kb;
            seen |= 2;
        } else if (sscanf(line, "SwapTotal: %llu kB", &kb) == 1) {
            swap_total = kb;
            seen |= 4;
        } else if (sscanf(line, "SwapFree: %llu kB", &kb) == 1) {
            swap_free = kb;
            seen |= 8;
        }
    }
    fclose(file);
    if (seen != 15 || total == 0) {
        complain("%s: MemTotal, MemAvailable, SwapTotal or SwapFree is missing", path);
        return -1;
    }
    if (available > total)
        available = total;
    if (swap_free > swap_total)
        swap_free = swap_total;
    out->total = total * 1024;
    out->available = available * 1024;
    out->swap_total = swap_total * 1024;
    out->swap_free = swap_free * 1024;
    return 0;
}

/* The kernel writes a space in a file name as \040, and so on. */
static void unescape(char *text) {
    char *out = text;

    for (const char *in = text; *in;) {
        if (in[0] == '\\' && in[1] >= '0' && in[1] <= '3' && in[2] >= '0' && in[2] <= '7' && in[3] >= '0' &&
            in[3] <= '7') {
            *out++ = (char)(((in[1] - '0') << 6) | ((in[2] - '0') << 3) | (in[3] - '0'));
            in += 4;
        } else {
            *out++ = *in++;
        }
    }
    *out = '\0';
}

/* Returns the number of active swap devices, or -1 after saying what is wrong. */
int read_swaps(const struct env *env, struct swapdev *devs, int max) {
    static char line[PATH_LEN * 4 + 256];
    char path[PATH_LEN];
    int count = 0;
    FILE *file;

    snprintf(path, sizeof path, "%s/swaps", env->proc);
    if (!(file = fopen(path, "re"))) {
        complain("%s: %s", path, strerror(errno));
        return -1;
    }
    while (count < max && fgets(line, sizeof line, file)) {
        char type[32];
        unsigned long long size, used;
        int priority;
        size_t length;
        char *rest;

        /* The header line is the only one that does not start with a path. */
        if (line[0] != '/')
            continue;
        rest = line + strcspn(line, " \t\n");
        if (*rest == '\0')
            continue;
        *rest++ = '\0';
        if (sscanf(rest, " %31s %llu %llu %d", type, &size, &used, &priority) != 4)
            continue;
        unescape(line);
        length = strlen(line);
        if (length >= sizeof devs[count].path)
            continue;
        memcpy(devs[count].path, line, length + 1);
        devs[count].block = strcmp(type, "partition") == 0;
        devs[count].size = size * 1024;
        devs[count].used = used * 1024;
        devs[count].priority = priority;
        count++;
    }
    fclose(file);
    return count;
}

/* Highest priority first, the way the kernel fills them. Equal ones keep their order. */
void sort_by_priority(struct swapdev *devs, int count) {
    for (int i = 1; i < count; i++) {
        struct swapdev moved = devs[i];
        int j = i;

        for (; j > 0 && devs[j - 1].priority < moved.priority; j--)
            devs[j] = devs[j - 1];
        devs[j] = moved;
    }
}

uint64_t swap_used(const struct swapdev *devs, int count) {
    uint64_t used = 0;

    for (int i = 0; i < count; i++)
        used += devs[i].used;
    return used;
}

/*
 * How much each program has in swap. swapoff(2) brings memory back one program at a time and
 * cannot be stopped in the middle of one, so the biggest of them is the size of a step.
 */
int read_swappers(const struct env *env, struct swappers *out) {
    DIR *list = opendir(env->proc);
    struct dirent *entry;

    memset(out, 0, sizeof *out);
    if (!list) {
        complain("%s: %s", env->proc, strerror(errno));
        return -1;
    }
    while ((entry = readdir(list))) {
        char path[PATH_LEN], line[256], name[sizeof out->name] = "";
        unsigned long long kb = 0;
        FILE *file;

        if (!isdigit((unsigned char)entry->d_name[0]))
            continue;
        if (snprintf(path, sizeof path, "%s/%s/status", env->proc, entry->d_name) >= (int)sizeof path)
            continue;
        if (!(file = fopen(path, "re")))
            continue; /* it is gone already */
        while (fgets(line, sizeof line, file)) {
            if (strncmp(line, "Name:", 5) == 0)
                sscanf(line + 5, " %31[^\n]", name);
            else if (sscanf(line, "VmSwap: %llu kB", &kb) == 1)
                break;
        }
        fclose(file);
        out->sum += kb * 1024;
        if (kb * 1024 > out->biggest) {
            out->biggest = kb * 1024;
            out->pid = atoi(entry->d_name);
            memcpy(out->name, name, sizeof out->name);
        }
    }
    closedir(list);
    return 0;
}

/* The discard policy in a list of swap options such as "defaults,discard=once,pri=5". */
int discard_flags(const char *options) {
    int flags = 0;

    while (*options) {
        size_t length = strcspn(options, ",");

        if (length == 7 && strncmp(options, "discard", 7) == 0)
            flags = SWAP_FLAG_DISCARD;
        else if (length == 12 && strncmp(options, "discard=once", 12) == 0)
            flags = SWAP_FLAG_DISCARD | SWAP_FLAG_DISCARD_ONCE;
        else if (length == 13 && strncmp(options, "discard=pages", 13) == 0)
            flags = SWAP_FLAG_DISCARD | SWAP_FLAG_DISCARD_PAGES;
        else if (length == 9 && strncmp(options, "nodiscard", 9) == 0)
            flags = 0;
        options += length;
        if (*options == ',')
            options++;
    }
    return flags;
}

static bool same_file(const char *path, const struct stat *wanted) {
    struct stat found;

    if (stat(path, &found) != 0)
        return false;
    if (S_ISBLK(found.st_mode) && S_ISBLK(wanted->st_mode))
        return found.st_rdev == wanted->st_rdev;
    if (S_ISREG(found.st_mode) && S_ISREG(wanted->st_mode))
        return found.st_dev == wanted->st_dev && found.st_ino == wanted->st_ino;
    return false;
}

/* Is the fstab entry "UUID=...", "LABEL=..." or a plain path this device? */
static bool spec_matches(const char *spec, const struct stat *wanted) {
    static const struct {
        const char *tag, *dir;
    } tags[] = {
        {"UUID=", "/dev/disk/by-uuid/"},
        {"LABEL=", "/dev/disk/by-label/"},
        {"PARTUUID=", "/dev/disk/by-partuuid/"},
        {"PARTLABEL=", "/dev/disk/by-partlabel/"},
    };
    char path[PATH_LEN];

    for (size_t i = 0; i < sizeof tags / sizeof tags[0]; i++) {
        size_t tag_length = strlen(tags[i].tag), length;
        const char *value;

        if (strncmp(spec, tags[i].tag, tag_length) != 0)
            continue;
        value = spec + tag_length;
        length = strlen(value);
        if (length >= 2 && (value[0] == '"' || value[0] == '\'') && value[length - 1] == value[0]) {
            value++;
            length -= 2;
        }
        if (length > 255)
            return false;
        snprintf(path, sizeof path, "%s%.*s", tags[i].dir, (int)length, value);
        if (same_file(path, wanted))
            return true;
        /* udev names UUIDs in lower case, fstab may not. */
        for (char *c = path + strlen(tags[i].dir); *c; c++)
            *c = (char)tolower((unsigned char)*c);
        return same_file(path, wanted);
    }
    return same_file(spec, wanted);
}

static bool fstab_discard(const struct env *env, const struct stat *wanted, int *flags) {
    FILE *file = setmntent(env->fstab, "re");
    struct mntent *entry;
    bool found = false;

    if (!file)
        return false;
    while (!found && (entry = getmntent(file))) {
        if (strcmp(entry->mnt_type, "swap") != 0 || !spec_matches(entry->mnt_fsname, wanted))
            continue;
        *flags = discard_flags(entry->mnt_opts);
        found = true;
    }
    endmntent(file);
    return found;
}

/* Swap that systemd set up without fstab, zram-generator for one, has its options in a .swap unit. */
static bool unit_discard(const char *unit, const struct stat *wanted, int *flags) {
    char line[PATH_LEN + 16], what[PATH_LEN] = "", options[512] = "";
    FILE *file = fopen(unit, "re");

    if (!file)
        return false;
    while (fgets(line, sizeof line, file)) {
        line[strcspn(line, "\r\n")] = '\0';
        if (strncmp(line, "What=", 5) == 0 && strlen(line + 5) < sizeof what)
            strcpy(what, line + 5);
        else if (strncmp(line, "Options=", 8) == 0 && strlen(line + 8) < sizeof options)
            strcpy(options, line + 8);
    }
    fclose(file);
    if (what[0] != '/' || !same_file(what, wanted))
        return false;
    *flags = discard_flags(options);
    return true;
}

static bool units_discard(const struct env *env, const struct stat *wanted, int *flags) {
    for (const char *const *dir = env->unit_dirs; *dir; dir++) {
        DIR *list = opendir(*dir);
        struct dirent *entry;
        bool found = false;

        if (!list)
            continue;
        while (!found && (entry = readdir(list))) {
            char unit[PATH_LEN];
            size_t length = strlen(entry->d_name);

            if (length < 6 || strcmp(entry->d_name + length - 5, ".swap") != 0)
                continue;
            if (snprintf(unit, sizeof unit, "%s/%s", *dir, entry->d_name) >= (int)sizeof unit)
                continue;
            found = unit_discard(unit, wanted, flags);
        }
        closedir(list);
        if (found)
            return true;
    }
    return false;
}

/*
 * The swapon(2) flags that put a device back the way it is now. The priority is the live one
 * from /proc/swaps; a negative one is the kernel's default and is not passed. The discard policy
 * shows up nowhere in /proc, so it comes from where the swap was configured.
 */
int swapon_flags(const struct env *env, const struct swapdev *dev) {
    struct stat status;
    int flags = 0, discard = 0;

    if (dev->priority >= 0)
        flags |= SWAP_FLAG_PREFER | ((dev->priority << SWAP_FLAG_PRIO_SHIFT) & SWAP_FLAG_PRIO_MASK);
    if (stat(dev->path, &status) == 0 &&
        (fstab_discard(env, &status, &discard) || units_discard(env, &status, &discard)))
        flags |= discard;
    return flags;
}

/* The command that does by hand what sys_swapon() does, for error messages. */
void swapon_command(const char *path, int flags, char *buf, size_t len) {
    char priority[32] = "";
    const char *discard = "";

    if (flags & SWAP_FLAG_PREFER)
        snprintf(priority, sizeof priority, " -p %d", (flags & SWAP_FLAG_PRIO_MASK) >> SWAP_FLAG_PRIO_SHIFT);
    if (flags & SWAP_FLAG_DISCARD_ONCE)
        discard = " --discard=once";
    else if (flags & SWAP_FLAG_DISCARD_PAGES)
        discard = " --discard=pages";
    else if (flags & SWAP_FLAG_DISCARD)
        discard = " --discard";
    snprintf(buf, len, "swapon%s%s '%s'", priority, discard, path);
}
