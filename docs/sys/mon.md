# mon.c

## Purpose

Linux-oriented host/process monitor backed by `/proc` and `/sys/class/net`.

## Platform Scope

- The whole public implementation in `mon.c` is compiled only on non-Windows builds.
- In practice it is Linux-specific because it depends on `/proc` and `/sys/class/net`.

## Threads

- The sampler is a thread of the monitor's own. While it runs, read the stats only through `XMon_GetCPUStats()`,
  `XMon_GetMemoryInfo()` and `XMon_GetNetworkStats()`: each takes `netLock` itself and hands back a copy that is the
  caller's, so the caller needs no lock and no atomics.
- The fields of `xmon_stats_t` are the monitor's own state. They are plain, not atomic, and reading one directly while
  the sampler runs is a data race.

## API Reference

#### `int XMon_InitStats(xmon_stats_t *pStats)`

- Arguments:
  - `pStats`: monitoring state object.
- Does:
  - zeroes the whole object first, then initializes the CPU core array, network-interface array and network lock.
  - the live tables are heap-backed, not pool-backed: the sampler frees entries anywhere in them as CPUs and
    interfaces come and go, and a pool takes a block back only when it was its last one, so a pool behind a live
    table grew for as long as the monitor ran.
- Returns:
  - `XSTDOK` on success.
  - `XSTDERR` when array initialization fails. The object is then zeroed: it is not running and has no lock, so
    `XMon_DestroyStats()` and `XMon_WaitLoad()` on it do nothing.

#### `void XMon_DestroyStats(xmon_stats_t *pStats)`

- Arguments:
  - `pStats`: monitoring state.
- Does:
  - stops the sampler first when it is still running or paused (`XTask_Stop()`), then destroys the CPU/network
    arrays and the network lock. A sampler left running used to go on writing into the freed tables.
- Returns:
  - no return value.

#### `int XMon_StartMonitoring(xmon_stats_t *pStats, uint32_t nIntervalU, xpid_t nPID)`

- Arguments:
  - `pStats`: monitoring state.
  - `nIntervalU`: update interval in microseconds.
  - `nPID`: specific process id, or `<= 0` for the current process.
- Does:
  - validates `/proc/<pid>` when a specific pid is requested.
  - stores interval and pid.
  - starts a detached repeating worker via `XTask_Start()`.
- Returns:
  - current task status stored in `pStats->monitoring.nStatus`.
  - typically `XTASK_STAT_CREATED` on successful thread creation.
  - `XTASK_STAT_FAIL` on worker creation failure.
  - `XSTDERR` when the target `/proc/<pid>` directory does not exist.
  - `XSTDERR` when a sampler is already running or paused on these stats. A second one used to start, both wrote
    the same tables, and the first, its thread forgotten, outlived `XMon_StopMonitoring()`. A stopped monitor can
    be started again.

#### `uint32_t XMon_StopMonitoring(xmon_stats_t *pStats, uint32_t nWaitUsecs)`

- Arguments:
  - `pStats`: monitoring state.
  - `nWaitUsecs`: sleep interval passed into `XTask_Stop()`.
- Does:
  - requests worker shutdown and waits until status becomes `XTASK_STAT_STOPPED`.
- Returns:
  - approximate waited microseconds.

#### `uint32_t XMon_WaitLoad(xmon_stats_t *pStats, uint32_t nWaitUsecs)`

- Arguments:
  - `pStats`: monitoring state.
  - `nWaitUsecs`: sleep interval between polls.
- Does:
  - waits until `nLoadDone` becomes true.
  - returns at once when the sampler is not running: stopped, never started, or failed to start. Only a stopped one
    used to end the wait; for the others it went on forever.
  - with `nWaitUsecs == 0` it yields the CPU between checks instead of spinning.
- Returns:
  - approximate waited microseconds, saturated at `UINT32_MAX`.

#### `int XMon_GetMemoryInfo(xmon_stats_t *pStats, xmem_info_t *pInfo)`

- Arguments:
  - live stats object and destination memory snapshot.
- Does:
  - copies the memory fields into `pInfo` under `netLock`, so the copy is one sample, not fields of two.
- Returns:
  - `pInfo->nMemoryTotal` (KiB), clamped to `INT_MAX` for a total of 2 TiB or more, which used to come back
    negative or as `0`. The full value is in `pInfo->nMemoryTotal`.
  - `0` when the monitor has not populated memory totals yet.

