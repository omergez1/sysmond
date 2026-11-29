/*
 * mem_sensor - reads memory metrics from /proc/meminfo every SAMPLE_INTERVAL
 * seconds and sends them as one MemData message to the POSIX message queue
 * MEM_QUEUE_NAME, which sysmond creates and reads.
 *
 * It stops cleanly (mq_close, exit 0) on SIGTERM or SIGINT, and by itself
 * if sysmond is gone.
 */

#include <errno.h>
#include <fcntl.h>
#include <mqueue.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sysmon_ipc.h>

#define MEMINFO_PATH "/proc/meminfo"

/* Read /proc/meminfo into *data (values in kB).
 * Returns 0 on success, -1 on failure. */
static int read_meminfo(MemData *data)
{
    FILE *fp = fopen(MEMINFO_PATH, "r");
    if (fp == NULL) {
        perror("fopen " MEMINFO_PATH);
        return -1;
    }

    memset(data, 0, sizeof(*data));

    char line[256];
    char key[64];
    long value;
    int found = 0;

    while (fgets(line, sizeof(line), fp) != NULL) {
        /* Each line looks like: "MemTotal:       16318412 kB" */
        if (sscanf(line, "%63[^:]: %ld", key, &value) != 2)
            continue;

        if (strcmp(key, "MemTotal") == 0) {
            data->mem_total = value;
            found++;
        } else if (strcmp(key, "MemFree") == 0) {
            data->mem_free = value;
            found++;
        } else if (strcmp(key, "MemAvailable") == 0) {
            data->mem_avail = value;
            found++;
        } else if (strcmp(key, "SwapTotal") == 0) {
            data->swap_total = value;
            found++;
        } else if (strcmp(key, "SwapFree") == 0) {
            data->swap_free = value;
            found++;
        }
    }

    fclose(fp);

    if (found != 5) {
        fprintf(stderr, "mem_sensor: expected 5 fields, found %d\n", found);
        return -1;
    }
    return 0;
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

    /* A message queue doesn't tell a writer when its reader is gone (there
     * is no SIGPIPE as with a pipe). So remember who our parent is: if
     * sysmond dies, we get a new parent and stop. */
    pid_t parent = getppid();

    /* No O_CREAT: sysmond creates the queue; if it doesn't exist, fail.
     * O_NONBLOCK: if the queue is full (sysmond isn't reading), mq_send()
     * fails with EAGAIN instead of waiting forever. */
    mqd_t mq = mq_open(MEM_QUEUE_NAME, O_WRONLY | O_NONBLOCK);
    if (mq == (mqd_t)-1) {
        perror("mem_sensor: mq_open " MEM_QUEUE_NAME);
        return EXIT_FAILURE;
    }

    int status = EXIT_SUCCESS;
    MemData data;

    while (!stop_requested && getppid() == parent) {
        if (read_meminfo(&data) == 0 &&
            mq_send(mq, (const char *)&data, sizeof(data), PRIO_NORMAL) != 0 &&
            errno != EAGAIN && errno != EINTR) {
            /* EAGAIN: queue full, this sample is dropped. EINTR: a signal;
             * the loop condition handles it. Anything else is an error. */
            perror("mem_sensor: mq_send");
            status = EXIT_FAILURE;
            break;
        }
        sleep(SAMPLE_INTERVAL);
    }

    mq_close(mq);
    return status;
}
