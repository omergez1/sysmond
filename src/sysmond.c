/*
 * sysmond (v4) - supervisor and IPC receiver over POSIX message queues.
 *
 * On startup it:
 *   1. creates three message queues (MEM/CPU/PROC_QUEUE_NAME) with room for
 *      MAX_MESSAGES messages of exactly one struct each, and opens them for
 *      reading
 *   2. starts mem_sensor, cpu_sensor and proc_sensor with fork + execve
 * Then it waits on all three queues with poll(), keeps the newest MemData /
 * CpuData / ProcData it receives (and its priority), and redraws a report
 * every second.
 *
 * If a sensor dies, sysmond keeps running and reports it as SENSOR DOWN.
 * On SIGINT (Ctrl+C) or SIGTERM it stops every sensor with SIGTERM, reaps it
 * with waitpid(), closes the queues (mq_close) and removes them (mq_unlink).
 */

#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <mqueue.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <sysmon_ipc.h>

extern char **environ;      /* the current environment, passed to execve() */

#define REDRAW_MS    1000   /* time between reports */
#define STALE_AFTER  3      /* seconds without data before flagging it */
#define MSG_BUF_SIZE 64     /* receive buffer; at least every queue's mq_msgsize */

/* ---------- the sensors ---------- */

enum { MEM, CPU, PROC, NUM_SENSORS };

struct sensor {
    const char *name;     /* program name, in the same folder as sysmond */
    const char *queue;    /* its message queue */
    pid_t  pid;           /* child PID, or 0 if it was never started */
    int    alive;         /* 1 until waitpid() reports that it ended */
    int    status;        /* waitpid() status, valid once alive == 0 */
    mqd_t  mq;            /* our read descriptor, or (mqd_t)-1 */
    int    made_queue;    /* 1 if this run created the queue (so we remove it) */
    void  *data;          /* where its newest struct is stored */
    size_t size;          /* size of that struct = the queue's message size */
    int    have_data;     /* 1 once a message has arrived */
    time_t last_rx;       /* when the newest message arrived */
    unsigned last_prio;   /* priority of the newest message */
};

static MemData  mem_data;
static CpuData  cpu_data;
static ProcData proc_data;

static struct sensor sensors[NUM_SENSORS] = {
    [MEM]  = { .name = "mem_sensor",  .queue = MEM_QUEUE_NAME,  .mq = (mqd_t)-1,
               .data = &mem_data,  .size = sizeof(MemData) },
    [CPU]  = { .name = "cpu_sensor",  .queue = CPU_QUEUE_NAME,  .mq = (mqd_t)-1,
               .data = &cpu_data,  .size = sizeof(CpuData) },
    [PROC] = { .name = "proc_sensor", .queue = PROC_QUEUE_NAME, .mq = (mqd_t)-1,
               .data = &proc_data, .size = sizeof(ProcData) },
};

/* ---------- signals ---------- */

/* The handler only sets this flag. The real cleanup (SIGTERM to the sensors,
 * waitpid, mq_close, mq_unlink) runs in main(), because very few functions
 * are safe to call from inside a signal handler. */
static volatile sig_atomic_t stop_requested = 0;

static void on_stop_signal(int sig)
{
    (void)sig;
    stop_requested = 1;
}

/* ---------- message queues ---------- */

/* Create a fresh queue for a sensor and open it for reading.
 * A queue left over from a run that was killed is removed first, so the new
 * one always has our attributes. Returns 0 on success, -1 on failure. */
static int create_queue(struct sensor *s)
{
    if (mq_unlink(s->queue) != 0 && errno != ENOENT) {
        fprintf(stderr, "sysmond: mq_unlink %s: %s\n", s->queue, strerror(errno));
        return -1;
    }

    struct mq_attr attr;
    memset(&attr, 0, sizeof(attr));
    attr.mq_maxmsg  = MAX_MESSAGES;     /* how many messages it can hold */
    attr.mq_msgsize = (long)s->size;    /* the size of one message */

    /* O_EXCL: fail rather than open someone else's queue with other
     * attributes. O_NONBLOCK: mq_receive() returns EAGAIN when the queue is
     * empty instead of waiting, so one quiet sensor can't block the others. */
    s->mq = mq_open(s->queue, O_CREAT | O_EXCL | O_RDONLY | O_NONBLOCK, 0666,
                    &attr);
    if (s->mq == (mqd_t)-1) {
        fprintf(stderr, "sysmond: mq_open %s: %s\n", s->queue, strerror(errno));
        return -1;
    }
    s->made_queue = 1;
    return 0;
}

