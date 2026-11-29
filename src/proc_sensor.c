/*
 * proc_sensor - counts running processes (numeric directories in /proc, one
 * per PID) every SAMPLE_INTERVAL seconds and sends the count as one ProcData
 * message to the POSIX message queue PROC_QUEUE_NAME, which sysmond creates
 * and reads.
 *
 * It stops cleanly (mq_close, exit 0) on SIGTERM or SIGINT, and by itself
 * if sysmond is gone.
 */

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <mqueue.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sysmon_ipc.h>

#define PROC_PATH "/proc"

/* Return 1 if the string is made only of digits (like "1234"), else 0. */
static int is_number(const char *s)
{
    if (*s == '\0')
        return 0;
    for (; *s != '\0'; s++) {
        if (!isdigit((unsigned char)*s))
            return 0;
    }
    return 1;
}

/* Count the entries in /proc whose names are numbers. Each one is a
 * directory for a running process, named after its PID.
 * Returns the count, or -1 on failure. */
static int count_processes(void)
{
    DIR *dir = opendir(PROC_PATH);
    if (dir == NULL) {
        perror("opendir " PROC_PATH);
        return -1;
    }

    int count = 0;
    struct dirent *entry;

    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_type == DT_DIR && is_number(entry->d_name))
            count++;
    }

    closedir(dir);
    return count;
}

/* Set by SIGTERM (sysmond stopping us) or SIGINT (Ctrl+C). */
static volatile sig_atomic_t stop_requested = 0;

static void on_stop_signal(int sig)
{
    (void)sig;
    stop_requested = 1;
}

int main(void)
{
    /* No SA_RESTART: the signal also cuts sleep() short, so we stop at once. */
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_stop_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    /* A queue has no SIGPIPE: if sysmond dies we get a new parent, so stop. */
    pid_t parent = getppid();

    /* No O_CREAT: sysmond creates the queue. O_NONBLOCK: a full queue makes
     * mq_send() fail with EAGAIN instead of waiting forever. */
    mqd_t mq = mq_open(PROC_QUEUE_NAME, O_WRONLY | O_NONBLOCK);
    if (mq == (mqd_t)-1) {
        perror("proc_sensor: mq_open " PROC_QUEUE_NAME);
        return EXIT_FAILURE;
    }

    int status = EXIT_SUCCESS;
    ProcData data;

    while (!stop_requested && getppid() == parent) {
        data.total_procs = count_processes();
        if (data.total_procs >= 0 &&
            mq_send(mq, (const char *)&data, sizeof(data), PRIO_NORMAL) != 0 &&
            errno != EAGAIN && errno != EINTR) {
            perror("proc_sensor: mq_send");
            status = EXIT_FAILURE;
            break;
        }
        sleep(SAMPLE_INTERVAL);
    }

    mq_close(mq);
    return status;
}
