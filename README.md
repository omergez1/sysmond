# sysmon

A small Linux system monitor written in C. Three sensor processes collect memory, CPU load and process statistics from `/proc` and send them to a supervisor daemon, `sysmond`, which prints a live status report in the terminal.

This branch, **`phase4`**, is **v4.0**: the same supervised multi-process design as v3.0 (`sysmond` starts the sensors with `fork()` + `execve()`), but the data now travels through **POSIX message queues** instead of a pipe and FIFOs. See [sysmond-phase-4-guide.md](sysmond-phase-4-guide.md) for the assignment.

## Versions and branches

| Branch | Version | Design |
|--------|---------|--------|
| `phase1` | v1.0 | Sensor processes write text files in `/tmp/sysmon/`, and `sysmond` reads them |
| `phase2` | v2.0 | One multi-threaded process: shared struct, mutex, condition-variable alert |
| `phase3` | v3.0 | Sensor processes send binary structs to `sysmond` over a pipe and FIFOs |
| `phase3.1` | v3.1 | v3.0 where each sensor has a different update interval |
| `phase3b` | v3b | v3.0 with a watchdog that restarts crashed sensors |
| **`phase4`** | **v4.0** | Sensor processes send structs to `sysmond` over POSIX message queues, with priorities |

Each version is also tagged (`git checkout v1.0`, `v2.0`, `v3.0`, `v3.1`, `v4.0`).

## How it works

```
                  sysmond  (supervisor: mq_open, fork + execve, poll, mq_receive, cleanup)
                     ^                    ^                    ^
                     |                    |                    |
              /sysmon_mem_mq       /sysmon_cpu_mq       /sysmon_proc_mq      POSIX message queues
                     |                    |                    |             (max 10 messages each)
               mem_sensor            cpu_sensor           proc_sensor
            /proc/meminfo          /proc/loadavg        /proc/<pid>/ count
              -> MemData             -> CpuData           -> ProcData
              priority 1          priority 10 if load1 > 1.50,   priority 1
                                  else 1
```

1. `sysmond` removes any queue left over from an earlier run (`mq_unlink`), then creates the three queues with `mq_open(O_CREAT | O_EXCL | O_RDONLY | O_NONBLOCK, 0666, &attr)`. Each queue holds up to `MAX_MESSAGES` (10) messages of exactly one struct (`mq_msgsize = sizeof(...)`). The queues are created **before** any fork, so they exist when the sensors start.
2. It forks and `execve`s the three sensors. Before `execve()`, each child `mq_close()`s the three read descriptors it inherited from `sysmond`.
3. Each sensor opens its own queue by name with `O_WRONLY | O_NONBLOCK` and sends one struct per second with `mq_send()`.
4. `sysmond` waits on all three queues at once with `poll()` (on Linux a queue descriptor is a file descriptor). It receives with `mq_receive()`, keeps the newest struct and its priority, and redraws the report every second.

### Message queues compared with pipes

| | Pipe / FIFO (v3.0) | Message queue (v4.0) |
|---|---|---|
| Data | A stream of bytes | Separate messages: one `mq_send()` = one `mq_receive()`, always whole |
| Order | First in, first out | By **priority** (higher first), then first in, first out |
| Without a reader | Writer gets SIGPIPE / EPIPE | Messages wait in the queue until it is full |
| Writer dies | Reader gets end-of-file | Nothing visible in the queue; `sysmond` finds out through `waitpid()` |
| Lifetime | Pipe: until the last fd closes. FIFO: until `unlink()` | Until `mq_unlink()`, even with no process using it |
| Visible in | `/tmp/sysmon_*.fifo` | `/dev/mqueue/sysmon_*` |

**What this means for the code:**
- **Priorities:** `cpu_sensor` sends priority **10** while the 1-minute load is above **1.50**, otherwise 1. The report shows the priority of each section's latest message and marks `HIGH LOAD`.
- **No SIGPIPE:** a queue doesn't tell a writer that the reader is gone. So each sensor remembers its parent PID and stops when `getppid()` changes (when `sysmond` dies, the sensor is given a new parent). The sensors also open their queue with `O_NONBLOCK`: if the queue is full because `sysmond` isn't reading, `mq_send()` fails with `EAGAIN` and that sample is dropped, instead of the sensor waiting forever.
- **No EOF:** a dead sensor leaves its queue silent, so `poll()` doesn't spin. `waitpid(WNOHANG)` in the main loop reports it as `SENSOR DOWN`.
- **Clean stop of the sensors:** on SIGTERM (from `sysmond`) or SIGINT (Ctrl+C), each sensor leaves its loop, calls `mq_close()` and exits with code 0.

## Building

