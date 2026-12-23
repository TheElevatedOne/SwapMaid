/* The only code that changes anything: swapoff(2) and swapon(2). */
#include "swapmaid.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/swap.h>
#include <sys/wait.h>
#include <unistd.h>

static void ignore(int signal_number) {
    (void)signal_number;
}

/*
 * Could swapon(2) open this device from here? Asked before it is turned off, because a sandbox
 * with read-only mounts or hidden device nodes lets swapoff through and then refuses swapon.
 */
bool sys_usable(const struct swapdev *dev, int *err) {
    /* A partition is opened read-only: closing a writable one makes udev probe it again. */
    int fd = open(dev->path, (dev->block ? O_RDONLY : O_RDWR) | O_CLOEXEC | O_NONBLOCK | O_NOCTTY);

    if (fd >= 0) {
        close(fd);
    } else if (errno != EBUSY && errno != ETXTBSY) {
        *err = errno;
        return false;
    }
    /* open(2) does not look at read-only bind mounts for a device node, access(2) does. */
    if (faccessat(AT_FDCWD, dev->path, R_OK | W_OK, AT_EACCESS) != 0) {
        *err = errno;
        return false;
    }
    return true;
}

int sys_swapon(const char *path, int flags) {
    return swapon(path, flags) == 0 ? 0 : errno;
}

/* What is still in the device. Nothing once it is off, everything when that cannot be read. */
static uint64_t left_in(const struct env *env, const struct swapdev *dev) {
    static struct swapdev devs[MAX_SWAPS];
    int count = read_swaps(env, devs, MAX_SWAPS);

    for (int i = 0; i < count; i++)
        if (strcmp(devs[i].path, dev->path) == 0)
            return devs[i].used;
    return count < 0 ? dev->used : 0;
}

/*
 * Turns the device off and on again in a child process and watches the RAM meanwhile. swapoff(2)
 * returns when everything is back in RAM, which can take minutes; a signal makes it give up, and
 * then the kernel leaves the device on with whatever is still in it. The kernel only looks for
 * that signal between two programs, though, never in the middle of one. So the child gets it as
 * soon as the biggest program still in swap would not fit above the floor any more (see
 * clean_must_stop()), and when this process is told to stop.
 *
 * The child also turns the device on again, right away and with signals blocked, so that nothing
 * that happens to this process can leave it off.
 */
enum cycle sys_cycle(const struct env *env, const struct swapdev *dev, int flags, uint64_t floor, int *err) {
    bool show = !quiet && isatty(STDERR_FILENO);
    bool stopped = false, interrupted = false;
    /* SWAPMAID_TRACE=1 prints every look, for finding out why it stopped where it did. */
    bool trace = getenv("SWAPMAID_TRACE") != NULL;
    int report[2], errors[2] = {0, 0};
    uint64_t biggest = dev->used;
    pid_t parent = getpid(), child;
    ssize_t got;

    if (pipe2(report, O_CLOEXEC) != 0) {
        *err = errno;
        return CYCLE_FAILED;
    }
    fflush(stdout);
    fflush(stderr);
    child = fork();
    if (child < 0) {
        *err = errno;
        close(report[0]);
        close(report[1]);
        return CYCLE_FAILED;
    }
    if (child == 0) {
        struct sigaction action;
        sigset_t all;

        memset(&action, 0, sizeof action);
        action.sa_handler = ignore;
        sigemptyset(&action.sa_mask);
        sigaction(SIGTERM, &action, NULL);
        sigaction(SIGINT, &action, NULL);
        sigaction(SIGHUP, &action, NULL);
        /* Without the parent nobody watches the RAM: give up then. */
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (getppid() != parent)
            _exit(1);

        if (swapoff(dev->path) != 0) {
            errors[0] = errno;
        } else {
            sigfillset(&all);
            sigprocmask(SIG_BLOCK, &all, NULL);
            for (int attempt = 0; attempt < 3; attempt++) {
                if (attempt > 0)
                    nap(200);
                errors[1] = swapon(dev->path, flags) == 0 ? 0 : errno;
                if (errors[1] == 0)
                    break;
            }
        }
        got = write(report[1], errors, sizeof errors);
        _exit(got == (ssize_t)sizeof errors ? 0 : 1);
    }

    close(report[1]);
    for (unsigned tick = 0;; tick++) {
        struct meminfo mem;
        struct swappers swappers;
        uint64_t left;
        int status;
        pid_t done = waitpid(child, &status, WNOHANG);

        if (done == child || (done < 0 && errno != EINTR))
            break;
        left = left_in(env, dev);
        /* Looking at every process takes a while: every tenth time is enough. */
        if (tick % 10 == 0)
            biggest = read_swappers(env, &swappers) == 0 ? swappers.biggest : dev->used;
        if (trace && read_meminfo(env, &mem) == 0)
            fprintf(stderr, "trace %llu ms: available %llu kB, floor %llu kB, left %llu kB, biggest %llu kB%s\n",
                    (unsigned long long)(tick * 20), (unsigned long long)(mem.available / 1024),
                    (unsigned long long)(floor / 1024), (unsigned long long)(left / 1024),
                    (unsigned long long)(biggest / 1024), stopped ? ", stopping" : "");
        if (!stopped && !interrupted) {
            if (stop_requested) {
                interrupted = true;
                kill(child, SIGTERM);
            } else if (read_meminfo(env, &mem) != 0 || clean_must_stop(mem.available, floor, left, biggest)) {
                /* Not being able to look counts as being at the floor. */
                stopped = true;
                kill(child, SIGTERM);
            }
        }
        if (show && tick % 10 == 0) {
            fprintf(stderr, "\r\033[K  %s of %s left%s", size_text(left), size_text(dev->used),
                    stopped || interrupted ? ", stopping after this program" : "");
            fflush(stderr);
        }
        nap(20);
    }
    if (show) {
        fputs("\r\033[K", stderr);
        fflush(stderr);
    }
    got = read(report[0], errors, sizeof errors);
    close(report[0]);

    if (got != (ssize_t)sizeof errors) {
        /* The child was killed. The kernel abandons swapoff then, and clean_swap() checks. */
        if (interrupted)
            return CYCLE_INTERRUPTED;
        if (stopped)
            return CYCLE_STOPPED;
        *err = ECANCELED;
        return CYCLE_FAILED;
    }
    if (errors[0] == 0)
        return CYCLE_DONE; /* if swapon failed in the child, clean_swap() finds the device missing */
    if (errors[0] == EINTR)
        return stopped ? CYCLE_STOPPED : CYCLE_INTERRUPTED;
    *err = errors[0];
    return CYCLE_FAILED;
}