#### `int XMon_GetCPUStats(xmon_stats_t *pStats, xcpu_stats_t *pCpuStats)`

- Arguments:
  - live stats object and destination CPU snapshot.
- Does:
  - deep-copies aggregate CPU usage, total CPU info and every tracked core into a caller-owned `pCpuStats->cores` array.
- Returns:
  - positive core count on success.
  - `0` when no cores are available yet.
  - `-1` when the destination array cannot be initialized.
  - `-2` when copy-out produced no usable cores.
- Failure behavior:
  - a core that could not be copied, or stored because the array could not grow, is left out and freed once; the
    count and `nCoreCount` are the cores the snapshot holds. A copy that could not be stored used to be freed a
    second time, which aborted the process when a large array failed to grow.
- Ownership:
  - caller must destroy `pCpuStats->cores` after use.

#### `int XMon_GetNetworkStats(xmon_stats_t *pStats, xarray_t *pIfaces)`

- Arguments:
  - live stats object and destination array.
- Does:
  - locks `netLock`.
  - deep-copies only active network interfaces into `pIfaces`.
- Returns:
  - copied interface count.
  - `0` when there are no interfaces yet, destination array init fails, or no interface could be copied. `0`
    always leaves nothing to destroy: an array that ended up empty is destroyed before returning (it used to be
    left behind, and leaked by callers that destroy only on a positive count).
- Failure behavior:
  - as for `XMon_GetCPUStats()`: an interface that could not be copied or stored is left out, freed once, and not
    counted. The sampler adds new cores and interfaces to the live tables the same way.
- Ownership:
  - caller must destroy `pIfaces` after use.

## Data Sources and Calculation Rules

- memory:
  - `/proc/meminfo`
  - `/proc/<pid>/status` or `/proc/self/status`
- CPU:
  - `/proc/stat`
  - `/proc/loadavg`
  - `/proc/<pid>/stat` or `/proc/self/stat`
- network:
  - `/sys/class/net/*`
  - IP addresses are resolved through `XAddr_GetIFCIP()`

- temperature:
  - `/sys/class/hwmon/hwmon*/temp*_label` and `temp*_input`, `/sys/devices/system/cpu/cpu*/topology/core_id`

CPU percentages are calculated from differences between two consecutive raw snapshots, so the first update mainly seeds baseline state.

Every sample, in this order: CPU (with the process's CPU time), load average, memory, network.

- `/proc/stat` fields are scanned as 64-bit and kept in the 32-bit raw fields, which is what 64-bit glibc made of
  the old `%u`; 32-bit glibc clipped them to `UINT32_MAX` instead. The process's `utime`/`stime`/`cutime`/`cstime`
  are scanned at their own 64-bit widths; on a 32-bit system they used to be written half.
- memory fields are matched by name at the start of a line followed by `:`. A match anywhere made a process whose
  name contained `VmRSS` read its own name line, and `Cached` matched inside `SwapCached`.
- the system's memory and the load average are taken even when the process's files cannot be read, an exited
  process among them; the process's figures then keep their last values.

Temperatures come from one walk of `/sys/class/hwmon` per sample, which reads each label and each input at most
once. The sum's line (the package) takes the first non-zero reading of a label containing `Package`, else `Tctl`,
else `Tdie`, else `CPU`; with none of them it walks the sensors again for the first reading of one whose `name` is a
CPU driver's. A CPU takes the first non-zero `Core <n>` reading for its `core_id`, or `0`; `core_id` is not read
when no sensor has a `Core <n>` label. The walk keeps 512 core readings, a core past them gets a walk of its own.
These are the readings every CPU's own walk used to find; those walks cost cores times sensors file reads a sample.

## Important Notes

- Network bandwidth-per-second counters depend on `nIntervalU / XMON_INTERVAL_USEC`; choose a sane non-zero update interval.
- The raw CPU fields are 32-bit. When a kernel counter passes a multiple of 2^32 ticks the raw field wraps, and that
  CPU reads 0% for the one sample that spans it. Fixing it needs 64-bit raw fields, a change of the public structs.
- `Core <n>` labels are matched by core number alone. On a multi-socket machine whose sensors repeat core numbers per
  package, every CPU gets the first package's reading for its core number.
