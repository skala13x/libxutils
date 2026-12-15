/* Deterministic procfs and sysfs snapshots, read through the normal file layer. */
#include "test.h"
#include "mon.h"
#include "xfs.h"
#include "type.h"
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <unistd.h>

int XMon_UpdateStats(void*);
static char g_sRoot[128];
static _Thread_local size_t g_nFailAlloc;
static _Thread_local size_t g_nAllocCount;
static _Thread_local xbool_t g_bCountAlloc;
static _Thread_local int g_nFailRead;
static _Thread_local int g_nStatFD = -1;
static _Thread_local int g_nSlowFD = -1;
static _Thread_local xbool_t g_bCountOpens;
static _Thread_local size_t g_nLabelOpens;
static _Thread_local size_t g_nInputOpens;
static _Thread_local size_t g_nCoreIDOpens;
static _Thread_local size_t g_nSleepsToRelease;
static _Thread_local xbool_t g_bReleaseOnYield;
static _Thread_local xbool_t g_bFakeSleep;
static _Thread_local size_t g_nReleases;
static xatomic_t g_nBlockRead;
static xatomic_t g_nBlocked;

int __real_open(const char*, int, ...);
DIR *__real_opendir(const char*);
void *__real_malloc(size_t);
void *__real_calloc(size_t, size_t);
void *__real_realloc(void*, size_t);
ssize_t __real_read(int, void*, size_t);
int __real_usleep(useconds_t);
int __real_sched_yield(void);
struct dirent *__real_readdir(DIR*);
int __real_closedir(DIR*);

/* A wait that sleeps, or yields, lets a sampler held in a read go on: the wait has then slept or yielded for sure.
   The sleep that does is counted from 1, and a sleep can be a short one, for the time slept to add up past 32 bits.
   Such a sleep and such a yield both sleep a millisecond for real: valgrind runs one thread at a time and gives the
   next turn to whichever asks first, so a wait that never sleeps kept the sampler from its read for up to 30 s. */
int __wrap_usleep(useconds_t nUsecs)
{
    if (g_nSleepsToRelease && !--g_nSleepsToRelease)
    {
        g_nReleases++;
        XSYNC_ATOMIC_SET(&g_nBlockRead, 0);
    }
    return __real_usleep(g_bFakeSleep ? 1000 : nUsecs);
}

int __wrap_sched_yield(void)
{
    if (!g_bReleaseOnYield) return __real_sched_yield();
    if (!g_nReleases)
    {
        g_nReleases++;
        XSYNC_ATOMIC_SET(&g_nBlockRead, 0);
    }
    return __real_usleep(1000);
}

void *__wrap_malloc(size_t nSize)
{
    if (g_bCountAlloc && ++g_nAllocCount == g_nFailAlloc) return NULL;
    return __real_malloc(nSize);
}

void *__wrap_calloc(size_t nCount, size_t nSize)
{
    if (g_bCountAlloc && ++g_nAllocCount == g_nFailAlloc) return NULL;
    return __real_calloc(nCount, nSize);
}

void *__wrap_realloc(void *pData, size_t nSize)
{
    if (g_bCountAlloc && ++g_nAllocCount == g_nFailAlloc) return NULL;
    return __real_realloc(pData, nSize);
}

ssize_t __wrap_read(int nFD, void *pData, size_t nSize)
{
    if (nFD == g_nSlowFD && XSYNC_ATOMIC_GET(&g_nBlockRead))
    {
        XSYNC_ATOMIC_SET(&g_nBlocked, 1);
        while (XSYNC_ATOMIC_GET(&g_nBlockRead)) xusleep(100);
    }
    if (nFD == g_nStatFD && g_nFailRead && !--g_nFailRead)
    {
        errno = EIO;
        return -1;
    }
    return __real_read(nFD, pData, nSize);
}

static const char *mon_path(const char *pPath, char *pOutput, size_t nSize)
{
    if (g_sRoot[0] && (!strncmp(pPath, "/proc/", 6) || !strncmp(pPath, "/sys/", 5)))
    {
        snprintf(pOutput, nSize, "%s%s", g_sRoot, pPath);
        return pOutput;
    }
    return pPath;
}

int __wrap_open(const char *pPath, int nFlags, ...)
{
    mode_t nMode = 0;
    if (nFlags & O_CREAT)
    {
        va_list args;
        va_start(args, nFlags);
        nMode = va_arg(args, mode_t);
        va_end(args);
    }
    if (g_bCountOpens && !strncmp(pPath, "/sys/class/hwmon/", 17))
    {
        size_t nLength = strlen(pPath);
        if (nLength > 6 && !strcmp(&pPath[nLength - 6], "_label")) g_nLabelOpens++;
        if (nLength > 6 && !strcmp(&pPath[nLength - 6], "_input")) g_nInputOpens++;
    }
    if (g_bCountOpens && strstr(pPath, "/topology/core_id") != NULL) g_nCoreIDOpens++;

    char path[4096];
    int nFD = __real_open(mon_path(pPath, path, sizeof(path)), nFlags, nMode);
    if (!strcmp(pPath, "/proc/stat")) g_nStatFD = nFD;
    if (!strcmp(pPath, "/sys/class/net/xutils0/speed")) g_nSlowFD = nFD;
    return nFD;
}

DIR *__wrap_opendir(const char *pPath)
{
    char path[4096];
    return __real_opendir(mon_path(pPath, path, sizeof(path)));
}

/* A test that has to know which sensor or interface a walk comes to first reads its directories in name order:
   tmpfs lists them newest first and ext4 in the order of their hashes, so a fixture that holds a later sensor back
   behind a dead one on one filesystem does not on the other. Only the thread that asked sorts. */
#define MON_SORTED_DIRS     4
#define MON_SORTED_ENTRIES  64

typedef struct {
    DIR *pDir;
    size_t nCount;
    size_t nNext;
    struct dirent entries[MON_SORTED_ENTRIES];
} mon_sorted_dir_t;

static mon_sorted_dir_t g_sortedDirs[MON_SORTED_DIRS];
static _Thread_local xbool_t g_bSortDirs;

static int mon_compare_entries(const void *pFirst, const void *pSecond)
{
    return strcmp(((const struct dirent*)pFirst)->d_name, ((const struct dirent*)pSecond)->d_name);
}

static mon_sorted_dir_t *mon_sorted_dir(DIR *pDir)
{
    for (size_t i = 0; i < MON_SORTED_DIRS; i++)
        if (g_sortedDirs[i].pDir == pDir) return &g_sortedDirs[i];

    for (size_t i = 0; i < MON_SORTED_DIRS; i++)
    {
        mon_sorted_dir_t *pSorted = &g_sortedDirs[i];
        if (pSorted->pDir != NULL) continue;

        struct dirent *pEntry;
        pSorted->nCount = pSorted->nNext = 0;
        while ((pEntry = __real_readdir(pDir)) != NULL)
        {
            /* A fixture this big is a test that has to be made smaller, not one to pass on a part of its walk */
            if (pSorted->nCount == MON_SORTED_ENTRIES) abort();
            struct dirent *pCopy = &pSorted->entries[pSorted->nCount++];
            pCopy->d_ino = pEntry->d_ino;
            pCopy->d_type = pEntry->d_type;
            snprintf(pCopy->d_name, sizeof(pCopy->d_name), "%s", pEntry->d_name);
        }

        qsort(pSorted->entries, pSorted->nCount, sizeof(struct dirent), mon_compare_entries);
        pSorted->pDir = pDir;
        return pSorted;
    }

    abort();
}

struct dirent *__wrap_readdir(DIR *pDir)
{
    if (!g_bSortDirs) return __real_readdir(pDir);
    mon_sorted_dir_t *pSorted = mon_sorted_dir(pDir);
    return pSorted->nNext < pSorted->nCount ? &pSorted->entries[pSorted->nNext++] : NULL;
}

int __wrap_closedir(DIR *pDir)
{
    for (size_t i = 0; g_bSortDirs && i < MON_SORTED_DIRS; i++)
        if (g_sortedDirs[i].pDir == pDir) g_sortedDirs[i].pDir = NULL;
    return __real_closedir(pDir);
}

static int mon_write(const char *pPath, const char *pData)
{
    char path[4096];
    snprintf(path, sizeof(path), "%s%s", g_sRoot, pPath);
    CHECK(XPath_EnsureDirectory(path) > 0, "Create the synthetic procfs or sysfs parent");
    CHECK(XPath_Write(path, (const uint8_t*)pData, strlen(pData), "cwt") == (int)strlen(pData),
        "Write the complete fixture value");
    return 0;
}

static int mon_begin(xmon_stats_t *pStats)
{
    strcpy(g_sRoot, "/tmp/xutils-mon-fixture-XXXXXX");
    CHECK(mkdtemp(g_sRoot) != NULL && XMon_InitStats(pStats) == XSTDOK, "Initialize an isolated monitor fixture");
    pStats->nIntervalU = 1000000;
    CHECK(mon_write("/proc/stat", "cpu 10 0 10 80 0 0 0 0 2 1\ncpu0 10 0 10 80 0 0 0 0 2 1\n") == 0,
        "Provide one logical core and its aggregate");
    CHECK(mon_write("/proc/self/stat", "1 (worker) S 0 0 0 0 0 0 0 0 0 0 2 3 5 7\n") == 0 &&
        mon_write("/proc/loadavg", "1.25 2.5 3.75 1/1 1\n") == 0, "Provide process counters and all three load averages");
    CHECK(mon_write("/proc/meminfo", "MemTotal: 10000 kB\nMemFree: 2000 kB\nMemAvailable: 4000 kB\n"
        "Shmem: 30 kB\nCached: 120 kB\nSReclaimable: 40 kB\nBuffers: 10 kB\nSwapTotal: 200 kB\n"
        "SwapFree: 180 kB\nSwapCached: 4 kB\n") == 0 &&
        mon_write("/proc/self/status", "Name:\tworker\nVmRSS:\t300 kB\nVmSize:\t600 kB\n") == 0, "Provide exact memory fields");
    return 0;
}

static void mon_end(xmon_stats_t *pStats)
{
    XMon_DestroyStats(pStats);
    XDir_Remove(g_sRoot);
    g_sRoot[0] = '\0';
}

static int mon_temperature(const char *pName, const char *pLabel, int nIndex, const char *pValue, uint32_t nExpected)
{
    xmon_stats_t stats;
    CHECK(mon_begin(&stats) == 0, "Create the temperature fixture");
    if (pName) CHECK(mon_write("/sys/class/hwmon/hwmon0/name", pName) == 0, "Identify the sensor");
    char path[256];
    if (pLabel)
    {
        snprintf(path, sizeof(path), "/sys/class/hwmon/hwmon0/temp%d_label", nIndex);
        CHECK(mon_write(path, pLabel) == 0, "Label the exact temperature input");
    }
    snprintf(path, sizeof(path), "/sys/class/hwmon/hwmon0/temp%d_input", nIndex);
    CHECK(mon_write(path, pValue) == 0, "Write the sensor reading");
    XMon_UpdateStats(&stats);
    uint32_t nTemperature = stats.cpuStats.sum.nTemperature;
    mon_end(&stats);
    CHECK(nTemperature == nExpected, "The monitor selects the expected sensor and exact millidegree value");
    return 0;
}