/* Receive every message waiting in a sensor's queue and keep the newest.
 * mq_receive() always returns one whole message: no partial reads. */
static void drain_queue(struct sensor *s)
{
    struct mq_attr attr;
    if (mq_getattr(s->mq, &attr) != 0) {
        perror("sysmond: mq_getattr");
        return;
    }

    /* mq_receive() fails with EMSGSIZE if the buffer is smaller than the
     * queue's mq_msgsize, even when the actual message is smaller. */
    char buf[MSG_BUF_SIZE];
    if (attr.mq_msgsize > (long)sizeof(buf)) {
        fprintf(stderr, "sysmond: %s messages are too big\n", s->queue);
        return;
    }

    for (;;) {
        unsigned prio;
        ssize_t n = mq_receive(s->mq, buf, (size_t)attr.mq_msgsize, &prio);

        if (n == (ssize_t)s->size) {
            memcpy(s->data, buf, s->size);
            s->have_data = 1;
            s->last_rx = time(NULL);
            s->last_prio = prio;
        } else if (n >= 0) {
            fprintf(stderr, "sysmond: %s: message of %zd bytes, expected %zu\n",
                    s->queue, n, s->size);
        } else if (errno == EINTR) {
            continue;
        } else if (errno == EAGAIN) {
            return;     /* queue empty */
        } else {
            perror("sysmond: mq_receive");
            return;
        }
    }
}

/* Number of messages waiting in a queue, or -1 if unknown. */
static long queued_messages(const struct sensor *s)
{
    struct mq_attr attr;
    if (s->mq == (mqd_t)-1 || mq_getattr(s->mq, &attr) != 0)
        return -1;
    return attr.mq_curmsgs;
}

/* ---------- starting and stopping sensors ---------- */

/* Build the full path of a sensor program. The sensors live in the same
 * folder as sysmond, so this works no matter which folder you run it from.
 * /proc/self/exe is a link to the program that is currently running. */
static int sensor_path(const char *name, char *out, size_t size)
{
    char self[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
    if (n < 0) {
        perror("readlink /proc/self/exe");
        return -1;
    }
    self[n] = '\0';

    /* dirname() turns ".../bin/sysmond" into ".../bin" (in place). */
    int len = snprintf(out, size, "%s/%s", dirname(self), name);
    if (len < 0 || (size_t)len >= size) {
        fprintf(stderr, "sysmond: path to %s is too long\n", name);
        return -1;
    }
    return 0;
}

/* fork() a child and execve() the sensor program in it.
 * Returns the child's PID, or -1 on failure. */
static pid_t spawn(struct sensor *s)
{
    char path[PATH_MAX];
    if (sensor_path(s->name, path, sizeof(path)) != 0)
        return -1;

    /* argv[0] is, by convention, the path the program was started from.
     * It's also what `ps` shows, e.g. ".../bin/cpu_sensor". */
    char *argv[] = { path, NULL };

    /* Flush first, or text still waiting in our stdout buffer would be
     * copied into the child too. */
    fflush(stdout);

    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        return -1;
    }

    if (pid == 0) {
        /* Child: it inherited our read descriptors for all three queues. A
         * sensor only writes to its own queue (it opens it by name), so
         * close them before becoming the sensor. */
        for (int i = 0; i < NUM_SENSORS; i++) {
            if (sensors[i].mq != (mqd_t)-1)
                mq_close(sensors[i].mq);
        }
        execve(path, argv, environ);
        /* execve only returns if it failed. */
        perror(path);
        _exit(127);   /* _exit: don't run the parent's cleanup code */
    }

    s->pid = pid;
    s->alive = 1;
    printf("sysmond: started %s (pid %d)\n", s->name, (int)pid);
    return pid;
}

/* Collect any sensors that have exited, without blocking. A child that has
 * exited stays a "zombie" until its parent calls waitpid() on it.
 * With message queues this is the only way to notice that a sensor died:
 * unlike a pipe, a queue gives no end-of-file when its writer is gone. */
