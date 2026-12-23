#include "swapmaid.h"

#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void usage(FILE *out) {
    fputs("Usage: swapmaid [OPTION]... [COMMAND]\n"
          "\n"
          "Moves what sits in swap back into RAM, as far as it fits.\n"
          "\n"
          "Commands:\n"
          "  status   show RAM and swap use and what a clean would do (the default)\n"
          "  clean    move swap back into RAM now; needs root\n"
          "  watch    keep running and clean when a lot of swap is used and RAM use has\n"
          "           settled at a low level; this is what swapmaid.service runs\n"
          "\n"
          "Options:\n"
          "  -n, --dry-run       show what would be done and change nothing\n"
          "  -c, --config FILE   read FILE instead of " SYSCONFDIR "/swapmaid.conf\n"
          "  -q, --quiet         print errors only\n"
          "  -h, --help          show this help\n"
          "  -V, --version       show the version\n"
          "\n"
          "Exit status: 0 all moved or nothing to do, 1 error, 2 wrong usage,\n"
          "3 some of it stays in swap, 4 a swap device is off and did not come back.\n",
          out);
}

static void on_stop(int signal_number) {
    (void)signal_number;
    stop_requested = 1;
}

static void on_reload(int signal_number) {
    (void)signal_number;
    reload_requested = 1;
}

static void catch_signals(bool reloads) {
    struct sigaction action;

    memset(&action, 0, sizeof action);
    sigemptyset(&action.sa_mask);
    action.sa_handler = on_stop;
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);
    if (reloads)
        action.sa_handler = on_reload;
    sigaction(SIGHUP, &action, NULL);
}

/* systemd names the journal stream it connected to stderr as "device:inode". */
static bool stderr_is_journal(void) {
    const char *stream = getenv("JOURNAL_STREAM");
    unsigned long long device, inode;
    struct stat status;

    if (!stream || sscanf(stream, "%llu:%llu", &device, &inode) != 2 || fstat(STDERR_FILENO, &status) != 0)
        return false;
    return (unsigned long long)status.st_dev == device && (unsigned long long)status.st_ino == inode;
}

static int cmd_status(const struct env *env, const struct config *config) {
    static struct swapdev devs[MAX_SWAPS];
    struct meminfo mem;
    struct swappers swappers;
    struct estimate estimate;
    uint64_t ram_used, in_swap, limit;
    int count;

    if (read_meminfo(env, &mem) != 0 || (count = read_swaps(env, devs, MAX_SWAPS)) < 0 ||
        read_swappers(env, &swappers) != 0)
        return RC_ERROR;
    sort_by_priority(devs, count);
    ram_used = mem.total - mem.available;
    in_swap = swap_used(devs, count);
    limit = amount_of(config->max_ram, mem.total);

    say("RAM   %s of %s used (%u%%)", size_text(ram_used), size_text(mem.total), percent_of(ram_used, mem.total));
    if (count == 0) {
        say("Swap  none active");
        return RC_OK;
    }
    say("Swap  %s of %s used (%u%%)", size_text(in_swap), size_text(mem.swap_total),
        percent_of(in_swap, mem.swap_total));
    for (int i = 0; i < count; i++)
        say("  %s  %s  %s of %s  priority %d", devs[i].path, devs[i].block ? "partition" : "file",
            size_text(devs[i].used), size_text(devs[i].size), devs[i].priority);
    say("%s", "");

    if (in_swap == 0) {
        say("Swap is empty, nothing to clean.");
        return RC_OK;
    }
    clean_estimate(config, &mem, devs, count, &swappers, &estimate);
    if (!estimate.partial)
        say("A clean now would move all of it back into RAM.");
    else if (estimate.moved > 0)
        say("A clean now would move up to %s, no more fits while %s of RAM is kept free.",
            size_text(estimate.moved), size_text(amount_of(config->reserve, mem.total)));
    else
        say("A clean now would move nothing: %s of RAM can be used and the next step needs %s.",
            size_text(estimate.room), size_text(estimate.step));
    if (swappers.biggest > 0)
        say("The biggest program in swap is %s (%d) with %s.", swappers.name, swappers.pid,
            size_text(swappers.biggest));

    if (in_swap <= amount_of(config->min_swap, mem.swap_total))
        say("The service cleans once more than %s of swap is used.", amount_text(config->min_swap));
    else if (ram_used >= limit)
        say("The service waits for RAM use to stay under %s for %us; it is at %s now.", size_text(limit),
            config->settle, size_text(ram_used));
    else
        say("The service cleans once RAM use has stayed under %s for %us.", size_text(limit), config->settle);
    return RC_OK;
}

int main(int argc, char **argv) {
    static const struct option options[] = {
        {"dry-run", no_argument, NULL, 'n'},
        {"config", required_argument, NULL, 'c'},
        {"quiet", no_argument, NULL, 'q'},
        {"help", no_argument, NULL, 'h'},
        {"version", no_argument, NULL, 'V'},
        /* For the tests: read a made-up /proc. Implies --dry-run. */
        {"proc", required_argument, NULL, 'P'},
        {NULL, 0, NULL, 0},
    };
    static const char *const unit_dirs[] = {
        "/etc/systemd/system",           "/run/systemd/system",     "/run/systemd/generator",
        "/usr/local/lib/systemd/system", "/usr/lib/systemd/system", NULL,
    };
    static const char *const no_dirs[] = {NULL};
    static char fstab[PATH_LEN];
    struct env env = {"/proc", "/etc/fstab", unit_dirs};
    const char *config_path = SYSCONFDIR "/swapmaid.conf", *command;
    bool config_given = false, dry_run = false;
    struct config config;
    int option;

    while ((option = getopt_long(argc, argv, "nc:qhV", options, NULL)) != -1) {
        switch (option) {
        case 'n':
            dry_run = true;
            break;
        case 'c':
            config_path = optarg;
            config_given = true;
            break;
        case 'q':
            quiet = true;
            break;
        case 'h':
            usage(stdout);
            return RC_OK;
        case 'V':
            puts("swapmaid " SWAPMAID_VERSION);
            return RC_OK;
        case 'P':
            if (snprintf(fstab, sizeof fstab, "%s/fstab", optarg) >= (int)sizeof fstab)
                return RC_USAGE;
            env = (struct env){optarg, fstab, no_dirs};
            dry_run = true;
            break;
        default:
            fputs("Try 'swapmaid --help'.\n", stderr);
            return RC_USAGE;
        }
    }
    command = optind < argc ? argv[optind++] : "status";
    if (optind < argc) {
        complain("unexpected argument '%s'", argv[optind]);
        fputs("Try 'swapmaid --help'.\n", stderr);
        return RC_USAGE;
    }
    if (strcmp(command, "status") != 0 && strcmp(command, "clean") != 0 && strcmp(command, "watch") != 0) {
        complain("unknown command '%s'", command);
        fputs("Try 'swapmaid --help'.\n", stderr);
        return RC_USAGE;
    }

    config_defaults(&config);
    if (config_load(config_path, config_given, &config) != 0)
        return RC_ERROR;

    if (strcmp(command, "status") == 0)
        return cmd_status(&env, &config);

    if (!dry_run && geteuid() != 0) {
        complain("%s needs root: sudo swapmaid %s", command, command);
        return RC_ERROR;
    }
    if (strcmp(command, "clean") == 0) {
        struct clean_result result;

        catch_signals(false);
        return clean_swap(&env, &config, dry_run, &result);
    }
    journal = stderr_is_journal();
    catch_signals(true);
    return watch_loop(&env, config_path, config_given, &config, dry_run);
}