static int XTest_temperature_labels(void)
{
    const char *labels[] = {"Package id 0\n", "Tctl\n", "Tdie\n", "CPU\n"};
    for (size_t i = 0; i < sizeof(labels) / sizeof(*labels); i++)
        CHECK(mon_temperature(NULL, labels[i], 3, "57123\n", 57123) == 0, "Each package label works without a driver name");
    xmon_stats_t stats;
    CHECK(mon_begin(&stats) == 0, "Create competing package sensors");
    CHECK(mon_write("/sys/class/hwmon/hwmon0/temp1_label", "Tdie\n") == 0 &&
        mon_write("/sys/class/hwmon/hwmon0/temp1_input", "42000\n") == 0 &&
        mon_write("/sys/class/hwmon/hwmon0/temp2_label", "Package id 0\n") == 0 &&
        mon_write("/sys/class/hwmon/hwmon0/temp2_input", "53000\n") == 0, "Write distinct sensor readings");
    XMon_UpdateStats(&stats);
    uint32_t nTemperature = stats.cpuStats.sum.nTemperature;
    mon_end(&stats);
    CHECK(nTemperature == 53000, "A package label has priority over a fallback label regardless of directory order");
    return 0;
}

static int XTest_temperature_names(void)
{
    const char *names[] = {"coretemp\n", "k10temp\n", "zenpower\n", "acpitz\n", "cpu_thermal\n", "soc_thermal\n"};
    for (size_t i = 0; i < sizeof(names) / sizeof(*names); i++)
        CHECK(mon_temperature(names[i], NULL, 1, "48123\n", 48123) == 0, "Recognized CPU drivers supply unlabeled temperatures");
    CHECK(mon_temperature("coretemp\n", NULL, 4, "39123\n", 39123) == 0, "A later input works when temp1 is absent");
    CHECK(mon_temperature("disk\n", NULL, 1, "99123\n", 0) == 0, "A disk sensor cannot impersonate a CPU temperature");
    CHECK(mon_temperature(NULL, NULL, 1, "48123\n", 0) == 0, "An unlabeled and unnamed sensor has no CPU identity");
    CHECK(mon_temperature("coretemp\n", NULL, 4, "-1\n", 0) == 0, "An invalid fallback reading leaves temperature unavailable");
    return 0;
}

static int XTest_temperature_bounds(void)
{
    const char *values[] = {"-1\n", "0\n", "invalid\n", "4294967296\n", "4294967297\n",
        "9223372036854775807\n", "999999999999999999999999999999999999\n"};
    for (size_t i = 0; i < sizeof(values) / sizeof(*values); i++)
        CHECK(mon_temperature("coretemp\n", "Package\n", 1, values[i], 0) == 0,
            "Invalid values cannot wrap into valid temperatures");
    return 0;
}

static int XTest_sensor_index(void)
{
    xmon_stats_t stats;
    CHECK(mon_begin(&stats) == 0, "Create malformed sensor names");
    CHECK(mon_write("/sys/class/hwmon/hwmon0/name", "coretemp\n") == 0 &&
        mon_write("/sys/class/hwmon/hwmon0/temp999999999999999999999999999999_input", "99999\n") == 0 &&
        mon_write("/sys/class/hwmon/hwmon0/temp999999999999999999999999999999_label", "Package\n") == 0 &&
        mon_write("/sys/class/hwmon/hwmon0/temp2_input", "32123\n") == 0, "Write malformed indices beside a valid sensor");
    XMon_UpdateStats(&stats);
    uint32_t nTemperature = stats.cpuStats.sum.nTemperature;
    mon_end(&stats);
    CHECK(nTemperature == 32123, "An overflowing sensor index is ignored without hiding a valid sensor");
    return 0;
}

static xbool_t mon_percent(uint32_t nValue, float fExpected)
{
    float fValue = XU32ToFloat(nValue);
    return isfinite(fValue) && fabsf(fValue - fExpected) < 0.0001f;
}

static int XTest_cpu_counters(void)
{
    xmon_stats_t stats;
    CHECK(mon_begin(&stats) == 0, "Create two deterministic CPU samples");
    XMon_UpdateStats(&stats);
    CHECK(mon_write("/proc/stat", "cpu 30 0 20 140 0 0 0 10 7 4\ncpu0 30 0 20 140 0 0 0 10 7 4\n") == 0 &&
        mon_write("/proc/self/stat", "1 (worker) S 0 0 0 0 0 0 0 0 0 0 4 6 10 14\n") == 0,
        "Advance total CPU by 100, process user by 7 and process kernel by 10 ticks");
    XMon_UpdateStats(&stats);
    xcpu_stats_t copy = {0};
    CHECK(XMon_GetCPUStats(&stats, &copy) == 1, "Take an independent snapshot after the second sample");
    xbool_t bRaw = copy.usage.nUserSpaceChilds == 10 && copy.usage.nKernelSpaceChilds == 14 &&
        copy.usage.nUserSpace == 4 && copy.usage.nKernelSpace == 6 && copy.sum.nTotalRaw == 200;
    xbool_t bRates = mon_percent(copy.usage.nUserSpaceUsage, 7.0f) && mon_percent(copy.usage.nKernelSpaceUsage, 10.0f) &&
        mon_percent(copy.sum.nUserSpace, 20.0f) && mon_percent(copy.sum.nKernelSpace, 10.0f) &&
        mon_percent(copy.sum.nIdleTime, 60.0f) && mon_percent(copy.sum.nStealTime, 10.0f) &&
        mon_percent(copy.sum.nGuestTime, 5.0f) && mon_percent(copy.sum.nGuestNiced, 3.0f);
    XMon_UpdateStats(&stats);
    xbool_t bUnchanged = XU32ToFloat(stats.cpuStats.sum.nUserSpace) == 0.0f &&
        XU32ToFloat(stats.cpuStats.usage.nUserSpaceUsage) == 0.0f && XU32ToFloat(stats.cpuStats.usage.nKernelSpaceUsage) == 0.0f;
    mon_end(&stats);
    xbool_t bOwned = copy.usage.nKernelSpaceChilds == 14 && copy.cores.nUsed == 1;
    XArray_Destroy(&copy.cores);
    CHECK(bRaw && bRates, "Distinct raw counters and independently calculated CPU percentages survive the snapshot");
    CHECK(bUnchanged, "An unchanged tick snapshot reports zero activity without NaN or infinity");
    CHECK(bOwned, "The snapshot retains its values after the monitor is destroyed");
    return 0;
}

/* Every field of the sum's line and of a CPU's, over three samples: the shares of the third are taken against the raw
   counters the second kept, so a counter that was not kept shows up there. The sum is no CPU: its ID is -1. */
static xbool_t mon_all_fields(const xcpu_info_t *pInfo, int nID)
{
    return pInfo != NULL && pInfo->nID == nID && pInfo->nActive == 1 && pInfo->nTotalRaw == 280 &&
        pInfo->nUserSpaceRaw == 40 && pInfo->nUserSpaceNicedRaw == 9 && pInfo->nKernelSpaceRaw == 26 &&
        pInfo->nIdleTimeRaw == 160 && pInfo->nIOWaitRaw == 13 && pInfo->nHardInterruptsRaw == 7 &&
        pInfo->nSoftInterruptsRaw == 11 && pInfo->nStealRaw == 14 && pInfo->nGuestRaw == 12 && pInfo->nGuestNicedRaw == 6 &&
        mon_percent(pInfo->nUserSpace, 20.0f) && mon_percent(pInfo->nUserSpaceNiced, 5.0f) &&
        mon_percent(pInfo->nKernelSpace, 10.0f) && mon_percent(pInfo->nIdleTime, 40.0f) &&
        mon_percent(pInfo->nIOWait, 5.0f) && mon_percent(pInfo->nHardInterrupts, 5.0f) &&
        mon_percent(pInfo->nSoftInterrupts, 5.0f) && mon_percent(pInfo->nStealTime, 10.0f) &&
        mon_percent(pInfo->nGuestTime, 7.0f) && mon_percent(pInfo->nGuestNiced, 3.0f);
}

static int XTest_cpu_fields(void)
{
    xmon_stats_t stats;
    CHECK(mon_begin(&stats) == 0, "Create the first sample");
    XMon_UpdateStats(&stats);
    CHECK(mon_write("/proc/stat", "cpu 20 4 16 120 8 2 6 4 5 3\ncpu0 20 4 16 120 8 2 6 4 5 3\n") == 0, "A second one");
    XMon_UpdateStats(&stats);
    CHECK(mon_write("/proc/stat", "cpu 40 9 26 160 13 7 11 14 12 6\ncpu0 40 9 26 160 13 7 11 14 12 6\n") == 0,
        "A third, 100 ticks on, each field by its own count");
    XMon_UpdateStats(&stats);

    xcpu_stats_t copy = {0};
    int nCores = XMon_GetCPUStats(&stats, &copy);
    xbool_t bLive = mon_all_fields(&stats.cpuStats.sum, -1) && mon_all_fields(XArray_GetData(&stats.cpuStats.cores, 0), 0);
    xbool_t bCopy = nCores == 1 && mon_all_fields(&copy.sum, -1) && mon_all_fields(XArray_GetData(&copy.cores, 0), 0) &&
        XU32ToFloat(copy.nLoadAvg[0]) == 1.25f && XU32ToFloat(copy.nLoadAvg[1]) == 2.5f && XU32ToFloat(copy.nLoadAvg[2]) == 3.75f;
    if (nCores > 0) XArray_Destroy(&copy.cores);
    mon_end(&stats);

    CHECK(bLive, "The sum and the CPU keep every counter and every share");
    CHECK(bCopy, "And so does a snapshot of them, with the load averages");
    return 0;
}

/* The lines a sample takes: four fields at least, as the oldest kernels wrote, and a CPU number of an int right after
   "cpu". Any other line ends the CPUs, and the sum it had stays as it was. */
