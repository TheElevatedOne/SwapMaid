#include "swapmaid.h"

#include <errno.h>
#include <string.h>

static uint64_t room_in(const struct meminfo *mem, uint64_t reserve) {
    return mem->available > reserve ? mem->available - reserve : 0;
}

/* Swap that belongs to no program: shared memory and tmpfs files. */
static uint64_t loose_in(const struct meminfo *mem, const struct swappers *swappers) {
    uint64_t in_swap = mem->swap_total - mem->swap_free;

    return in_swap > swappers->sum ? in_swap - swappers->sum : 0;
}

/*
 * The room the next step needs. swapoff(2) first brings back everything that belongs to no
 * program ("loose"), then one program after the other, and a signal only stops it between two
 * of those. So it must not go on unless the biggest program still fits, with some to spare,
 * or all that is left fits anyway.
 */
uint64_t clean_step(uint64_t dev_used, uint64_t loose, uint64_t biggest) {
    uint64_t step = loose + biggest + SLACK;

    return dev_used < step ? dev_used : step;
}

/* Asked every 20 ms while a device is being emptied. */
bool clean_must_stop(uint64_t available, uint64_t floor, uint64_t dev_used, uint64_t biggest) {
    uint64_t room = available > floor ? available - floor : 0;

    return room < clean_step(dev_used, 0, biggest);
}

/* What a clean would do right now. devs has to be sorted by priority. */
void clean_estimate(const struct config *config, const struct meminfo *mem, const struct swapdev *devs, int count,
                    const struct swappers *swappers, struct estimate *out) {
    uint64_t room = room_in(mem, amount_of(config->reserve, mem->total));
    uint64_t loose = loose_in(mem, swappers);

    memset(out, 0, sizeof *out);
    for (int i = 0; i < count; i++) {
        uint64_t step = clean_step(devs[i].used, loose, swappers->biggest);

        if (devs[i].used == 0)
            continue;
        if (room < step) {
            out->partial = true;
            out->room = room;
            out->step = step;
            return;
        }
        if (devs[i].used > room) {
            out->moved += room;
            out->partial = true;
            return;
        }
        out->moved += devs[i].used;
        room -= devs[i].used;
    }
}

static bool is_active(const struct env *env, const char *path, bool *known) {
    static struct swapdev devs[MAX_SWAPS];
    int count = read_swaps(env, devs, MAX_SWAPS);

    *known = count >= 0;
    for (int i = 0; i < count; i++)
        if (strcmp(devs[i].path, path) == 0)
            return true;
    return false;
}

/* A device that is off after its turn is the one thing that must not be left behind. */
static bool bring_back(const struct swapdev *dev, int flags, struct clean_result *result) {
    char command[PATH_LEN + 64];
    int err = 0;

    for (int attempt = 0; attempt < 3; attempt++) {
        if (attempt > 0)
            nap(200);
        err = sys_swapon(dev->path, flags);
        if (err == 0 || err == EBUSY)
            return true;
    }
    swapon_command(dev->path, flags, command, sizeof command);
    complain("%s is OFF and did not come back: swapon: %s", dev->path, strerror(err));
    complain("turn it on by hand with: %s", command);
    result->lost = true;
    result->lost_flags = flags;
    memcpy(result->lost_path, dev->path, sizeof result->lost_path);
    return false;
}

static void no_room(const struct swapdev *dev, uint64_t room, uint64_t step, const struct swappers *swappers) {
    if (swappers->biggest > 0 && step < dev->used)
        say("%s: no room for the next step: %s of RAM can be used, and %s (%d) alone has %s in swap.", dev->path,
            size_text(room), swappers->name, swappers->pid, size_text(swappers->biggest));
    else
        say("%s: no room for it: %s of RAM can be used, it needs %s.", dev->path, size_text(room),
            size_text(step));
}

static void report(const struct clean_result *result, uint64_t reserve, bool dry_run) {
    uint64_t moved = result->before > result->after ? result->before - result->after : 0;

    if (moved == 0 && result->after > 0)
        say("%s nothing, %s stays in swap.", dry_run ? "Would move" : "Moved", size_text(result->after));
    else if (dry_run && result->partial)
        say("Would move up to %s back into RAM, at least %s stays in swap: no more fits while %s of RAM is "
            "kept free.",
            size_text(moved), size_text(result->after), size_text(reserve));
    else if (dry_run)
        say("Would move %s back into RAM, swap is empty.", size_text(moved));
    else if (result->after == 0)
        say("Moved %s back into RAM, swap is empty.", size_text(moved));
    else if (result->interrupted)
        say("Stopped. Moved %s back into RAM, %s stays in swap.", size_text(moved), size_text(result->after));
    else if (result->partial)
        say("Moved %s back into RAM, %s stays in swap: no more fits while %s of RAM is kept free.",
            size_text(moved), size_text(result->after), size_text(reserve));
    else
        say("Moved %s back into RAM, %s stays in swap.", size_text(moved), size_text(result->after));
}