```bash
make          # builds bin/sysmond, bin/mem_sensor, bin/cpu_sensor, bin/proc_sensor
make clean
```

The code compiles with `-Wall -Wextra -Werror` and links with `-lrt` (`LDFLAGS`), the library for the `mq_*` functions.

## Running

Run only the supervisor. It starts the sensors itself:

```bash
./bin/sysmond          # Ctrl+C to stop
```

```
========== sysmon v4.0 report 2026-11-29 08:42:22 ==========
Memory
  priority 1 | queue 0/10 messages
  Total:        7481.0 MB
  Used:         2883.4 MB (38.5%)
  Free:         2392.6 MB
  Available:    4597.6 MB
  Swap:            0.0 / 4916.0 MB used (0.0%)
CPU load
  priority 10 (HIGH) | queue 0/10 messages
  1 min: 1.72   5 min: 0.80   15 min: 0.47
  HIGH LOAD: 1 min load above 1.50
Processes
  priority 1 | queue 0/10 messages
  Running: 367
Sensors
  mem_sensor   pid 5912    running  via /sysmon_mem_mq
  cpu_sensor   pid 5913    running  via /sysmon_cpu_mq
  proc_sensor  pid 5914    running  via /sysmon_proc_mq
```

`queue N/10` is the number of messages waiting in that queue (`mq_curmsgs`). It is normally 0, because `sysmond` receives each message as soon as it arrives. In a terminal the screen redraws in place with color. Redirected to a file, it's plain text.

## Shutdown and failures

| Situation | What happens |
|-----------|--------------|
| Ctrl+C or `kill` on `sysmond` | The handler sets a flag, which ends the main loop. Then: SIGTERM to each sensor, `waitpid()` for each, `mq_close()` and `mq_unlink()` for each queue. Exit code 0. The handler itself only sets the flag, because functions like `printf` and `mq_unlink` are not safe to call inside a signal handler. |
| A sensor dies | `sysmond` keeps running and shows `SENSOR DOWN: <name> killed by signal N` (or `exited with code 0` after a SIGTERM). The child is reaped, so there's no zombie. |
| `sysmond` is killed with `kill -9` | The sensors see that their parent changed and exit within about 1 s. The queues stay in `/dev/mqueue` and are replaced on the next start. |
| `sysmond` stops reading (e.g. `kill -STOP`) | The queues fill up to 10 messages. The sensors keep running and drop new samples (`EAGAIN`). After `kill -CONT`, `sysmond` empties the queues and continues. |
| A sensor program is missing | The child exits with code 127, and the report shows `SENSOR DOWN: ... exited with code 127`. Nothing hangs. |

## Checking that it works

In a second terminal while `sysmond` runs:

```bash
ps -f -C sysmond,mem_sensor,cpu_sensor,proc_sensor   # sysmond + 3 sensors; sensors' PPID = sysmond's PID
ls -l /dev/mqueue                          # the three queues
cat /dev/mqueue/sysmon_*                   # QSIZE = bytes waiting (normally 0)
ls -l /proc/$(pgrep -x cpu_sensor)/fd      # only 0, 1, 2 and /sysmon_cpu_mq (write-only)
```

`ps -C` selects processes by program name. The guide's `ps -ef | grep bin/` also works, but it matches every program in `/usr/bin` too. Add `| grep -v -e grep -e /usr/` to hide those.

After Ctrl+C, the same commands should show no sensors, and `/dev/mqueue` should be empty.

To see a high-priority message, raise the load for about 30 s (stop it with `pkill -x yes`):
```bash
for i in 1 2 3 4; do (exec yes > /dev/null) & done
```

To see a queue fill up, pause `sysmond` for 15 s:
```bash
kill -STOP $(pgrep -x sysmond); sleep 15; cat /dev/mqueue/sysmon_mem_mq   # QSIZE:400 = 10 x 40 bytes
kill -CONT $(pgrep -x sysmond)
```

## Project layout

```
.
├── Makefile
├── README.md
├── sysmond-phase-1-guide.md
├── sysmond-phase-3-guide.md
├── sysmond-phase-4-guide.md
├── inc/
│   └── sysmon_ipc.h     # queue names, MAX_MESSAGES, priorities, MemData, CpuData, ProcData, version
├── src/
│   ├── sysmond.c        # supervisor: queues, fork/execve, poll loop, cleanup
│   ├── mem_sensor.c     # sends MemData to /sysmon_mem_mq
│   ├── cpu_sensor.c     # sends CpuData to /sysmon_cpu_mq (priority 10 on high load)
│   └── proc_sensor.c    # sends ProcData to /sysmon_proc_mq
└── bin/                 # built programs (not tracked by git)
```
