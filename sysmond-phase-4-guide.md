# Phase 4: Supervised Multi-Process IPC (POSIX Message Queues)

## Background

In Phase 3 of the `sysmon` project, `sysmond` acted as a process supervisor using `fork()` and `execve()`, communicating with isolated sensor processes via byte-stream anonymous pipes and FIFOs.

In Phase 4, you will retain the **supervised multi-process architecture** while transitioning the IPC transport layer to **POSIX Message Queues**. POSIX Message Queues provide a structured, message-based IPC channel where each message retains discrete boundary limits and can be assigned a delivery priority.

---

## Lab Overview & Objectives

You will update the four independent executables (`sysmond`, `mem_sensor`, `cpu_sensor`, and `proc_sensor`) so that `sysmond` spawns and manages the sensors via `fork()` and `execve()`, while communicating exclusively through POSIX message queues.

Upon completing this lab, you will be able to:

* Create and open POSIX message queues using `mq_open()`.
* Configure queue capacity attributes using `struct mq_attr`.
* Coordinate process spawning (`fork()` / `execve()`) after message queue initialization.
* Send and receive structured telemetry messages with priorities using `mq_send()` and `mq_receive()`.
* Manage POSIX queue permissions, compilation flags (`-lrt`), child process termination (`SIGTERM` / `waitpid()`), and queue removal (`mq_unlink()`).
* Inspect active message queues in the `/dev/mqueue` virtual filesystem.

---

## Technical Architecture & IPC Flow

```
+-----------------------------------------------------------------------------------+
|                        sysmond (Supervisor & IPC Receiver)                        |
|                                                                                   |
|  fork()/execve()           fork()/execve()                fork()/execve()         |
|  mq_receive(mem_mq)        mq_receive(cpu_mq)             mq_receive(proc_mq)     |
+-------^--------------------------^------------------------------^-----------------+
        |                          |                              |
  POSIX Message Queue        POSIX Message Queue            POSIX Message Queue
  (/sysmon_mem_mq)           (/sysmon_cpu_mq)               (/sysmon_proc_mq)
        |                          |                              |
+-------+-----------+      +-------+-----------+          +-------+-----------+
|    mem_sensor     |      |    cpu_sensor     |          |    proc_sensor    |
|  (Child Process)  |      |  (Child Process)  |          |  (Child Process)  |
+-------------------+      +-------------------+          +-------------------+
```

---

## Telemetry Data Structures & Queues (`inc/sysmon_ipc.h`)

POSIX message queue names must begin with a forward slash (`/`):

```c
#ifndef SYSMON_IPC_H
#define SYSMON_IPC_H

#define MEM_QUEUE_NAME  "/sysmon_mem_mq"
#define CPU_QUEUE_NAME  "/sysmon_cpu_mq"
#define PROC_QUEUE_NAME "/sysmon_proc_mq"

#define MAX_MESSAGES 10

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
```

---

## Student Instructions

### 1. Build & Project Setup

* Place source files under `src/` (`sysmond.c`, `mem_sensor.c`, `cpu_sensor.c`, `proc_sensor.c`) and the shared header in `inc/sysmon_ipc.h`.
* Include headers without path prefixes (e.g., `#include <sysmon_ipc.h>`).
* Configure your `Makefile` to include `-Iinc` in `CFLAGS`, link against the real-time library (`-lrt`) in `LDFLAGS`, and output all binaries into `bin/`:

  ```makefile
  CC = gcc
  CFLAGS = -Wall -Wextra -g -Iinc
  LDFLAGS = -lrt
  ```

### 2. Sensor Implementation

* **`src/mem_sensor.c`:**
  * Opens `/sysmon_mem_mq` using `mq_open(MEM_QUEUE_NAME, O_WRONLY)`.
  * Reads `/proc/meminfo` every second into a `MemData` struct.
  * Sends the binary message using `mq_send()` with default priority (`1`).
  * Closes the queue descriptor (`mq_close()`) upon receiving `SIGTERM`.

* **`src/cpu_sensor.c`:**
  * Opens `/sysmon_cpu_mq` using `mq_open(CPU_QUEUE_NAME, O_WRONLY)`.
  * Reads `/proc/loadavg` every second into a `CpuData` struct.
  * Sends messages using `mq_send()`. Assigns higher priority (`10` vs `1`) when `load1 > 1.50`.
  * Closes the queue descriptor (`mq_close()`) upon receiving `SIGTERM`.

* **`src/proc_sensor.c`:**
  * Opens `/sysmon_proc_mq` using `mq_open(PROC_QUEUE_NAME, O_WRONLY)`.
  * Scans `/proc` every second to count active PID directories into a `ProcData` struct.
  * Sends the struct using `mq_send()` with default priority (`1`).
  * Closes the queue descriptor (`mq_close()`) upon receiving `SIGTERM`.

### 3. Supervisor Daemon Implementation (`src/sysmond.c`)

* **Attribute Setup & Queue Initialization:**
  * Define a `struct mq_attr` for each queue, setting `mq_maxmsg = MAX_MESSAGES` and `mq_msgsize = sizeof(DataStruct)`.
  * Unlink any stale queues from previous runs (`mq_unlink()`), then create and open all three queues with `mq_open(..., O_CREAT | O_RDONLY, 0666, &attr)` **before** spawning child processes so the queues exist when the sensors start.
* **Spawning Sensor Processes (`fork` / `execve`):**
  * Spawn `./bin/mem_sensor`, `./bin/cpu_sensor`, and `./bin/proc_sensor` using `fork()` and `execve()`, recording their child PIDs.
  * Ensure child processes close inherited read-only message queue descriptors from `sysmond` before calling `execve()`.
* **Graceful Teardown:**
  * Register signal handlers (`SIGINT`, `SIGTERM`) to send `SIGTERM` to all three child PIDs, reap them with `waitpid()`, close all queue descriptors (`mq_close()`), and remove the queues from the kernel (`mq_unlink()`).
* **Aggregation Loop:**
  * Read incoming messages using `mq_receive()`. Ensure the reception buffer size is at least `mq_msgsize`.
  * Display live telemetry metrics, child PIDs, and current message priorities in the terminal UI.

---

## Verification & Testing

1. **Compile all targets:**
   ```bash
   make clean && make
   ```
2. **Launch the Supervisor:**
   Run only `./bin/sysmond` from a single terminal (do not launch the sensors manually):
   ```bash
   ./bin/sysmond
   ```
3. **Inspect Active Processes & Message Queues:**
   In a second terminal while `sysmond` is running:
   * Verify the supervisor and child sensor processes:
     ```bash
     ps -ef | grep bin/
     ```
   * Inspect active POSIX message queues in the kernel virtual filesystem:
     ```bash
     ls -l /dev/mqueue
     cat /dev/mqueue/sysmon_*
     ```
4. **Verify Clean Shutdown:**
   * Press `Ctrl+C` in the `sysmond` terminal.
   * Confirm via `ps -ef | grep bin/` and `ls -l /dev/mqueue` that all sensor processes have been reaped and all message queues have been unlinked.
   
   ## Submission Method

* Submit your code to the git repository.

* Create a new branch "phase4" and upload the code to it.

=== END OF FILE ===