/*
 * Moves swap back into RAM, one device at a time, as far as it fits. Turning a device off is the
 * only thing that empties it, so each one is turned off and straight on again.
 */
int clean_swap(const struct env *env, const struct config *config, bool dry_run, struct clean_result *result) {
    static struct swapdev devs[MAX_SWAPS];
    struct meminfo mem;
    struct swappers swappers;
    uint64_t reserve, planned = 0;
    /* Set once a default-priority device went to the back of the kernel's queue. */
    bool requeue = false;
    int count;

    memset(result, 0, sizeof *result);
    count = read_swaps(env, devs, MAX_SWAPS);
    if (count < 0 || read_meminfo(env, &mem) != 0)
        return RC_ERROR;
    if (count == 0) {
        say("No swap is active.");
        return RC_OK;
    }
    sort_by_priority(devs, count);
    result->before = result->after = swap_used(devs, count);
    if (result->before == 0) {
        say("Swap is empty, nothing to clean.");
        return RC_OK;
    }
    reserve = amount_of(config->reserve, mem.total);
    if (read_swappers(env, &swappers) != 0)
        return RC_ERROR;

    for (int i = 0; i < count; i++) {
        const struct swapdev *dev = &devs[i];
        /* Empty, but it has to follow the one before it to keep their order. */
        bool follow = dev->used == 0 && requeue && dev->priority < 0;
        bool known, stop = false;
        uint64_t room, step;
        int flags, err = 0;

        if (dev->used == 0 && !follow)
            continue;
        if (stop_requested) {
            result->interrupted = true;
            break;
        }
        if (!dry_run && (read_meminfo(env, &mem) != 0 || read_swappers(env, &swappers) != 0)) {
            result->failed = true;
            break;
        }
        room = room_in(&mem, reserve);
        step = clean_step(dev->used, loose_in(&mem, &swappers), swappers.biggest);
        if (room < step) {
            no_room(dev, room, step, &swappers);
            result->partial = true;
            break;
        }
        flags = swapon_flags(env, dev);

        if (dry_run) {
            uint64_t part = dev->used < room ? dev->used : room;

            if (part < dev->used)
                say("%s: would move up to %s of %s.", dev->path, size_text(part), size_text(dev->used));
            else if (!follow)
                say("%s: would move %s.", dev->path, size_text(part));
            planned += part;
            mem.available -= part;
            mem.swap_free += part;
            if (part < dev->used) {
                result->partial = true;
                break;
            }
            requeue = requeue || dev->priority < 0;
            continue;
        }

        if (!sys_usable(dev, &err)) {
            complain("%s: left alone, it could not be turned on again from here: %s", dev->path, strerror(err));
            result->failed = true;
            continue;
        }
        if (!follow)
            say("%s: moving %s back into RAM.", dev->path, size_text(dev->used));
        switch (sys_cycle(env, dev, flags, reserve, &err)) {
        case CYCLE_DONE:
            result->cycled++;
            requeue = requeue || dev->priority < 0;
            break;
        case CYCLE_STOPPED:
            result->partial = true;
            stop = true;
            break;
        case CYCLE_INTERRUPTED:
            result->interrupted = true;
            stop = true;
            break;
        case CYCLE_FAILED:
            complain("%s: swapoff: %s", dev->path, strerror(err));
            result->failed = true;
            break;
        }
        if (!is_active(env, dev->path, &known) && known && !bring_back(dev, flags, result))
            break;
        if (stop)
            break;
    }

    if (dry_run) {
        result->after = result->before - planned;
    } else {
        int now = read_swaps(env, devs, MAX_SWAPS);

        if (now >= 0)
            result->after = swap_used(devs, now);
    }
    report(result, reserve, dry_run);

    if (result->lost)
        return RC_SWAP_OFF;
    if (result->failed)
        return RC_ERROR;
    if (result->partial || result->interrupted)
        return RC_PARTIAL;
    return RC_OK;
}