static int XTest_cpu_lines(void)
{
    struct { const char *pLine; size_t nCores; } cases[] = {
        {"cpu0 1 2 3 4\n", 1}, {"cpu0 1 2 3\n", 0}, {"cpu4294967296 1 1 1 1\n", 0}, {"cpu2147483648 1 1 1 1\n", 0},
        {"cpu+1 1 1 1 1\n", 0}, {"cpu0x 1 1 1 1\n", 0}, {"cpu-1 1 1 1 1\n", 0}
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++)
    {
        xmon_stats_t stats;
        char sData[256];
        snprintf(sData, sizeof(sData), "cpu 10 0 10 80\n%s", cases[i].pLine);
        CHECK(mon_begin(&stats) == 0 && mon_write("/proc/stat", sData) == 0, "A sum of four fields and one CPU line");
        XMon_UpdateStats(&stats);
        xbool_t bValid = stats.cpuStats.sum.nTotalRaw == 100 && stats.cpuStats.sum.nUserSpaceRaw == 10 &&
            stats.cpuStats.cores.nUsed == cases[i].nCores;
        mon_end(&stats);
        CHECK(bValid, cases[i].pLine);
    }

    /* A line that is not one ends the walk where it is: the CPUs after it are not taken for gone */
    xmon_stats_t stats;
    CHECK(mon_begin(&stats) == 0 && mon_write("/proc/stat", "cpu 10 0 10 80\ncpu0 1 1 1 1\ncpu1 1 1 1 1\n") == 0,
        "Two CPUs");
    XMon_UpdateStats(&stats);
    CHECK(mon_write("/proc/stat", "cpu 10 0 10 80\ncpu0 1 1 1 1\ncpu1 1 1 1\n") == 0, "And then a line short of the second");
    XMon_UpdateStats(&stats);
    xbool_t bKept = stats.cpuStats.cores.nUsed == 2 && stats.cpuStats.nCoreCount == 2;
    mon_end(&stats);
    CHECK(bKept, "Both CPUs are kept, and counted");
    return 0;
}

/* A total that went back, as a counter past 32 bits does, reports no activity at all: a share of the ticks of a
   difference that wrapped round is not a reading. A process line short of a field keeps the last figures. */
static int XTest_cpu_backwards(void)
{
    xmon_stats_t stats;
    CHECK(mon_begin(&stats) == 0, "Create the first sample");
    XMon_UpdateStats(&stats);
    CHECK(mon_write("/proc/stat", "cpu 20 0 5 5 0 0 0 0 0 0\ncpu0 20 0 5 5 0 0 0 0 0 0\n") == 0 &&
        mon_write("/proc/self/stat", "1 (worker) S 0 0 0 0 0 0 0 0 0 0 4 6 10 14\n") == 0,
        "A total that went back, while user time and the process's went on");
    XMon_UpdateStats(&stats);
    xcpu_info_t *pCore = XArray_GetData(&stats.cpuStats.cores, 0);
    xbool_t bZero = pCore != NULL && XU32ToFloat(pCore->nUserSpace) == 0.0f &&
        XU32ToFloat(stats.cpuStats.sum.nUserSpace) == 0.0f && XU32ToFloat(stats.cpuStats.usage.nUserSpaceUsage) == 0.0f &&
        XU32ToFloat(stats.cpuStats.usage.nKernelSpaceUsage) == 0.0f;

    CHECK(mon_write("/proc/self/stat", "1 (worker) S 0 0 0 0 0 0 0 0 0 0 8 9 20\n") == 0, "A process line short of a field");
    XMon_UpdateStats(&stats);
    xproc_info_t *pUsage = &stats.cpuStats.usage;
    xbool_t bKept = pUsage->nUserSpace == 4 && pUsage->nKernelSpace == 6 && pUsage->nUserSpaceChilds == 10 &&
        pUsage->nKernelSpaceChilds == 14;
    mon_end(&stats);

    CHECK(bZero, "No share of a total that went back");
    CHECK(bKept, "The process keeps its last figures");
    return 0;
}

static int XTest_cpu_wide(void)
{
    xmon_stats_t stats;
    CHECK(mon_begin(&stats) == 0, "Create wide tick counters");
    XMon_UpdateStats(&stats);
    CHECK(mon_write("/proc/stat", "cpu 4294967200 4294967200 4294967200 4294967200 4294967200 4294967200 "
        "4294967200 4294967200 0 0\ncpu0 4294967200 4294967200 4294967200 4294967200 4294967200 "
        "4294967200 4294967200 4294967200 0 0\n") == 0, "The sum exceeds 32 bits while every individual field fits");
    XMon_UpdateStats(&stats);
    xcpu_info_t *pCore = XArray_GetData(&stats.cpuStats.cores, 0);
    xbool_t bWide = stats.cpuStats.sum.nTotalRaw == UINT64_C(34359737600) && pCore &&
        pCore->nTotalRaw == UINT64_C(34359737600) && XU32ToFloat(stats.cpuStats.sum.nUserSpace) == 12.5f &&
        XU32ToFloat(pCore->nKernelSpace) == 12.5f;
    CHECK(mon_write("/proc/stat", "cpu 0 0 0 0 0 0 0 0 0 0\ncpu0 0 0 0 0 0 0 0 0 0 0\n") == 0,
        "Reset the tick source to its initial state");
    XMon_UpdateStats(&stats);
    xbool_t bReset = !stats.cpuStats.sum.nTotalRaw && XU32ToFloat(stats.cpuStats.sum.nUserSpace) == 0.0f &&
        XU32ToFloat(stats.cpuStats.sum.nGuestNiced) == 0.0f && XU32ToFloat(stats.cpuStats.usage.nUserSpaceUsage) == 0.0f;
    mon_end(&stats);
    CHECK(bWide, "Totals and percentage denominators retain all 64 bits of the aggregate tick count");
    CHECK(bReset, "A counter reset cannot become unsigned wraparound activity");
    return 0;
}

static int XTest_process_names(void)
{
    const char *names[] = {"simple", "worker pool", "worker (io) name", "worker ) parser ("};
    for (size_t i = 0; i < sizeof(names) / sizeof(*names); i++)
    {
        xmon_stats_t stats;
        CHECK(mon_begin(&stats) == 0, "Create a process name fixture");
        char data[256];
        snprintf(data, sizeof(data), "1 (%s) S 0 0 0 0 0 0 0 0 0 0 2 3 5 7\n", names[i]);
        CHECK(mon_write("/proc/self/stat", data) == 0, "Place spaces and parentheses inside the process command field");
        XMon_UpdateStats(&stats);
        xbool_t bValid = stats.cpuStats.usage.nUserSpace == 2 && stats.cpuStats.usage.nKernelSpace == 3 &&
            stats.cpuStats.usage.nUserSpaceChilds == 5 && stats.cpuStats.usage.nKernelSpaceChilds == 7;
        CHECK(mon_write("/proc/self/stat", "1 (truncated) S 0 0\n") == 0, "Truncate the next process record");
        XMon_UpdateStats(&stats);
        xbool_t bRetained = stats.cpuStats.usage.nUserSpace == 2 && stats.cpuStats.usage.nKernelSpace == 3 &&
            stats.cpuStats.usage.nUserSpaceChilds == 5 && stats.cpuStats.usage.nKernelSpaceChilds == 7;
        mon_end(&stats);
        CHECK(bValid && bRetained,
            "Process command punctuation cannot shift counters, and truncated records retain the last sample");
    }
    return 0;
}

static int mon_cores(xmon_stats_t *pStats, const int *pIDs, size_t nCount, unsigned int nSample)
{
    char data[16384];
    size_t nUsed = snprintf(data, sizeof(data), "cpu %u 0 %u %u 0 0 0 0 0 0\n",
        nSample * 10, nSample * 20, nSample * 70);
    for (size_t i = 0; i < nCount; i++)
    {
        int nID = pIDs ? pIDs[i] : (int)i;
        int nBytes = snprintf(data + nUsed, sizeof(data) - nUsed, "cpu%d %u 0 %u %u 0 0 0 0 0 0\n",
            nID, nSample * (10 + nID), nSample * (20 + nID), nSample * (70 + nID));
        CHECK(nBytes > 0 && (size_t)nBytes < sizeof(data) - nUsed, "Every CPU record fits the fixture");
        nUsed += nBytes;
    }
    CHECK(mon_write("/proc/stat", data) == 0, "Publish the complete CPU topology");
    XMon_UpdateStats(pStats);
    return 0;
}

static int mon_check_cores(xmon_stats_t *pStats, const int *pIDs, size_t nCount, unsigned int nSample)
{
    xcpu_stats_t copy = {0};
    CHECK(XMon_GetCPUStats(pStats, &copy) == (int)nCount && copy.nCoreCount == nCount && copy.cores.nUsed == nCount,
        "The snapshot contains every online core exactly once");
    xbool_t bValid = XTRUE;
    for (size_t i = 0; i < nCount; i++)
    {
        int nID = pIDs ? pIDs[i] : (int)i;
        xcpu_info_t *pCore = XArray_GetData(&copy.cores, i);
        if (!pCore || pCore->nID != nID || !pCore->nActive || pCore->nUserSpaceRaw != nSample * (10 + nID) ||
            pCore->nKernelSpaceRaw != nSample * (20 + nID) || pCore->nIdleTimeRaw != nSample * (70 + nID)) bValid = XFALSE;
    }
    XArray_Destroy(&copy.cores);
    CHECK(bValid, "Each core retains its real CPU ID and its own exact counters");
    return 0;
}

static int XTest_cpu_hotplug(void)
{
    xmon_stats_t stats;
    CHECK(mon_begin(&stats) == 0 && mon_cores(&stats, NULL, 1, 1) == 0, "Sample the original CPU");
    CHECK(mon_cores(&stats, NULL, 3, 2) == 0 && mon_check_cores(&stats, NULL, 3, 2) == 0,
        "Newly online CPUs join a running monitor");
    const int remaining[] = {0, 2};
    CHECK(mon_cores(&stats, remaining, 2, 3) == 0 && mon_check_cores(&stats, remaining, 2, 3) == 0,
        "Taking the middle CPU offline preserves the identity of the last one");
    xcpu_info_t *pCore = XArray_GetData(&stats.cpuStats.cores, 1);
    CHECK(pCore && mon_percent(pCore->nUserSpace, 1200.0f / 106.0f),
        "The surviving core uses its own previous counter, not the removed CPU's counter");
    CHECK(mon_cores(&stats, NULL, 3, 4) == 0 && mon_check_cores(&stats, NULL, 3, 4) == 0,
        "An offline CPU can return without duplicates or stale counters");
    pCore = XArray_GetData(&stats.cpuStats.cores, 1);
    CHECK(pCore && mon_percent(pCore->nUserSpace, 0.0f), "A newly returned CPU starts with a fresh baseline");
    mon_end(&stats);
    return 0;
}

static int XTest_cpu_sparse(void)
{
    xmon_stats_t stats;
    const int ids[] = {1, 7, 31};
    CHECK(mon_begin(&stats) == 0 && mon_cores(&stats, ids, 3, 1) == 0 && mon_check_cores(&stats, ids, 3, 1) == 0,
        "CPU IDs come from procfs rather than row numbers");
    CHECK(mon_cores(&stats, ids, 3, 2) == 0 && mon_check_cores(&stats, ids, 3, 2) == 0,
        "Sparse CPU IDs keep their identities on subsequent samples");
    mon_end(&stats);
    return 0;
}

