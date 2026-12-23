#include "swapmaid.h"

#include <errno.h>
#include <poll.h>
#include <string.h>
#include <time.h>

/*
 * One look at the memory. RAM use counts as settled once every look for config->settle seconds
 * found it below max_ram; one look above starts the wait again.
 */
enum verdict watch_step(struct watcher *watcher, const struct config *config, const struct meminfo *mem,
                        uint64_t now) {
    uint64_t ram_used = mem->total - mem->available;
    uint64_t in_swap = mem->swap_total - mem->swap_free;

    if (ram_used >= amount_of(config->max_ram, mem->total)) {
        watcher->calm = false;
        return WAIT_RAM;
    }
    if (!watcher->calm) {
        watcher->calm = true;
        watcher->calm_since = now;
    }
    if (in_swap <= amount_of(config->min_swap, mem->swap_total))
        return WAIT_SWAP;
    if (now - watcher->calm_since < config->settle)
        return WAIT_SETTLE;
    if (now < watcher->not_before)
        return WAIT_BACKOFF;
    return GO;
}

/* Sleeps for the interval, or until a signal comes. */
static void wait_for(unsigned seconds) {
    struct timespec time = {(time_t)seconds, 0};
    sigset_t signals, before;

    sigemptyset(&signals);
    sigaddset(&signals, SIGINT);
    sigaddset(&signals, SIGTERM);
    sigaddset(&signals, SIGHUP);
    sigprocmask(SIG_BLOCK, &signals, &before);
    if (!stop_requested && !reload_requested)
        ppoll(NULL, 0, &time, &before);
    sigprocmask(SIG_SETMASK, &before, NULL);
}

static void announce(const struct config *config) {
    say("Watching: cleans when more than %s of swap is used and RAM use has stayed under %s for %us.",
        amount_text(config->min_swap), amount_text(config->max_ram), config->settle);
}

int watch_loop(const struct env *env, const char *config_path, bool config_required, struct config *config,
               bool dry_run) {
    struct watcher watcher = {0};
    char lost_path[PATH_LEN] = "";
    int lost_flags = 0;

    announce(config);
    while (!stop_requested) {
        struct meminfo mem;

        if (reload_requested) {
            reload_requested = 0;
            if (config_load(config_path, config_required, config) == 0) {
                say("Read the configuration again.");
                announce(config);
            } else {
                complain("keeping the old configuration");
            }
            watcher.calm = false;
        }
        /* A device that did not come back gets another try on every look. */
        if (lost_path[0] != '\0') {
            int err = sys_swapon(lost_path, lost_flags);

            if (err == 0 || err == EBUSY) {
                say("%s is on again.", lost_path);
                lost_path[0] = '\0';
            }
        }
        if (lost_path[0] == '\0' && read_meminfo(env, &mem) == 0 &&
            watch_step(&watcher, config, &mem, now_seconds()) == GO) {
            struct clean_result result;

            say("%s of swap is used and RAM use is down to %u%%: cleaning.",
                size_text(mem.swap_total - mem.swap_free), percent_of(mem.total - mem.available, mem.total));
            if (clean_swap(env, config, dry_run, &result) != RC_OK || dry_run)
                watcher.not_before = now_seconds() + BACKOFF;
            if (result.lost) {
                memcpy(lost_path, result.lost_path, sizeof lost_path);
                lost_flags = result.lost_flags;
            }
            watcher.calm = false;
        }
        wait_for(config->interval);
    }
    say("Stopping.");
    return lost_path[0] != '\0' ? RC_SWAP_OFF : RC_OK;
}
