SCHED_FIFO 80 + pinned IPC runs of 2026-12-13, timed with `CLOCK_MONOTONIC` (`machine_rep*.txt`: load and SCHED_FIFO check).
The SCHED_OTHER runs in the parent directory are from 2026-12-25/26 and were timed with `CLOCK_MONOTONIC_RAW`, so the two sets are not
compared with each other. `scripts/plot_ipc.py results/ipc/fifo` regenerates the summary files here.