static int XTest_cpu_large(void)
{
    xmon_stats_t stats;
    CHECK(mon_begin(&stats) == 0 && mon_cores(&stats, NULL, 128, 1) == 0 && mon_check_cores(&stats, NULL, 128, 1) == 0,
        "A CPU table larger than the read buffer is sampled in full");
    CHECK(mon_cores(&stats, NULL, 128, 2) == 0 && mon_check_cores(&stats, NULL, 128, 2) == 0,
        "Every CPU receives the next sample, including records crossing read boundaries");
    mon_end(&stats);
    return 0;
}

static int XTest_load_invalid(void)
{
    const char *values[] = {"invalid\n", "9.25\n", "9.25 8.5\n", "9.25 invalid 7.75\n"};
    xmon_stats_t stats;
    CHECK(mon_begin(&stats) == 0, "Initialize load averages before a malformed read");
    XMon_UpdateStats(&stats);
    for (size_t i = 0; i < sizeof(values) / sizeof(*values); i++)
    {
        CHECK(mon_write("/proc/loadavg", values[i]) == 0, "Provide an incomplete load-average record");
        XMon_UpdateStats(&stats);
        CHECK(XU32ToFloat(stats.cpuStats.nLoadAvg[0]) == 1.25f && XU32ToFloat(stats.cpuStats.nLoadAvg[1]) == 2.5f &&
            XU32ToFloat(stats.cpuStats.nLoadAvg[2]) == 3.75f, "A malformed record retains all three previous load averages");
    }
    mon_end(&stats);
    return 0;
}

static int XTest_cpu_faults(void)
{
    for (size_t i = 1; i <= 12; i++)
    {
        xmon_stats_t stats;
        CHECK(mon_begin(&stats) == 0 && mon_cores(&stats, NULL, 3, 1) == 0, "Prepare a CPU snapshot before allocation failure");
        xcpu_stats_t copy = {0};
        g_nFailAlloc = i;
        g_nAllocCount = 0;
        g_bCountAlloc = XTRUE;
        int nStatus = XMon_GetCPUStats(&stats, &copy);
        g_bCountAlloc = XFALSE;
        CHECK(nStatus == -1 || nStatus == -2 || nStatus > 0, "Snapshot allocation failure returns a defined result");
        if (nStatus > 0)
        {
            CHECK(copy.nCoreCount == copy.cores.nUsed && nStatus <= 3, "A partial snapshot counts only owned cores");
            int nLastID = -1;
            for (int j = 0; j < nStatus; j++)
            {
                xcpu_info_t *pCore = XArray_GetData(&copy.cores, j);
                CHECK(pCore && pCore->nID > nLastID && pCore->nID < 3 && pCore->nUserSpaceRaw == 10U + pCore->nID,
                    "Every surviving snapshot entry has its original identity and exact counter");
                nLastID = pCore->nID;
            }
            XArray_Destroy(&copy.cores);
        }
        CHECK(mon_check_cores(&stats, NULL, 3, 1) == 0, "Snapshot failure releases the lock and preserves the live monitor");
        mon_end(&stats);
    }

    for (size_t i = 1; i <= 20; i++)
    {
        xmon_stats_t stats;
        CHECK(mon_begin(&stats) == 0 && mon_cores(&stats, NULL, 3, 1) == 0, "Prepare live counters before sampler failure");
        XArray_Clear(&stats.cpuStats.cores);
        stats.cpuStats.nCoreCount = 0;
        g_nFailAlloc = i;
        g_nAllocCount = 0;
        g_bCountAlloc = XTRUE;
        XMon_UpdateStats(&stats);
        g_bCountAlloc = XFALSE;
        XMon_UpdateStats(&stats);
        CHECK(mon_check_cores(&stats, NULL, 3, 1) == 0, "A complete retry recovers after every sampler allocation failure");
        mon_end(&stats);
    }
    return 0;
}

static int XTest_cpu_read_error(void)
{
    for (int i = 1; i <= 2; i++)
    {
        xmon_stats_t stats;
        CHECK(mon_begin(&stats) == 0 && mon_cores(&stats, NULL, 128, 1) == 0, "Prepare a large live topology");
        g_nFailRead = i;
        XMon_UpdateStats(&stats);
        CHECK(!g_nFailRead && mon_check_cores(&stats, NULL, 128, 1) == 0,
            "An error before or after a partial procfs read preserves all previous cores");
        CHECK(mon_cores(&stats, NULL, 128, 2) == 0 && mon_check_cores(&stats, NULL, 128, 2) == 0,
            "The next successful read resumes sampling every core");
        mon_end(&stats);
    }
    return 0;
}

typedef struct mon_reader_ {
    xmon_stats_t *pStats;
    xatomic_t nStop;
    xatomic_t nReady;
    unsigned int nSamples;
    xbool_t bFailed;
} mon_reader_t;

static void *mon_reader(void *pData)
{
    mon_reader_t *pReader = pData;
    do
    {
        xcpu_stats_t copy = {0};
        int nCount = XMon_GetCPUStats(pReader->pStats, &copy);
        if (nCount <= 0 || nCount > 128 || copy.cores.nUsed != (size_t)nCount) pReader->bFailed = XTRUE;
        unsigned char seen[128] = {0};
        for (int i = 0; i < nCount; i++)
        {
            xcpu_info_t *pCore = XArray_GetData(&copy.cores, i);
            if (!pCore || pCore->nID < 0 || pCore->nID >= 128 || seen[pCore->nID]++ || !pCore->nActive ||
                pCore->nTotalRaw != (uint64_t)pCore->nUserSpaceRaw + pCore->nKernelSpaceRaw + pCore->nIdleTimeRaw)
                pReader->bFailed = XTRUE;
        }
        if (nCount > 0) XArray_Destroy(&copy.cores);

        /* Every sample has one less free than in total: a copy of fields of two samples does not */
        xmem_info_t memory;
        XMon_GetMemoryInfo(pReader->pStats, &memory);
        if (memory.nMemoryFree + 1 != memory.nMemoryTotal) pReader->bFailed = XTRUE;
        pReader->nSamples++;
        XSYNC_ATOMIC_SET(&pReader->nReady, 1);
        xusleep(100);
    } while (!XSYNC_ATOMIC_GET(&pReader->nStop));
    return NULL;
}

static int mon_meminfo(unsigned int nSample)
{
    char sData[128];
    snprintf(sData, sizeof(sData), "MemTotal: %u kB\nMemFree: %u kB\n", 10000 + nSample, 9999 + nSample);
    CHECK(mon_write("/proc/meminfo", sData) == 0, "Memory figures of their own for each sample");
    return 0;
}

static int XTest_cpu_concurrent(void)
{
    xmon_stats_t stats;
    CHECK(mon_begin(&stats) == 0 && mon_meminfo(1) == 0 && mon_cores(&stats, NULL, 1, 1) == 0,
        "Publish the initial CPU before starting a reader");
    mon_reader_t reader = {.pStats = &stats};
    pthread_t thread;
    CHECK(!pthread_create(&thread, NULL, mon_reader, &reader), "Start an independent snapshot consumer");
    while (!XSYNC_ATOMIC_GET(&reader.nReady)) xusleep(100);
    for (unsigned int i = 2; i < 34; i++)
        CHECK(mon_meminfo(i) == 0 && mon_cores(&stats, NULL, i % 2 ? 3 : 128, i) == 0,
            "Grow and shrink the live CPU table while snapshots are read");
    XSYNC_ATOMIC_SET(&reader.nStop, 1);
    CHECK(!pthread_join(thread, NULL), "Join the snapshot consumer before destroying the monitor");
    mon_end(&stats);
    CHECK(!reader.bFailed && reader.nSamples > 1,
        "Concurrent snapshots own distinct cores with coherent identity and counters, and memory of one sample");
    return 0;
}

static int mon_network(const char *pBytes, const char *pPackets)
{
    CHECK(mon_write("/sys/class/net/xutils0/address", "02:01:02:03:04:05\n") == 0 &&
        mon_write("/sys/class/net/xutils0/type", "1\n") == 0 && mon_write("/sys/class/net/xutils0/speed", "1000\n") == 0,
        "Write the interface identity");
    CHECK(mon_write("/sys/class/net/xutils0/statistics/rx_bytes", pBytes) == 0 &&
        mon_write("/sys/class/net/xutils0/statistics/tx_bytes", pBytes) == 0 &&
        mon_write("/sys/class/net/xutils0/statistics/rx_packets", pPackets) == 0 &&
        mon_write("/sys/class/net/xutils0/statistics/tx_packets", pPackets) == 0, "Write all four interface counters");
    return 0;
}

static int XTest_network_rates(void)
{
    struct { uint32_t nInterval; uint64_t nBytes; uint64_t nPackets; } cases[] = {
        {500000, 6000, 60}, {1500000, 2000, 20}, {1000000, 3000, 30}, {2000000, 1500, 15},
        {0, 0, 0}, {1, UINT64_C(3000000000), 30000000}, {UINT32_MAX, 0, 0}
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++)
    {
        xmon_stats_t stats;
        CHECK(mon_begin(&stats) == 0 && mon_network("100\n", "20\n") == 0, "Create known initial interface counters");
        stats.nIntervalU = cases[i].nInterval;
        XMon_UpdateStats(&stats);
        CHECK(mon_network("3100\n", "50\n") == 0, "Advance bytes by 3000 and packets by 30");
        XMon_UpdateStats(&stats);
        xarray_t copy;
        CHECK(XMon_GetNetworkStats(&stats, &copy) == 1, "Read the updated interface snapshot");
        xnet_iface_t *pIface = XArray_GetData(&copy, 0);
        xbool_t bValid = pIface && pIface->nBytesReceived == 3100 && pIface->nBytesSent == 3100 &&
            pIface->nPacketsReceived == 50 && pIface->nPacketsSent == 50 &&
            pIface->nBytesReceivedPerSec == cases[i].nBytes && pIface->nBytesSentPerSec == cases[i].nBytes &&
            pIface->nPacketsReceivedPerSec == cases[i].nPackets && pIface->nPacketsSentPerSec == cases[i].nPackets;
        mon_end(&stats);
        XArray_Destroy(&copy);
        CHECK(bValid, "Per-second byte and packet rates respect fractional intervals without truncation or division by zero");
    }
    xmon_stats_t stats;
    CHECK(mon_begin(&stats) == 0 && mon_network("1\n", "1\n") == 0, "Create the rate overflow fixture");
    stats.nIntervalU = 1;
    XMon_UpdateStats(&stats);
    CHECK(mon_network("9223372036854775807\n", "9223372036854775807\n") == 0, "Provide the largest supported raw counters");
    XMon_UpdateStats(&stats);
    xnet_iface_t *pIface = XArray_GetData(&stats.netIfaces, 0);
    xbool_t bSaturated = pIface && pIface->nBytesReceivedPerSec == UINT64_MAX && pIface->nPacketsSentPerSec == UINT64_MAX;
    CHECK(mon_network("1\n", "1\n") == 0, "Reset the network counters");
    XMon_UpdateStats(&stats);
    xbool_t bReset = pIface && !pIface->nBytesReceivedPerSec && !pIface->nBytesSentPerSec &&
        !pIface->nPacketsReceivedPerSec && !pIface->nPacketsSentPerSec;
    mon_end(&stats);
    CHECK(bSaturated && bReset, "Unrepresentable rates saturate and counter resets never become wraparound traffic");
    return 0;
}