static void reap_sensors(void)
{
    int status;
    pid_t pid;

    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        for (int i = 0; i < NUM_SENSORS; i++) {
            if (sensors[i].pid == pid) {
                sensors[i].alive = 0;
                sensors[i].status = status;
            }
        }
    }
}

/* Send SIGTERM to every running sensor, then wait for each one so none is
 * left behind as an orphan or a zombie. */
static void stop_sensors(void)
{
    for (int i = 0; i < NUM_SENSORS; i++) {
        if (sensors[i].alive)
            kill(sensors[i].pid, SIGTERM);
    }
    for (int i = 0; i < NUM_SENSORS; i++) {
        if (!sensors[i].alive)
            continue;
        while (waitpid(sensors[i].pid, &sensors[i].status, 0) < 0 &&
               errno == EINTR)
            ;   /* interrupted by another signal: wait again */
        sensors[i].alive = 0;
    }
}

/* ---------- report ---------- */

#define ANSI_CLEAR "\033[H\033[2J"
#define ANSI_BOLD  "\033[1m"
#define ANSI_RED   "\033[1;31m"
#define ANSI_RESET "\033[0m"

static const char *bold = "", *red = "", *reset = "";

/* Describe how a child ended, e.g. "exited with code 127". */
static void describe_exit(int status, char *out, size_t size)
{
    if (WIFEXITED(status))
        snprintf(out, size, "exited with code %d", WEXITSTATUS(status));
    else if (WIFSIGNALED(status))
        snprintf(out, size, "killed by signal %d (%s)",
                 WTERMSIG(status), strsignal(WTERMSIG(status)));
    else
        snprintf(out, size, "stopped");
}

/* Print a section title, the queue state and any warning about the sensor.
 * Returns 1 if there is data to print under it. */
static int print_heading(const char *title, const struct sensor *s)
{
    printf("%s%s%s\n", bold, title, reset);
    long age = (long)(time(NULL) - s->last_rx);

    if (s->have_data) {
        printf("  priority %u%s | queue %ld/%d messages\n", s->last_prio,
               s->last_prio >= PRIO_HIGH ? " (HIGH)" : "",
               queued_messages(s), MAX_MESSAGES);
    }

    if (s->pid == 0) {
        printf("  %s(%s was not started)%s\n", red, s->name, reset);
    } else if (!s->alive) {
        char how[96];
        describe_exit(s->status, how, sizeof(how));
        if (s->have_data)
            printf("  %s(SENSOR DOWN: %s %s - last data from %lds ago)%s\n",
                   red, s->name, how, age, reset);
        else
            printf("  %s(SENSOR DOWN: %s %s - no data)%s\n",
                   red, s->name, how, reset);
    } else if (!s->have_data) {
        printf("  (waiting for data)\n");
    } else if (age > STALE_AFTER) {
        printf("  %s(STALE: last update %lds ago)%s\n", red, age, reset);
    }
    return s->have_data;
}

static double kb_to_mb(long kb)
{
    return (double)kb / 1024.0;
}

static double percent(long part, long whole)
{
    return whole > 0 ? 100.0 * (double)part / (double)whole : 0.0;
}

