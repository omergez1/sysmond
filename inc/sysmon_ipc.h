#ifndef SYSMON_IPC_H
#define SYSMON_IPC_H

/*
 * sysmon_ipc.h - data sent from the sensors to sysmond (v4).
 *
 * Each sensor sends one struct per message to its own POSIX message queue.
 * sysmond creates the queues (one message = exactly one struct) before it
 * starts the sensors, and removes them when it stops.
 *
 *   mem_sensor  -> MEM_QUEUE_NAME  -> MemData
 *   cpu_sensor  -> CPU_QUEUE_NAME  -> CpuData
 *   proc_sensor -> PROC_QUEUE_NAME -> ProcData
 *
 * Queue names must start with '/'. While they exist they are visible as
 * files in /dev/mqueue (without the leading '/').
 */

#define MEM_QUEUE_NAME  "/sysmon_mem_mq"
#define CPU_QUEUE_NAME  "/sysmon_cpu_mq"
#define PROC_QUEUE_NAME "/sysmon_proc_mq"

#define MAX_MESSAGES 10         /* capacity of each queue */

#define SYSMON_VERSION  "4.0"
#define SAMPLE_INTERVAL 1       /* seconds between sensor samples */

/* Message priorities. A higher number is delivered first. cpu_sensor sends
 * PRIO_HIGH while the 1-minute load average is above CPU_HIGH_LOAD. */
#define PRIO_NORMAL     1
#define PRIO_HIGH       10
#define CPU_HIGH_LOAD   1.50

typedef struct {
    long mem_total;
    long mem_free;
    long mem_avail;
    long swap_total;
    long swap_free;
} MemData;

typedef struct {
    double load1;
    double load5;
    double load15;
} CpuData;

typedef struct {
    int total_procs;
} ProcData;

#endif /* SYSMON_IPC_H */