static int XTest_network_members(void)
{
    xmon_stats_t stats;
    CHECK(mon_begin(&stats) == 0 && mon_network("100\n", "20\n") == 0, "Create a bridge interface");
    XMon_UpdateStats(&stats);
    xnet_iface_t *pIface = XArray_GetData(&stats.netIfaces, 0);
    CHECK(pIface && !pIface->nMemberCount, "Attribute files are not bridge members");
    for (int i = 0; i < XMEMBERS_MAX + 3; i++)
    {
        char path[256];
        snprintf(path, sizeof(path), "/sys/class/net/xutils0/%s_port%03d", i % 2 ? "slave" : "upper", i);
        CHECK(mon_write(path, "1\n") == 0, "Populate both bridge membership naming forms");
    }
    XMon_UpdateStats(&stats);
    xarray_t copy;
    CHECK(XMon_GetNetworkStats(&stats, &copy) == 1, "Copy the populated interface");
    pIface = XArray_GetData(&copy, 0);
    xbool_t bValid = pIface && pIface->nMemberCount == XMEMBERS_MAX && !strcmp(pIface->sName, "xutils0") &&
        !strcmp(pIface->sHWAddr, "02:01:02:03:04:05") && pIface->nType == 1 && pIface->nBandwidth == 1000;
    unsigned char seen[XMEMBERS_MAX + 3] = {0};
    if (bValid)
        for (int i = 0; i < XMEMBERS_MAX; i++)
        {
            int nPort = -1;
            char extra;
            if (sscanf(pIface->sMembers[i], "port%d%c", &nPort, &extra) != 1 ||
                nPort < 0 || nPort >= XMEMBERS_MAX + 3 || seen[nPort]++) bValid = XFALSE;
        }
    char path[256];
    snprintf(path, sizeof(path), "%s/sys/class/net/xutils0", g_sRoot);
    CHECK(XDir_Remove(path) == XSTDOK, "Remove the interface from sysfs");
    XMon_UpdateStats(&stats);
    xbool_t bRemoved = !stats.netIfaces.nUsed;
    mon_end(&stats);
    xbool_t bOwned = pIface && pIface->nMemberCount == XMEMBERS_MAX && !strcmp(pIface->sName, "xutils0");
    XArray_Destroy(&copy);
    CHECK(bValid && bRemoved && bOwned, "Bridge members are bounded and unique, and copied snapshots survive interface removal");
    return 0;
}

/* The tables grow as they fill, and a failure to grow is a failed add like any other: the entry it was for is
   freed once, by the table's clear callback. The sampler and the snapshots freed it again after that, which
   aborted the process the first time a table of more than a few entries could not grow. Every allocation one
   sample makes fails in turn, and so does every one of the snapshots after it. */
static int XTest_growth_faults(void)
{
    xmon_stats_t fixture;
    CHECK(mon_begin(&fixture) == 0 && mon_cores(&fixture, NULL, 128, 1) == 0, "Publish a large CPU table");
    for (int i = 0; i < 64; i++)
    {
        char path[256];
        snprintf(path, sizeof(path), "/sys/class/net/xutils%03d/type", i);
        CHECK(mon_write(path, "1\n") == 0, "Publish a uniquely named network interface");
    }

    for (size_t i = 1; ; i++)
    {
        xmon_stats_t stats;
        CHECK(XMon_InitStats(&stats) == XSTDOK, "Initialize a monitor for the failing sample");
        stats.nIntervalU = 1000000;

        g_nFailAlloc = i;
        g_nAllocCount = 0;
        g_bCountAlloc = XTRUE;
        XMon_UpdateStats(&stats);
        g_bCountAlloc = XFALSE;
        size_t nMade = g_nAllocCount;

        XMon_UpdateStats(&stats);
        CHECK(mon_check_cores(&stats, NULL, 128, 1) == 0, "The next sample has every core");
        xarray_t copy;
        CHECK(XMon_GetNetworkStats(&stats, &copy) == 64, "And every interface");
        XArray_Destroy(&copy);

        xcpu_stats_t cpu = {0};
        g_nFailAlloc = i;
        g_nAllocCount = 0;
        g_bCountAlloc = XTRUE;
        int nCores = XMon_GetCPUStats(&stats, &cpu);
        int nIfaces = XMon_GetNetworkStats(&stats, &copy);
        g_bCountAlloc = XFALSE;

        CHECK(nCores == -1 || nCores == -2 || (nCores > 0 && nCores <= 128 && (size_t)nCores == cpu.cores.nUsed),
            "A snapshot of the cores that lost one counts the ones it has");
        CHECK(nIfaces >= 0 && nIfaces <= 64 && (!nIfaces || (size_t)nIfaces == copy.nUsed),
            "So does one of the interfaces");
        if (nCores > 0) XArray_Destroy(&cpu.cores);
        if (nIfaces > 0) XArray_Destroy(&copy);
        XMon_DestroyStats(&stats);

        /* Once the sample makes fewer allocations than the one to fail, every one of them has failed */
        if (nMade < i) break;
    }

    mon_end(&fixture);
    return 0;
}

static int XTest_network_large(void)
{
    xmon_stats_t stats;
    CHECK(mon_begin(&stats) == 0, "Create a network table larger than the inline activity bitmap");
    for (int i = 0; i < 260; i++)
    {
        char path[256];
        snprintf(path, sizeof(path), "/sys/class/net/xutils%03d/type", i);
        CHECK(mon_write(path, "1\n") == 0, "Publish a uniquely named network interface");
    }
    XMon_UpdateStats(&stats);
    CHECK(stats.netIfaces.nUsed == 260, "Every interface is represented in the initial sample");
    for (int i = 0; i < 260; i += 2)
    {
        char path[256];
        snprintf(path, sizeof(path), "%s/sys/class/net/xutils%03d", g_sRoot, i);
        CHECK(XDir_Remove(path) == XSTDOK, "Take alternating interfaces offline");
    }
    g_bCountAlloc = XTRUE;
    g_nFailAlloc = 2;
    g_nAllocCount = 0;
    XMon_UpdateStats(&stats);
    g_bCountAlloc = XFALSE;
    CHECK(g_nAllocCount == 2 && stats.netIfaces.nUsed == 260, "Bitmap allocation failure retains the previous interface table");
    XMon_UpdateStats(&stats);
    xarray_t copy;
    CHECK(XMon_GetNetworkStats(&stats, &copy) == 130, "A successful retry removes every offline interface");
    unsigned char seen[260] = {0};
    for (size_t i = 0; i < copy.nUsed; i++)
    {
        xnet_iface_t *pIface = XArray_GetData(&copy, i);
        int nID = -1;
        CHECK(pIface && sscanf(pIface->sName, "xutils%d", &nID) == 1 && nID >= 0 && nID < 260 &&
            nID % 2 && !seen[nID]++ && pIface->bActive && pIface->nType == 1,
            "Each survivor keeps its exact name and attributes without duplicates");
    }
    XArray_Destroy(&copy);
    mon_end(&stats);
    return 0;
}

static void *mon_sample(void *pData)
{
    XMon_UpdateStats(pData);
    return NULL;
}

static int XTest_snapshot_io(void)
{
    xmon_stats_t stats;
    CHECK(mon_begin(&stats) == 0 && mon_network("1000\n", "10\n") == 0, "Publish a CPU and an interface before delayed I/O");
    XMon_UpdateStats(&stats);
    XSYNC_ATOMIC_SET(&g_nBlockRead, 1);
    XSYNC_ATOMIC_SET(&g_nBlocked, 0);
    pthread_t thread;
    CHECK(!pthread_create(&thread, NULL, mon_sample, &stats), "Start a sampler with a blocked sysfs read");
    while (!XSYNC_ATOMIC_GET(&g_nBlocked)) xusleep(100);
    xcpu_stats_t cpu = {0};
    xarray_t network;
    CHECK(XMon_GetCPUStats(&stats, &cpu) == 1 && XMon_GetNetworkStats(&stats, &network) == 1,
        "Both snapshots remain available while a device attribute read is stalled");
    xnet_iface_t *pIface = XArray_GetData(&network, 0);
    CHECK(pIface && !strcmp(pIface->sName, "xutils0") && pIface->nBytesReceived == 1000 && pIface->bActive,
        "A stalled read cannot temporarily hide an existing interface or erase its counters");
    XSYNC_ATOMIC_SET(&g_nBlockRead, 0);
    CHECK(!pthread_join(thread, NULL), "Resume and join the sampler after taking independent snapshots");
    XArray_Destroy(&cpu.cores);
    XArray_Destroy(&network);
    mon_end(&stats);
    return 0;
}

static int XTest_memory(void)
{
    xmon_stats_t stats;
    CHECK(mon_begin(&stats) == 0, "Create the memory and load fixture");
    XMon_UpdateStats(&stats);
    xmem_info_t memory;
    XMon_GetMemoryInfo(&stats, &memory);
    xbool_t bLoads = XU32ToFloat(stats.cpuStats.nLoadAvg[0]) == 1.25f &&
        XU32ToFloat(stats.cpuStats.nLoadAvg[1]) == 2.5f && XU32ToFloat(stats.cpuStats.nLoadAvg[2]) == 3.75f;
    mon_end(&stats);
    CHECK(memory.nMemoryTotal == 10000 && memory.nMemoryFree == 2000 && memory.nMemoryAvail == 4000 &&
        memory.nMemoryShared == 30 && memory.nMemoryCached == 120 && memory.nReclaimable == 40 && memory.nBuffers == 10 &&
        memory.nSwapTotal == 200 && memory.nSwapFree == 180 && memory.nSwapCached == 4 &&
        memory.nResidentMemory == 300 && memory.nVirtualMemory == 600, "Every memory field matches its own procfs value");
    CHECK(bLoads, "All three fractional load averages preserve their exact values");
    return 0;
}

/* Stats are wherever the caller had them, garbage and all. Initialized, they hold no sample and run no sampler; stats
   that failed to initialize can be waited on and destroyed all the same: the wait read the garbage as a sampler that
   would load one day, and the destroy freed it as tables. */