static void print_report(int ansi)
{
    char stamp[32];
    struct tm tm;
    time_t now = time(NULL);
    strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", localtime_r(&now, &tm));

    if (ansi)
        printf(ANSI_CLEAR);
    printf("%s========== sysmon v%s report %s ==========%s\n",
           bold, SYSMON_VERSION, stamp, reset);

    if (print_heading("Memory", &sensors[MEM])) {
        const MemData *m = &mem_data;
        /* "Used" = memory not available to new programs, as `free` shows. */
        long used = m->mem_total - m->mem_avail;
        long swap_used = m->swap_total - m->swap_free;
        printf("  Total:     %9.1f MB\n", kb_to_mb(m->mem_total));
        printf("  Used:      %9.1f MB (%.1f%%)\n", kb_to_mb(used),
               percent(used, m->mem_total));
        printf("  Free:      %9.1f MB\n", kb_to_mb(m->mem_free));
        printf("  Available: %9.1f MB\n", kb_to_mb(m->mem_avail));
        printf("  Swap:      %9.1f / %.1f MB used (%.1f%%)\n",
               kb_to_mb(swap_used), kb_to_mb(m->swap_total),
               percent(swap_used, m->swap_total));
    }

    if (print_heading("CPU load", &sensors[CPU])) {
        printf("  1 min: %.2f   5 min: %.2f   15 min: %.2f\n",
               cpu_data.load1, cpu_data.load5, cpu_data.load15);
        if (sensors[CPU].last_prio >= PRIO_HIGH)
            printf("  %sHIGH LOAD: 1 min load above %.2f%s\n",
                   red, CPU_HIGH_LOAD, reset);
    }

    if (print_heading("Processes", &sensors[PROC]))
        printf("  Running: %d\n", proc_data.total_procs);

    printf("%sSensors%s\n", bold, reset);
    for (int i = 0; i < NUM_SENSORS; i++) {
        const struct sensor *s = &sensors[i];
        printf("  %-12s pid %-7d %-8s via %s\n", s->name, (int)s->pid,
               s->alive ? "running" : "stopped", s->queue);
    }

    printf(ansi ? "\n(Ctrl+C to quit)\n" : "\n");
    /* Without this, output sits in a buffer when stdout is a file or pipe. */
    fflush(stdout);
}

/* ---------- main ---------- */

static long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

int main(void)
{
    int ok = 1;

    /* SIGINT = Ctrl+C, SIGTERM = `kill`. No SA_RESTART: a signal makes
     * poll() return early with EINTR, so the loop notices the flag at once.
     * The sensors install their own handlers after execve(). */
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_stop_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    /* 1. Create the three queues before any sensor starts, so each sensor's
     * mq_open() finds its queue. */
    for (int i = 0; i < NUM_SENSORS; i++) {
        if (create_queue(&sensors[i]) != 0) {
            ok = 0;
            goto cleanup;
        }
    }

    /* 2. Start the sensors. */
    for (int i = 0; i < NUM_SENSORS; i++)
        spawn(&sensors[i]);

    int ansi = isatty(STDOUT_FILENO);
    if (ansi) {
        bold = ANSI_BOLD;
        red = ANSI_RED;
        reset = ANSI_RESET;
    }

    /* First report after a short delay, so the first samples have arrived. */
    long next_redraw = now_ms() + 300;

    while (!stop_requested) {
        /* On Linux a message queue descriptor is a file descriptor, so
         * poll() can wait on all three queues at once. POLLIN = a message
         * is waiting. */
        struct pollfd pfd[NUM_SENSORS];
        for (int i = 0; i < NUM_SENSORS; i++) {
            pfd[i].fd = (int)sensors[i].mq;
            pfd[i].events = POLLIN;
            pfd[i].revents = 0;
        }

        long wait = next_redraw - now_ms();
        if (wait < 0)
            wait = 0;

        int n = poll(pfd, NUM_SENSORS, (int)wait);
        if (n < 0) {
            if (errno == EINTR)
                continue;     /* a signal: the loop condition checks it */
            perror("poll");
            ok = 0;
            break;
        }

        for (int i = 0; i < NUM_SENSORS; i++) {
            if (pfd[i].revents & POLLIN)
                drain_queue(&sensors[i]);
        }

        reap_sensors();

        long t = now_ms();
        if (t >= next_redraw) {
            print_report(ansi);
            next_redraw += REDRAW_MS;
            if (next_redraw <= t)          /* fell behind: don't catch up */
                next_redraw = t + REDRAW_MS;
        }
    }

cleanup:
    if (ok)
        printf("sysmond: stopping sensors...\n");
    stop_sensors();
    for (int i = 0; i < NUM_SENSORS; i++) {
        if (sensors[i].mq != (mqd_t)-1) {
            mq_close(sensors[i].mq);
            sensors[i].mq = (mqd_t)-1;
        }
        /* Unlink only the queues this run created. A queue isn't deleted by
         * closing it: like a file, it stays until it is unlinked. */
        if (sensors[i].made_queue)
            mq_unlink(sensors[i].queue);
    }
    printf("sysmond: stopped\n");
    return ok ? EXIT_SUCCESS : EXIT_FAILURE;
}
