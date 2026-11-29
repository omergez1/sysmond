/*
 * cpu_sensor - reads the 1, 5 and 15 minute load averages from /proc/loadavg
 * every SAMPLE_INTERVAL seconds and sends them as one CpuData message to the
 * POSIX message queue CPU_QUEUE_NAME, which sysmond creates and reads.
 *
 * Priority: PRIO_HIGH (10) while the 1-minute load is above CPU_HIGH_LOAD
 * (1.50), otherwise PRIO_NORMAL (1).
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

#define LOADAVG_PATH "/proc/loadavg"

/* Read /proc/loadavg. Its single line looks like:
 *   "0.40 0.28 0.20 3/1092 5850"
 * The first three numbers are the 1, 5 and 15 minute load averages.
 * Returns 0 on success, -1 on failure. */
static int read_loadavg(CpuData *data)
{
    FILE *fp = fopen(LOADAVG_PATH, "r");
    if (fp == NULL) {
        perror("fopen " LOADAVG_PATH);
        return -1;
    }

    char line[128];
    int ok = fgets(line, sizeof(line), fp) != NULL &&
             sscanf(line, "%lf %lf %lf",
                    &data->load1, &data->load5, &data->load15) == 3;

    fclose(fp);

    if (!ok) {
        fprintf(stderr, "cpu_sensor: could not parse " LOADAVG_PATH "\n");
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

    /* A queue has no SIGPIPE: if sysmond dies we get a new parent, so stop. */
    pid_t parent = getppid();

    /* No O_CREAT: sysmond creates the queue. O_NONBLOCK: a full queue makes
     * mq_send() fail with EAGAIN instead of waiting forever. */
    mqd_t mq = mq_open(CPU_QUEUE_NAME, O_WRONLY | O_NONBLOCK);
    if (mq == (mqd_t)-1) {
        perror("cpu_sensor: mq_open " CPU_QUEUE_NAME);
        return EXIT_FAILURE;
    }

    int status = EXIT_SUCCESS;
    CpuData data;

    while (!stop_requested && getppid() == parent) {
        if (read_loadavg(&data) == 0) {
            /* High load is urgent: a higher priority is delivered first. */
            unsigned prio = data.load1 > CPU_HIGH_LOAD ? PRIO_HIGH : PRIO_NORMAL;

            if (mq_send(mq, (const char *)&data, sizeof(data), prio) != 0 &&
                errno != EAGAIN && errno != EINTR) {
                perror("cpu_sensor: mq_send");
                status = EXIT_FAILURE;
                break;
            }
        }
        sleep(SAMPLE_INTERVAL);
    }

    mq_close(mq);
    return status;
}