static int XTest_init_garbage(void)
{
    size_t nFailed = 0;
    int nStatus = XSTDERR;
    for (size_t i = 1; i <= 8 && nStatus != XSTDOK; i++)
    {
        xmon_stats_t stats;
        memset(&stats, 0xA5, sizeof(stats));
        g_nFailAlloc = i;
        g_nAllocCount = 0;
        g_bCountAlloc = XTRUE;
        nStatus = XMon_InitStats(&stats);
        g_bCountAlloc = XFALSE;

        if (nStatus != XSTDOK)
        {
            nFailed++;
            CHECK(XMon_WaitLoad(&stats, 1000) == 0, "Stats that failed to initialize load nothing");
            XMon_DestroyStats(&stats);
            continue;
        }

        xmem_info_t memory;
        xcpu_stats_t copy = {0};
        xmem_info_t zero = {0};
        int nMemory = XMon_GetMemoryInfo(&stats, &memory);
        xbool_t bClean = !nMemory && !memcmp(&memory, &zero, sizeof(memory)) && XMon_GetCPUStats(&stats, &copy) == 0 &&
            !stats.nPID && !stats.nIntervalU && !stats.monitoring.nStatus && !stats.nLoadDone && !stats.netIfaces.nUsed &&
            stats.cpuStats.sum.nTotalRaw == 0 && !stats.cpuStats.nCoreCount && XMon_WaitLoad(&stats, 1000) == 0;
        XMon_DestroyStats(&stats);
        CHECK(bClean, "Initialized stats hold nothing of the garbage");
    }

    CHECK(nFailed && nStatus == XSTDOK, "Initializing failed for each allocation and then worked");
    return 0;
}

static int mon_five_cpus(void)
{
    CHECK(mon_write("/proc/stat", "cpu 10 0 10 80 0 0 0 0 0 0\ncpu0 1 0 1 8 0 0 0 0 0 0\ncpu1 1 0 1 8 0 0 0 0 0 0\n"
        "cpu2 1 0 1 8 0 0 0 0 0 0\ncpu3 1 0 1 8 0 0 0 0 0 0\ncpu4 1 0 1 8 0 0 0 0 0 0\n") == 0, "Five CPUs and their sum");
    return 0;
}

static void mon_count_opens(xbool_t bCount)
{
    if (bCount) g_nLabelOpens = g_nInputOpens = g_nCoreIDOpens = 0;
    g_bCountOpens = bCount;
}

/* A CPU has the reading of its own core's sensor, and a sensor of its core with no valid reading gives way to the
   next one, wherever it is; a core with no sensor has none. One sample reads each label once however many CPUs share
   the sensors: every CPU used to read all of them again, cores times sensors file reads a sample. */
static int XTest_core_temperatures(void)
{
    xmon_stats_t stats;
    CHECK(mon_begin(&stats) == 0 && mon_five_cpus() == 0, "Create a fixture of five CPUs");
    CHECK(mon_write("/sys/devices/system/cpu/cpu0/topology/core_id", "0\n") == 0 &&
        mon_write("/sys/devices/system/cpu/cpu1/topology/core_id", "1\n") == 0 &&
        mon_write("/sys/devices/system/cpu/cpu2/topology/core_id", "0\n") == 0 &&
        mon_write("/sys/devices/system/cpu/cpu4/topology/core_id", "7\n") == 0, "Siblings, no topology, a core with no sensor");
    CHECK(mon_write("/sys/class/hwmon/hwmon0/name", "coretemp\n") == 0 &&
        mon_write("/sys/class/hwmon/hwmon0/temp1_label", "Package id 0\n") == 0 &&
        mon_write("/sys/class/hwmon/hwmon0/temp1_input", "55000\n") == 0 &&
        mon_write("/sys/class/hwmon/hwmon0/temp2_label", "Core 0\n") == 0 &&
        mon_write("/sys/class/hwmon/hwmon0/temp2_input", "41000\n") == 0 &&
        mon_write("/sys/class/hwmon/hwmon0/temp3_label", "Core 1\n") == 0 &&
        mon_write("/sys/class/hwmon/hwmon0/temp3_input", "42000\n") == 0 &&
        mon_write("/sys/class/hwmon/hwmon0/temp4_label", "Core 3\n") == 0 &&
        mon_write("/sys/class/hwmon/hwmon0/temp4_input", "0\n") == 0, "A package, two cores and one with no reading");
    CHECK(mon_write("/sys/class/hwmon/hwmon1/temp1_label", "Core 3\n") == 0 &&
        mon_write("/sys/class/hwmon/hwmon1/temp1_input", "43000\n") == 0, "That core's reading on another sensor");

    mon_count_opens(XTRUE);
    XMon_UpdateStats(&stats);
    mon_count_opens(XFALSE);

    xcpu_stats_t copy = {0};
    const uint32_t nExpected[] = { 41000, 42000, 41000, 43000, 0 };
    int nCores = XMon_GetCPUStats(&stats, &copy);
    xbool_t bValid = nCores == 5 && copy.sum.nTemperature == 55000;
    for (int i = 0; bValid && i < 5; i++)
    {
        xcpu_info_t *pCore = XArray_GetData(&copy.cores, i);
        bValid = pCore != NULL && pCore->nID == i && pCore->nTemperature == nExpected[i];
    }
    if (nCores > 0) XArray_Destroy(&copy.cores);
    mon_end(&stats);

    CHECK(bValid, "The sum has the package's reading and each CPU its own core's");
    CHECK(g_nLabelOpens == 5 && g_nInputOpens <= 5 && g_nCoreIDOpens == 5, "Each label, input and CPU is read once a sample");
    return 0;
}

/* With no "Core N" sensor, as with k10temp and most ARM sensors, which core a CPU is does not matter: nothing reads it */
static int XTest_package_only(void)
{
    xmon_stats_t stats;
    CHECK(mon_begin(&stats) == 0 && mon_five_cpus() == 0, "Create a fixture of five CPUs");
    CHECK(mon_write("/sys/devices/system/cpu/cpu0/topology/core_id", "0\n") == 0, "A CPU with its topology");
    CHECK(mon_write("/sys/class/hwmon/hwmon0/name", "k10temp\n") == 0 &&
        mon_write("/sys/class/hwmon/hwmon0/temp1_label", "Tctl\n") == 0 &&
        mon_write("/sys/class/hwmon/hwmon0/temp1_input", "61000\n") == 0 &&
        mon_write("/sys/class/hwmon/hwmon0/temp3_label", "Tccd1\n") == 0 &&
        mon_write("/sys/class/hwmon/hwmon0/temp3_input", "50000\n") == 0, "A package sensor and a die one, no cores");

    mon_count_opens(XTRUE);
    XMon_UpdateStats(&stats);
    mon_count_opens(XFALSE);

    xbool_t bValid = stats.cpuStats.sum.nTemperature == 61000 && stats.cpuStats.cores.nUsed == 5;
    for (size_t i = 0; bValid && i < 5; i++)
    {
        xcpu_info_t *pCore = XArray_GetData(&stats.cpuStats.cores, i);
        bValid = pCore != NULL && !pCore->nTemperature;
    }
    mon_end(&stats);

    CHECK(bValid, "The sum has the package's reading and no CPU has one");
    CHECK(g_nLabelOpens == 2 && !g_nCoreIDOpens, "Each label is read once, and no CPU's core");
    return 0;
}

/* A package sensor with no valid reading gives way to the next one with its label, and the label to one below it
   only when none has a reading: here neither kind has a name to fall back on */
static int XTest_package_fallthrough(void)
{
    xmon_stats_t stats;
    CHECK(mon_begin(&stats) == 0, "Create the fixture");
    CHECK(mon_write("/sys/class/hwmon/hwmon0/temp1_label", "Package id 0\n") == 0 &&
        mon_write("/sys/class/hwmon/hwmon0/temp1_input", "0\n") == 0 &&
        mon_write("/sys/class/hwmon/hwmon0/temp2_label", "Package id 1\n") == 0 &&
        mon_write("/sys/class/hwmon/hwmon0/temp2_input", "52000\n") == 0 &&
        mon_write("/sys/class/hwmon/hwmon0/temp3_label", "Tctl\n") == 0 &&
        mon_write("/sys/class/hwmon/hwmon0/temp3_input", "99000\n") == 0, "Two package sensors, one of them dead, and a Tctl");
    XMon_UpdateStats(&stats);
    uint32_t nTemperature = stats.cpuStats.sum.nTemperature;
    mon_end(&stats);
    CHECK(nTemperature == 52000, "The package sensor with a reading is the one taken");
    return 0;
}

/* Of the sensors a walk comes to, the first with a valid reading is the one taken, for the package and for each core,
   whatever comes after it, as each CPU's own walk did; one sample reads each label once and each input at most once.
   The walk goes in name order here: a dead sensor comes before a live one, and a second live one after it. */
static int XTest_sensor_order(void)
{
    xmon_stats_t stats;
    CHECK(mon_begin(&stats) == 0, "Create the fixture");
    CHECK(mon_write("/proc/stat", "cpu 10 0 10 80 0 0 0 0 0 0\ncpu0 1 0 1 8 0 0 0 0 0 0\ncpu1 1 0 1 8 0 0 0 0 0 0\n"
        "cpu2 1 0 1 8 0 0 0 0 0 0\n") == 0, "Three CPUs and their sum");
    CHECK(mon_write("/sys/devices/system/cpu/cpu0/topology/core_id", "0\n") == 0 &&
        mon_write("/sys/devices/system/cpu/cpu1/topology/core_id", "1\n") == 0 &&
        mon_write("/sys/devices/system/cpu/cpu2/topology/core_id", "0\n") == 0, "Core 1 between two siblings of core 0");
    CHECK(mon_write("/sys/class/hwmon/hwmon0/temp1_label", "Core 9 CPU\n") == 0 &&
        mon_write("/sys/class/hwmon/hwmon0/temp1_input", "0\n") == 0 &&
        mon_write("/sys/class/hwmon/hwmon0/temp2_label", "Package Tctl\n") == 0 &&
        mon_write("/sys/class/hwmon/hwmon0/temp2_input", "0\n") == 0 &&
        mon_write("/sys/class/hwmon/hwmon0/temp3_label", "Package id 0\n") == 0 &&
        mon_write("/sys/class/hwmon/hwmon0/temp3_input", "0\n") == 0 &&
        mon_write("/sys/class/hwmon/hwmon0/temp4_label", "Core 0\n") == 0 &&
        mon_write("/sys/class/hwmon/hwmon0/temp4_input", "0\n") == 0, "Dead sensors first, two of them of two kinds");
    CHECK(mon_write("/sys/class/hwmon/hwmon1/temp1_label", "Core 0\n") == 0 &&
        mon_write("/sys/class/hwmon/hwmon1/temp1_input", "41000\n") == 0 &&
        mon_write("/sys/class/hwmon/hwmon1/temp2_label", "Core 1\n") == 0 &&
        mon_write("/sys/class/hwmon/hwmon1/temp2_input", "42000\n") == 0 &&
        mon_write("/sys/class/hwmon/hwmon1/temp3_label", "Package id 1\n") == 0 &&
        mon_write("/sys/class/hwmon/hwmon1/temp3_input", "52000\n") == 0, "Then the live ones");
    CHECK(mon_write("/sys/class/hwmon/hwmon2/temp1_label", "Core 0\n") == 0 &&
        mon_write("/sys/class/hwmon/hwmon2/temp1_input", "47000\n") == 0 &&
        mon_write("/sys/class/hwmon/hwmon2/temp2_label", "Package id 2\n") == 0 &&
        mon_write("/sys/class/hwmon/hwmon2/temp2_input", "53000\n") == 0, "And live ones the walk comes to too late");

    g_bSortDirs = XTRUE;
    mon_count_opens(XTRUE);
    XMon_UpdateStats(&stats);
    mon_count_opens(XFALSE);
    g_bSortDirs = XFALSE;

    const uint32_t nExpected[] = { 41000, 42000, 41000 };
    xbool_t bValid = stats.cpuStats.sum.nTemperature == 52000 && stats.cpuStats.cores.nUsed == 3;
    for (size_t i = 0; bValid && i < 3; i++)
    {
        xcpu_info_t *pCore = XArray_GetData(&stats.cpuStats.cores, i);
        bValid = pCore != NULL && pCore->nTemperature == nExpected[i];
    }
    mon_end(&stats);

    CHECK(bValid, "The package and each core have the first valid reading of the walk");
    CHECK(g_nLabelOpens == 9 && g_nInputOpens == 7 && g_nCoreIDOpens == 3, "Each label is read once, each input at most once");
    return 0;
}

/* The table keeps interfaces in the order they first came, the directory lists them in its own: an interface the
   directory lists before one that came first is found in the table all the same, and keeps its counters and rates */
static int XTest_network_order(void)
{
    xmon_stats_t stats;
    CHECK(mon_begin(&stats) == 0, "Create the fixture");
    CHECK(mon_write("/sys/class/net/xutils2/statistics/rx_bytes", "100\n") == 0, "An interface that comes first");

    g_bSortDirs = XTRUE;
    XMon_UpdateStats(&stats);
    CHECK(mon_write("/sys/class/net/xutils1/statistics/rx_bytes", "1000\n") == 0, "One the directory lists before it");
    XMon_UpdateStats(&stats);
    CHECK(mon_write("/sys/class/net/xutils1/statistics/rx_bytes", "4000\n") == 0 &&
        mon_write("/sys/class/net/xutils2/statistics/rx_bytes", "400\n") == 0, "Traffic on both");
    XMon_UpdateStats(&stats);
    g_bSortDirs = XFALSE;

    xarray_t copy;
    int nCount = XMon_GetNetworkStats(&stats, &copy);
    xnet_iface_t *pFirst = nCount == 2 ? XArray_GetData(&copy, 0) : NULL;
    xnet_iface_t *pSecond = nCount == 2 ? XArray_GetData(&copy, 1) : NULL;
    xbool_t bValid = pFirst != NULL && pSecond != NULL && !strcmp(pFirst->sName, "xutils2") &&
        !strcmp(pSecond->sName, "xutils1") && pFirst->nBytesReceived == 400 && pFirst->nBytesReceivedPerSec == 300 &&
        pSecond->nBytesReceived == 4000 && pSecond->nBytesReceivedPerSec == 3000;
    if (nCount > 0) XArray_Destroy(&copy);
    mon_end(&stats);

    CHECK(bValid, "Each interface once, in the order it came, with its own rate");
    return 0;
}

/* More cores than one sample keeps readings for: the ones past them are found by a walk of their own */
static int XTest_core_overflow(void)
{
    xmon_stats_t stats;
    CHECK(mon_begin(&stats) == 0, "Create a fixture of many cores");
    static char data[65536];
    size_t nUsed = (size_t)snprintf(data, sizeof(data), "cpu 10 0 10 80 0 0 0 0 0 0\n");
    for (int i = 0; i < 520; i++)
    {
        char path[256], value[32];
        nUsed += (size_t)snprintf(data + nUsed, sizeof(data) - nUsed, "cpu%d 1 0 1 8 0 0 0 0 0 0\n", i);
        snprintf(path, sizeof(path), "/sys/class/hwmon/hwmon0/temp%d_label", i + 1);
        snprintf(value, sizeof(value), "Core %d\n", i);
        CHECK(mon_write(path, value) == 0, "Label one core");
        snprintf(path, sizeof(path), "/sys/class/hwmon/hwmon0/temp%d_input", i + 1);
        snprintf(value, sizeof(value), "%d\n", 30000 + i);
        CHECK(mon_write(path, value) == 0, "Give it a reading of its own");
    }
    CHECK(nUsed < sizeof(data) && mon_write("/proc/stat", data) == 0, "One CPU for each core");

    XMon_UpdateStats(&stats);
    xbool_t bValid = stats.cpuStats.cores.nUsed == 520;
    for (size_t i = 0; bValid && i < 520; i++)
    {
        xcpu_info_t *pCore = XArray_GetData(&stats.cpuStats.cores, i);
        bValid = pCore != NULL && pCore->nTemperature == 30000 + i;
    }
    mon_end(&stats);

    CHECK(bValid, "Every CPU has its own core's reading, past the ones a sample keeps too");
    return 0;
}

/* The kernel counts in 64 bits. A /proc/stat field past 2^32 is cut to the 32 bits it has, as 64-bit glibc's %u did,
   where 32-bit glibc's clipped it to UINT32_MAX for good. The process's own times keep all 64 bits: 32-bit systems
   scanned half of each and left the rest to the stack. */
static int XTest_counter_width(void)
{
    xmon_stats_t stats;
    CHECK(mon_begin(&stats) == 0, "Create the wide counter fixture");
    CHECK(mon_write("/proc/stat", "cpu 4294967301 0 10 80 0 0 0 0 0 0\ncpu0 4294967301 0 10 80 0 0 0 0 0 0\n") == 0 &&
        mon_write("/proc/self/stat", "1 (worker) S 0 0 0 0 -1 0 0 0 0 0 5000000000 6000000000 -7 8000000000\n") == 0,
        "Counters past 32 bits");

    XMon_UpdateStats(&stats);
    xcpu_info_t *pCore = XArray_GetData(&stats.cpuStats.cores, 0);
    xbool_t bCut = stats.cpuStats.sum.nUserSpaceRaw == 5 && stats.cpuStats.sum.nTotalRaw == 95 && pCore != NULL &&
        pCore->nUserSpaceRaw == 5 && pCore->nTotalRaw == 95;
    xproc_info_t *pUsage = &stats.cpuStats.usage;
    xbool_t bWhole = pUsage->nUserSpace == UINT64_C(5000000000) && pUsage->nKernelSpace == UINT64_C(6000000000) &&
        pUsage->nUserSpaceChilds == -7 && pUsage->nKernelSpaceChilds == INT64_C(8000000000);
    mon_end(&stats);

    CHECK(bCut, "A CPU counter keeps its low 32 bits");
    CHECK(bWhole, "The process's times keep all of theirs");
    return 0;
}

/* A field is the name at the start of a line. A search anywhere took the first place the name was: the status line of
   a process named after a field, or the end of a longer name, as Cached is of SwapCached. */
static int XTest_named_fields(void)
{
    xmon_stats_t stats;
    CHECK(mon_begin(&stats) == 0, "Create the memory fixture");
    CHECK(mon_write("/proc/self/status", "Name:\tVmRSS VmSize\nUmask:\t0022\nVmSize:\t600 kB\nVmRSS:\t300 kB\n") == 0 &&
        mon_write("/proc/meminfo", "MemTotal: 10000 kB\nSwapCached: 4 kB\nCached: 120 kB\nMemFree: 2000 kB\n"
        "ShmemHugePages: 77 kB\nShmem: 30 kB\n") == 0, "A process named after two fields, and names that end or start others");

    XMon_UpdateStats(&stats);
    xmem_info_t memory;
    XMon_GetMemoryInfo(&stats, &memory);
    mon_end(&stats);

    CHECK(memory.nResidentMemory == 300 && memory.nVirtualMemory == 600, "The process's sizes are its own");
    CHECK(memory.nMemoryCached == 120 && memory.nSwapCached == 4 && memory.nMemoryFree == 2000 && memory.nMemoryShared == 30,
        "So is each system figure");
    CHECK(!memory.nSwapTotal && !memory.nBuffers, "A field that is not there reads 0");
    return 0;
}

/* The load average and the system's memory are taken whatever happened to the monitored process: one that had exited
   stopped the load average with it */
static int XTest_process_gone(void)
{
    xmon_stats_t stats;
    CHECK(mon_begin(&stats) == 0, "Create the fixture");
    XMon_UpdateStats(&stats);

    stats.nPID = 4242;
    CHECK(mon_write("/proc/loadavg", "4.5 5.5 6.5 1/1 1\n") == 0 &&
        mon_write("/proc/meminfo", "MemTotal: 10000 kB\nMemFree: 1000 kB\n") == 0, "The system moves on, the process is gone");
    XMon_UpdateStats(&stats);

    xmem_info_t memory;
    XMon_GetMemoryInfo(&stats, &memory);
    xbool_t bLoads = XU32ToFloat(stats.cpuStats.nLoadAvg[0]) == 4.5f && XU32ToFloat(stats.cpuStats.nLoadAvg[1]) == 5.5f &&
        XU32ToFloat(stats.cpuStats.nLoadAvg[2]) == 6.5f;
    xbool_t bKept = stats.cpuStats.usage.nUserSpace == 2 && stats.cpuStats.usage.nKernelSpaceChilds == 7 &&
        memory.nResidentMemory == 300 && memory.nVirtualMemory == 600;
    mon_end(&stats);

    CHECK(bLoads && memory.nMemoryFree == 1000, "The load averages and the system's memory are new");
    CHECK(bKept, "The process's figures are its last ones");
    return 0;
}

/* A total of 2 TiB or more does not fit an int: cast, it came back negative or 0, and 0 says there is no sample */
static int XTest_memory_large(void)
{
    const struct { const char *pInfo; uint64_t nTotal; int nReturn; } cases[] = {
        { "MemTotal: 1073741824 kB\n", UINT64_C(1073741824), 1073741824 },
        { "MemTotal: 3221225472 kB\n", UINT64_C(3221225472), INT_MAX },
        { "MemTotal: 4294967296 kB\n", UINT64_C(4294967296), INT_MAX }
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++)
    {
        xmon_stats_t stats;
        CHECK(mon_begin(&stats) == 0 && mon_write("/proc/meminfo", cases[i].pInfo) == 0, "A machine with a lot of memory");
        XMon_UpdateStats(&stats);
        xmem_info_t memory;
        int nReturn = XMon_GetMemoryInfo(&stats, &memory);
        mon_end(&stats);
        CHECK(nReturn == cases[i].nReturn && memory.nMemoryTotal == cases[i].nTotal, "The total is whole, its int is positive");
    }
    return 0;
}

/* A snapshot that could copy nothing says so and leaves nothing to destroy: the network one kept its empty table */
static int XTest_snapshot_empty(void)
{
    xmon_stats_t stats;
    CHECK(mon_begin(&stats) == 0 && mon_network("100\n", "20\n") == 0, "One CPU and one interface");
    XMon_UpdateStats(&stats);

    xbool_t bNetEmpty = XFALSE, bCPUEmpty = XFALSE;
    for (size_t i = 1; i <= 4; i++)
    {
        xarray_t ifaces;
        xcpu_stats_t cpu = {0};
        g_nFailAlloc = i;
        g_nAllocCount = 0;
        g_bCountAlloc = XTRUE;
        int nIfaces = XMon_GetNetworkStats(&stats, &ifaces);
        g_nAllocCount = 0;
        int nCores = XMon_GetCPUStats(&stats, &cpu);
        g_bCountAlloc = XFALSE;

        CHECK(nIfaces == 1 || (!nIfaces && ifaces.pData == NULL && ifaces.pPool == NULL), "No interface leaves no table");
        CHECK(nCores == 1 || ((nCores == -1 || nCores == -2) && cpu.cores.pData == NULL), "No core leaves no table");
        if (nIfaces > 0) XArray_Destroy(&ifaces);
        else bNetEmpty = XTRUE;
        if (nCores > 0) XArray_Destroy(&cpu.cores);
        else bCPUEmpty |= nCores == -2;
    }
    mon_end(&stats);

    CHECK(bNetEmpty && bCPUEmpty, "Both snapshots met a copy that failed");
    return 0;
}

/* The live tables come from the heap. A pool takes a block back only when it was its last, and the tables free
   entries anywhere as interfaces come and go: with containers starting and stopping, the pool grew without end. Every
   sample has each interface there is once, with its own counters, wherever the walk finds it. */
static int XTest_network_churn(void)
{
    xmon_stats_t stats;
    CHECK(mon_begin(&stats) == 0, "Create an empty network");
    CHECK(stats.netIfaces.pPool == NULL && stats.cpuStats.cores.pPool == NULL, "Neither live table is a pool");

    uint64_t nRand = UINT64_C(0x2545F4914F6CDD1D);
    unsigned char present[24] = {0};
    int64_t values[24] = {0};

    for (int nSample = 0; nSample < 120; nSample++)
    {
        unsigned char touched[24] = {0};
        for (int k = 0; k < 3; k++)
        {
            nRand ^= nRand << 13;
            nRand ^= nRand >> 7;
            nRand ^= nRand << 17;
            int i = (int)(nRand % 24);
            if (touched[i]++) continue;

            char path[256], value[32];
            if (present[i])
            {
                snprintf(path, sizeof(path), "%s/sys/class/net/xutils%02d", g_sRoot, i);
                CHECK(XDir_Remove(path) == XSTDOK, "An interface goes");
                present[i] = 0;
                continue;
            }

            values[i] = 1000 + nSample;
            snprintf(path, sizeof(path), "/sys/class/net/xutils%02d/statistics/rx_bytes", i);
            snprintf(value, sizeof(value), "%d\n", (int)values[i]);
            CHECK(mon_write(path, value) == 0, "An interface comes");
            present[i] = 1;
        }

        XMon_UpdateStats(&stats);
        xarray_t copy;
        int nCount = XMon_GetNetworkStats(&stats, &copy), nPresent = 0;
        for (int i = 0; i < 24; i++) nPresent += present[i];

        unsigned char seen[24] = {0};
        xbool_t bValid = nCount == nPresent;
        for (int i = 0; bValid && i < nCount; i++)
        {
            xnet_iface_t *pIface = XArray_GetData(&copy, i);
            int nID = -1;
            bValid = pIface != NULL && sscanf(pIface->sName, "xutils%d", &nID) == 1 && nID >= 0 && nID < 24 &&
                present[nID] && !seen[nID]++ && pIface->nBytesReceived == values[nID] && !pIface->nBytesReceivedPerSec;
        }
        if (nCount > 0) XArray_Destroy(&copy);
        CHECK(bValid, "The sample has every interface once, with its own counters and no traffic it did not have");
    }

    CHECK(stats.netIfaces.pPool == NULL, "The table is still not a pool");
    mon_end(&stats);
    return 0;
}

static void *mon_network_reader(void *pData)
{
    mon_reader_t *pReader = pData;
    do
    {
        /* Each sample gives an interface as much received as sent: a copy of one that is being written does not have it */
        xarray_t copy;
        int nCount = XMon_GetNetworkStats(pReader->pStats, &copy);
        unsigned char seen[4] = {0};
        if (nCount < 1 || nCount > 4 || copy.nUsed != (size_t)nCount) pReader->bFailed = XTRUE;

        for (int i = 0; i < nCount; i++)
        {
            xnet_iface_t *pIface = XArray_GetData(&copy, i);
            int nID = -1;
            if (pIface == NULL || sscanf(pIface->sName, "xutils%d", &nID) != 1 || nID < 0 || nID > 3 || seen[nID]++ ||
                !pIface->bActive || pIface->nBytesReceived != pIface->nBytesSent) pReader->bFailed = XTRUE;
        }

        if (!seen[0]) pReader->bFailed = XTRUE;
        if (nCount > 0) XArray_Destroy(&copy);
        XSYNC_ATOMIC_ADD(&pReader->nReady, 1);
        xusleep(100);
    } while (!XSYNC_ATOMIC_GET(&pReader->nStop));
    return NULL;
}

/* Interfaces come, go and count while another thread takes snapshots, with no lock of its own: the getter has it all.
   The samples go on until the reader has had enough of them, however slow the machine. */
static int XTest_network_concurrent(void)
{
    xmon_stats_t stats;
    CHECK(mon_begin(&stats) == 0 && mon_network("1\n", "1\n") == 0, "Create an interface that stays");
    XMon_UpdateStats(&stats);

    mon_reader_t reader = {.pStats = &stats};
    pthread_t thread;
    CHECK(!pthread_create(&thread, NULL, mon_network_reader, &reader), "Start an independent snapshot consumer");

    for (int i = 2; i < 34 || XSYNC_ATOMIC_GET(&reader.nReady) < 32; i++)
    {
        char path[256], value[32];
        int nID = 1 + i % 3;
        snprintf(value, sizeof(value), "%d\n", i);
        CHECK(mon_network(value, value) == 0, "Traffic on the one that stays");

        if (i / 3 % 2)
        {
            snprintf(path, sizeof(path), "%s/sys/class/net/xutils%d", g_sRoot, nID);
            if (XPath_Exists(path)) CHECK(XDir_Remove(path) == XSTDOK, "Another goes");
        }
        else
        {
            snprintf(path, sizeof(path), "/sys/class/net/xutils%d/statistics/rx_bytes", nID);
            CHECK(mon_write(path, value) == 0, "Another comes, with what it received");
            snprintf(path, sizeof(path), "/sys/class/net/xutils%d/statistics/tx_bytes", nID);
            CHECK(mon_write(path, value) == 0, "And as much sent");
        }

        XMon_UpdateStats(&stats);
    }

    XSYNC_ATOMIC_SET(&reader.nStop, 1);
    CHECK(!pthread_join(thread, NULL), "Join the snapshot consumer before destroying the monitor");
    mon_end(&stats);
    CHECK(!reader.bFailed, "Every snapshot has each interface once, whole, and the one that stays");
    return 0;
}

/* While nothing is loaded the wait sleeps between checks, or without an interval yields. The sampler is held in a
   read the wait's first sleep or yield lets go of, so the wait has gone through it, and only it can end the wait.
   The time slept stops at UINT32_MAX: it wrapped round to a short one. */
static int XTest_wait_paths(void)
{
    xmon_stats_t stats;
    CHECK(mon_begin(&stats) == 0 && mon_network("100\n", "20\n") == 0, "A sampler with a read to hold");

    for (int nRound = 0; nRound < 3; nRound++)
    {
        XSYNC_ATOMIC_SET(&g_nBlocked, 0);
        XSYNC_ATOMIC_SET(&g_nBlockRead, 1);
        if (!nRound) CHECK(XMon_StartMonitoring(&stats, 1000, 0) > 0, "Start a sampler");
        while (!XSYNC_ATOMIC_GET(&g_nBlocked)) xusleep(100);

        XSYNC_ATOMIC_SET(&stats.nLoadDone, XFALSE);
        g_nReleases = 0;
        if (nRound == 1) g_bReleaseOnYield = XTRUE;
        else g_nSleepsToRelease = nRound ? 2 : 1;
        g_bFakeSleep = nRound == 2;

        const uint32_t nIntervals[] = { 1000, 0, UINT32_MAX - 5 };
        uint32_t nSlept = XMon_WaitLoad(&stats, nIntervals[nRound]);
        g_bFakeSleep = g_bReleaseOnYield = XFALSE;

        const uint32_t nExpected[] = { 1000, 0, UINT32_MAX };
        CHECK(g_nReleases == 1 && XSYNC_ATOMIC_GET(&stats.nLoadDone) == XTRUE, "The wait let the sampler go and saw it load");
        CHECK(nRound ? nSlept == nExpected[nRound] : nSlept >= nExpected[nRound], "It reports the time it slept");
    }

    XMon_StopMonitoring(&stats, 1000);
    CHECK(XSYNC_ATOMIC_GET(&stats.monitoring.nStatus) == XTASK_STAT_STOPPED, "The sampler stops");
    mon_end(&stats);
    return 0;
}

XTEST_MAIN(
    XTEST_CASE(temperature_labels),
    XTEST_CASE(temperature_names),
    XTEST_CASE(temperature_bounds),
    XTEST_CASE(sensor_index),
    XTEST_CASE(cpu_counters),
    XTEST_CASE(cpu_fields),
    XTEST_CASE(cpu_lines),
    XTEST_CASE(cpu_backwards),
    XTEST_CASE(cpu_wide),
    XTEST_CASE(process_names),
    XTEST_CASE(cpu_hotplug),
    XTEST_CASE(cpu_sparse),
    XTEST_CASE(cpu_large),
    XTEST_CASE(load_invalid),
    XTEST_CASE(cpu_faults),
    XTEST_CASE(cpu_read_error),
    XTEST_CASE(cpu_concurrent),
    XTEST_CASE(network_rates),
    XTEST_CASE(network_members),
    XTEST_CASE(network_large),
    XTEST_CASE(growth_faults),
    XTEST_CASE(snapshot_io),
    XTEST_CASE(memory),
    XTEST_CASE(init_garbage),
    XTEST_CASE(core_temperatures),
    XTEST_CASE(package_only),
    XTEST_CASE(package_fallthrough),
    XTEST_CASE(sensor_order),
    XTEST_CASE(network_order),
    XTEST_CASE(core_overflow),
    XTEST_CASE(counter_width),
    XTEST_CASE(named_fields),
    XTEST_CASE(process_gone),
    XTEST_CASE(memory_large),
    XTEST_CASE(snapshot_empty),
    XTEST_CASE(network_churn),
    XTEST_CASE(network_concurrent),
    XTEST_CASE(wait_paths)
)
