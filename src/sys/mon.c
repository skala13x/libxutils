/*!
 *  @file libxutils/src/sys/mon.c
 *
 *  This source is part of the "libxutils" project
 *  2015-2020  Sandro Kalatozishvili (s.kalatoz@gmail.com)
 *
 * @brief xutils resource monitor implementation.
 * CPU usage, network usage, memory usage, etc...
 */

#include "xstd.h"
#include "addr.h"
#include "type.h"
#include "str.h"
#include "mon.h"
#include "xfs.h"

#define XPROC_BUFFER_SIZE           2048
#define XSYS_CLASS_HWMON            "/sys/class/hwmon"
#define XSYS_CPU_TOPOLOGY_CORE      "/sys/devices/system/cpu/cpu%d/topology/core_id"

/* The "Core N" readings one sample keeps. A core past them is looked up by a walk of its own, as every core was. */
#define XMON_CORE_TEMPS             512

/* The labels a package sensor goes by, the most specific first */
#define XMON_PACKAGE_LABELS         4

void XMon_ClearCb(xarray_data_t *pArrData)
{
    if (pArrData == NULL) return;
    free(pArrData->pData);
}

#ifndef _WIN32
/* The temperatures of one sample. Each CPU used to walk all of /sys/class/hwmon for its own, reading every label
   there again: cores times sensors file reads a sample, most of the sampler's time, and all of it on a machine with
   no "Core N" sensors at all. One walk now reads each label once and keeps the first reading of each package label
   and of each core in the order every walk went, so every CPU still gets what its own walk found. */
typedef struct XMonSensors {
    xbool_t bScanned;
    xbool_t bTruncated;
    size_t nCores;
    size_t nHint;
    uint32_t nPackage[XMON_PACKAGE_LABELS];
    struct {
        int nCoreID;
        uint32_t nTemperature;
    } cores[XMON_CORE_TEMPS];
} xmon_sensors_t;

/* Stores pData in pArr, whose clearCb is XMon_ClearCb(). Whatever happens, pData is no longer the caller's: an
   entry that XArray_Add() has no room for goes to the callback, which frees pData, so pData is freed here only
   when no entry could be made for it. Freeing it after any failed XArray_AddData() freed it twice whenever the
   array could not grow. */
static XSTATUS XMon_AddItem(xarray_t *pArr, void *pData)
{
    xarray_data_t *pItem = XArray_NewData(pArr, pData, 0, 0);
    if (pItem == NULL)
    {
        free(pData);
        return XSTDERR;
    }

    return XArray_Add(pArr, pItem) < 0 ? XSTDERR : XSTDOK;
}

/* Whether the sampler is running, or about to: a task in any other state never loads anything again */
static xbool_t XMon_IsRunning(xtask_t *pTask)
{
    xatomic_t nStatus = XSYNC_ATOMIC_GET(&pTask->nStatus);
    return nStatus == XTASK_STAT_CREATED || nStatus == XTASK_STAT_ACTIVE || nStatus == XTASK_STAT_PAUSED;
}

/* The sampler writes what the getters read under netLock, and each getter copies it under the same lock, so a caller
   has nothing to synchronize. Only what is read without the lock is atomic: nLoadDone and the status of the task. */
int XMon_GetMemoryInfo(xmon_stats_t *pStats, xmem_info_t *pMemInfo)
{
    XCHECK_NL((pStats != NULL && pMemInfo != NULL), 0);

    XSync_Lock(&pStats->netLock);
    *pMemInfo = pStats->memInfo;
    XSync_Unlock(&pStats->netLock);

    /* A total of 2 TiB or more is past an int: cast, it came back negative, or as 0, which says there is no sample */
    return pMemInfo->nMemoryTotal > INT_MAX ? INT_MAX : (int)pMemInfo->nMemoryTotal;
}

int XMon_GetCPUStats(xmon_stats_t *pStats, xcpu_stats_t *pCpuStats)
{
    XCHECK_NL((pStats != NULL && pCpuStats != NULL), XSTDERR);
    pCpuStats->nLoadAvg[0] = pCpuStats->nLoadAvg[1] = 0;
    pCpuStats->nLoadAvg[2] = pCpuStats->cores.nUsed = 0;
    pCpuStats->nCoreCount = 0;

    XSync_Lock(&pStats->netLock);
    size_t i, nCPUCores = pStats->cpuStats.cores.nUsed;

    if (!nCPUCores)
    {
        XSync_Unlock(&pStats->netLock);
        return 0;
    }

    if (XArray_InitPool(&pCpuStats->cores, 0, 1, 0) == NULL)
    {
        XSync_Unlock(&pStats->netLock);
        return -1;
    }

    pCpuStats->cores.clearCb = XMon_ClearCb;
    pCpuStats->usage = pStats->cpuStats.usage;
    pCpuStats->sum = pStats->cpuStats.sum;

    for (i = 0; i < nCPUCores; i++)
    {
        xcpu_info_t *pSrcInfo = (xcpu_info_t*)XArray_GetData(&pStats->cpuStats.cores, i);
        if (pSrcInfo == NULL) continue;

        xcpu_info_t *pDstInfo = (xcpu_info_t*)malloc(sizeof(xcpu_info_t));
        if (pDstInfo == NULL) continue;

        *pDstInfo = *pSrcInfo;
        XMon_AddItem(&pCpuStats->cores, pDstInfo);
    }

    pCpuStats->nLoadAvg[0] = pStats->cpuStats.nLoadAvg[0];
    pCpuStats->nLoadAvg[1] = pStats->cpuStats.nLoadAvg[1];
    pCpuStats->nLoadAvg[2] = pStats->cpuStats.nLoadAvg[2];
    XSync_Unlock(&pStats->netLock);

    pCpuStats->nCoreCount = pCpuStats->cores.nUsed;
    if (pCpuStats->nCoreCount) return pCpuStats->nCoreCount;

    XArray_Destroy(&pCpuStats->cores);
    return -2;
}

int XMon_GetNetworkStats(xmon_stats_t *pStats, xarray_t *pIfaces)
{
    XCHECK_NL((pStats != NULL && pIfaces != NULL), 0);
    XSync_Lock(&pStats->netLock);

    if (!pStats->netIfaces.nUsed ||
        !XArray_InitPool(pIfaces, 0, 1, 0))
    {
        XSync_Unlock(&pStats->netLock);
        return 0;
    }

    pIfaces->clearCb = XMon_ClearCb;
    size_t i, nUsed = pStats->netIfaces.nUsed;

    for (i = 0; i < nUsed; i++)
    {
        xnet_iface_t *pSrcIface = (xnet_iface_t*)XArray_GetData(&pStats->netIfaces, i);
        if (pSrcIface == NULL || !pSrcIface->bActive) continue;

        xnet_iface_t *pDstIface = (xnet_iface_t*)malloc(sizeof(xnet_iface_t));
        if (pDstIface == NULL) continue;

        memcpy(pDstIface, pSrcIface, sizeof(xnet_iface_t));
        XMon_AddItem(pIfaces, pDstIface);
    }

    XSync_Unlock(&pStats->netLock);
    if (pIfaces->nUsed) return (int)pIfaces->nUsed;

    /* 0 tells the caller there is no array to destroy, so none is left behind when no interface could be copied */
    XArray_Destroy(pIfaces);
    return 0;
}

/* The number after "pField:" at the start of a line. A search for the name anywhere took the first place it was
   found, so a process whose name has VmRSS in it read its own name line as its resident size. */
static uint64_t XMon_ParseMemInfo(const char *pBuffer, const char *pField)
{
    size_t nLength = strlen(pField);
    const char *pLine = pBuffer;

    while (pLine != NULL)
    {
        if (!strncmp(pLine, pField, nLength) && pLine[nLength] == ':')
            return atoll(&pLine[nLength + 1]);

        pLine = strchr(pLine, '\n');
        if (pLine != NULL) pLine++;
    }

    return 0;
}

static uint64_t XMon_NetworkRate(int64_t nCurrent, int64_t nPrevious, uint32_t nInterval)
{
    if (!nInterval || nPrevious <= 0 || nCurrent <= nPrevious) return 0;
    uint64_t nDelta = (uint64_t)(nCurrent - nPrevious);
    if (!(nInterval % XMON_INTERVAL_USEC)) return nDelta / (nInterval / XMON_INTERVAL_USEC);

    uint64_t nWhole = nDelta / nInterval;
    uint64_t nFraction = (nDelta % nInterval) * XMON_INTERVAL_USEC / nInterval;

    if (nWhole > (UINT64_MAX - nFraction) / XMON_INTERVAL_USEC) return UINT64_MAX;
    return nWhole * XMON_INTERVAL_USEC + nFraction;
}

/* The slot of the interface named pName, or the count of slots for none. The directory lists the interfaces in the
   order of the last sample, which is the order of the table, so the slot after the last one found is tried first:
   a search of the whole table for each interface was quadratic in them. */
static size_t XMon_FindIface(xarray_t *pIfaces, const char *pName, size_t nHint)
{
    size_t i, nUsed = pIfaces->nUsed;
    xnet_iface_t *pIface;

    if (nHint < nUsed)
    {
        pIface = (xnet_iface_t*)XArray_GetData(pIfaces, nHint);
        if (!strcmp(pIface->sName, pName)) return nHint;
    }

    for (i = 0; i < nUsed; i++)
    {
        pIface = (xnet_iface_t*)XArray_GetData(pIfaces, i);
        if (!strcmp(pIface->sName, pName)) return i;
    }

    return nUsed;
}

static void XMon_UpdateNetworkStats(xmon_stats_t *pStats)
{
    DIR *pDir = opendir(XSYS_CLASS_NET);
    if (pDir == NULL) return;

    xarray_t *pIfaces = &pStats->netIfaces;
    size_t nPrevCount = pIfaces->nUsed;

    unsigned char sActive[256] = {0};
    unsigned char *pActive = nPrevCount > sizeof(sActive) ?
        (unsigned char*)calloc(nPrevCount, 1) : sActive;

    if (pActive == NULL)
    {
        closedir(pDir);
        return;
    }

    uint32_t nInterval = pStats->nIntervalU;
    size_t nHint = 0;

    struct dirent *pEntry = readdir(pDir);
    while(pEntry != NULL)
    {
        /* Found an entry, but ignore . and .. */
        if (!strcmp(".", pEntry->d_name) ||
            !strcmp("..", pEntry->d_name))
        {
            pEntry = readdir(pDir);
            continue;
        }

        char sBuffer[XPROC_BUFFER_SIZE];
        char sIfacePath[XPATH_MAX];

        xnet_iface_t netIface;
        memset(&netIface, 0, sizeof(netIface));

        xstrncpy(netIface.sName, sizeof(netIface.sName), pEntry->d_name);
        xstrncpyf(sIfacePath, sizeof(sIfacePath), "%s/%s/address", XSYS_CLASS_NET, netIface.sName);

        if (XPath_Read(sIfacePath, (uint8_t*)sBuffer, sizeof(sBuffer)) > 0)
        {
            char *pSavePtr = NULL;
            xstrncpy(netIface.sHWAddr, sizeof(netIface.sHWAddr), sBuffer);
            strtok_r(netIface.sHWAddr, "\n", &pSavePtr);
            if (netIface.sHWAddr[0] == '\n') xstrnul(netIface.sHWAddr);
        }

        xstrncpyf(sIfacePath, sizeof(sIfacePath), "%s/%s/type", XSYS_CLASS_NET, netIface.sName);
        if (XPath_Read(sIfacePath, (uint8_t*)sBuffer, sizeof(sBuffer)) > 0) netIface.nType = atol(sBuffer);

        xstrncpyf(sIfacePath, sizeof(sIfacePath), "%s/%s/speed", XSYS_CLASS_NET, netIface.sName);
        if (XPath_Read(sIfacePath, (uint8_t*)sBuffer, sizeof(sBuffer)) > 0) netIface.nBandwidth = atol(sBuffer);

        xstrncpyf(sIfacePath, sizeof(sIfacePath), "%s/%s/statistics/rx_bytes", XSYS_CLASS_NET, netIface.sName);
        if (XPath_Read(sIfacePath, (uint8_t*)sBuffer, sizeof(sBuffer)) > 0) netIface.nBytesReceived = atoll(sBuffer);

        xstrncpyf(sIfacePath, sizeof(sIfacePath), "%s/%s/statistics/tx_bytes", XSYS_CLASS_NET, netIface.sName);
        if (XPath_Read(sIfacePath, (uint8_t*)sBuffer, sizeof(sBuffer)) > 0) netIface.nBytesSent = atoll(sBuffer);

        xstrncpyf(sIfacePath, sizeof(sIfacePath), "%s/%s/statistics/rx_packets", XSYS_CLASS_NET, netIface.sName);
        if (XPath_Read(sIfacePath, (uint8_t*)sBuffer, sizeof(sBuffer)) > 0) netIface.nPacketsReceived = atoll(sBuffer);

        xstrncpyf(sIfacePath, sizeof(sIfacePath), "%s/%s/statistics/tx_packets", XSYS_CLASS_NET, netIface.sName);
        if (XPath_Read(sIfacePath, (uint8_t*)sBuffer, sizeof(sBuffer)) > 0) netIface.nPacketsSent = atoll(sBuffer);

        if (netIface.nBandwidth < 0) netIface.nBandwidth = 0;
        if (!xstrused(netIface.sHWAddr)) xstrncpy(netIface.sHWAddr, sizeof(netIface.sHWAddr), XNET_HWADDR_DEFAULT);

        xstrncpyf(sIfacePath, sizeof(sIfacePath), "%s/%s", XSYS_CLASS_NET, netIface.sName);
        DIR *pIfaceDir = opendir(sIfacePath);

        if (pIfaceDir != NULL)
        {
            struct dirent *pIfaceEntry = readdir(pIfaceDir);
            while(pIfaceEntry != NULL)
            {
                /* Found an entry, but ignore . and .. */
                if (!strcmp(".", pIfaceEntry->d_name) ||
                    !strcmp("..", pIfaceEntry->d_name))
                    {
                        pIfaceEntry = readdir(pIfaceDir);
                        continue;
                    }

                /* The member list is a fixed array: a bridge or bond with more
                   members than it holds must stop filling it, not run past it. */
                if ((!strncmp(pIfaceEntry->d_name, "slave_", 6) ||
                     !strncmp(pIfaceEntry->d_name, "upper_", 6)) &&
                     netIface.nMemberCount < XMEMBERS_MAX)
                {
                    xstrncpy(netIface.sMembers[netIface.nMemberCount++], XNAME_MAX, &pIfaceEntry->d_name[6]);
                }

                pIfaceEntry = readdir(pIfaceDir);
            }

            closedir(pIfaceDir);
        }

        if (XAddr_GetIFCIP(netIface.sName, netIface.sIPAddr, sizeof(netIface.sIPAddr)) <= 0)
            xstrncpy(netIface.sIPAddr, sizeof(netIface.sIPAddr), XNET_IPADDR_DEFAULT);

        XSync_Lock(&pStats->netLock);
        size_t nIndex = XMon_FindIface(pIfaces, netIface.sName, nHint);

        if (nIndex < pIfaces->nUsed)
        {
            xnet_iface_t *pIface = (xnet_iface_t*)XArray_GetData(pIfaces, nIndex);
            netIface.nBytesReceivedPerSec = XMon_NetworkRate(netIface.nBytesReceived, pIface->nBytesReceived, nInterval);
            netIface.nPacketsReceivedPerSec = XMon_NetworkRate(netIface.nPacketsReceived, pIface->nPacketsReceived, nInterval);
            netIface.nBytesSentPerSec = XMon_NetworkRate(netIface.nBytesSent, pIface->nBytesSent, nInterval);
            netIface.nPacketsSentPerSec = XMon_NetworkRate(netIface.nPacketsSent, pIface->nPacketsSent, nInterval);

            memcpy(pIface, &netIface, sizeof(xnet_iface_t));
            pIface->bActive = XTRUE;

            if (nIndex < nPrevCount) pActive[nIndex] = 1;
            nHint = nIndex + 1;
        }
        else
        {
            xnet_iface_t *pNewIface = (xnet_iface_t*)malloc(sizeof(xnet_iface_t));
            if (pNewIface != NULL)
            {
                memcpy(pNewIface, &netIface, sizeof(xnet_iface_t));
                pNewIface->bActive = XTRUE;
                XMon_AddItem(pIfaces, pNewIface);
            }
        }

        XSync_Unlock(&pStats->netLock);
        pEntry = readdir(pDir);
    }

    /* Remove unused interfaces */
    XSync_Lock(&pStats->netLock);
    while (nPrevCount)
    {
        nPrevCount--;
        if (!pActive[nPrevCount]) XArray_Delete(pIfaces, nPrevCount);
    }

    XSync_Unlock(&pStats->netLock);
    closedir(pDir);

    if (pActive != sActive)
        free(pActive);
}

/* Reads every field before taking the lock, so a reader is held up for the stores only and never for the files */
static void XMon_UpdateMemoryInfo(xmon_stats_t *pStats)
{
    char sBuffer[XPROC_BUFFER_SIZE];
    xmem_info_t memInfo;
    memset(&memInfo, 0, sizeof(memInfo));

    if (XPath_Read(XPROC_FILE_MEMINFO, (uint8_t*)sBuffer, sizeof(sBuffer)) <= 0) return;
    memInfo.nMemoryTotal = XMon_ParseMemInfo(sBuffer, "MemTotal");
    memInfo.nMemoryFree = XMon_ParseMemInfo(sBuffer, "MemFree");
    memInfo.nMemoryShared = XMon_ParseMemInfo(sBuffer, "Shmem");
    memInfo.nMemoryCached = XMon_ParseMemInfo(sBuffer, "Cached");
    memInfo.nReclaimable = XMon_ParseMemInfo(sBuffer, "SReclaimable");
    memInfo.nMemoryAvail = XMon_ParseMemInfo(sBuffer, "MemAvailable");
    memInfo.nBuffers = XMon_ParseMemInfo(sBuffer, "Buffers");
    memInfo.nSwapCached = XMon_ParseMemInfo(sBuffer, "SwapCached");
    memInfo.nSwapTotal = XMon_ParseMemInfo(sBuffer, "SwapTotal");
    memInfo.nSwapFree = XMon_ParseMemInfo(sBuffer, "SwapFree");

    char sPath[XPATH_MAX];
    if (pStats->nPID <= 0) xstrncpy(sPath, sizeof(sPath), XPROC_FILE_PIDSTATUS);
    else xstrncpyf(sPath, sizeof(sPath), "/proc/%d/status", pStats->nPID);

    /* A process that could not be read keeps its last figures, the system's are taken all the same */
    xbool_t bProcess = XPath_Read(sPath, (uint8_t*)sBuffer, sizeof(sBuffer)) > 0;
    if (bProcess)
    {
        memInfo.nResidentMemory = XMon_ParseMemInfo(sBuffer, "VmRSS");
        memInfo.nVirtualMemory = XMon_ParseMemInfo(sBuffer, "VmSize");
    }

    XSync_Lock(&pStats->netLock);
    if (!bProcess)
    {
        memInfo.nResidentMemory = pStats->memInfo.nResidentMemory;
        memInfo.nVirtualMemory = pStats->memInfo.nVirtualMemory;
    }

    pStats->memInfo = memInfo;
    XSync_Unlock(&pStats->netLock);
}

static int XMon_ParseHWMONTempIndex(const char *pName, const char *pSuffix)
{
    int nIndex = 0;
    size_t i = 4;

    if (strncmp(pName, "temp", 4)) return 0;
    while (isdigit((unsigned char)pName[i]))
    {
        if (nIndex > (INT_MAX - (pName[i] - '0')) / 10) return 0;
        nIndex = nIndex * 10 + (pName[i] - '0');
        i++;
    }

    if (!nIndex || strcmp(&pName[i], pSuffix)) return 0;
    return nIndex;
}

static uint32_t XMon_ReadHWMONTempInput(const char *pHWMONPath, int nIndex)
{
    char sBuffer[XPROC_BUFFER_SIZE];
    char sPath[XPATH_MAX];

    xstrncpyf(sPath, sizeof(sPath), "%s/temp%d_input", pHWMONPath, nIndex);
    if (XPath_Read(sPath, (uint8_t*)sBuffer, sizeof(sBuffer)) <= 0) return 0;

    errno = 0;
    int64_t nTemperature = strtoll(sBuffer, NULL, 10);
    return errno != ERANGE && nTemperature > 0 && nTemperature <= UINT32_MAX ? (uint32_t)nTemperature : 0;
}

static uint32_t XMon_ReadFirstHWMONTemp(const char *pHWMONPath)
{
    uint32_t nTemperature = XMon_ReadHWMONTempInput(pHWMONPath, 1);
    if (nTemperature) return nTemperature;

    DIR *pDir = opendir(pHWMONPath);
    if (pDir == NULL) return 0;

    struct dirent *pEntry = readdir(pDir);
    while(pEntry != NULL)
    {
        int nIndex = XMon_ParseHWMONTempIndex(pEntry->d_name, "_input");
        if (nIndex > 1)
        {
            nTemperature = XMon_ReadHWMONTempInput(pHWMONPath, nIndex);
            if (nTemperature)
            {
                closedir(pDir);
                return nTemperature;
            }
        }

        pEntry = readdir(pDir);
    }

    closedir(pDir);
    return 0;
}

static xbool_t XMon_HWMONNameIsCPU(const char *pHWMONPath)
{
    char sBuffer[XPROC_BUFFER_SIZE];
    char sPath[XPATH_MAX];

    xstrncpyf(sPath, sizeof(sPath), "%s/name", pHWMONPath);
    if (XPath_Read(sPath, (uint8_t*)sBuffer, sizeof(sBuffer)) <= 0) return XFALSE;

    if (strstr(sBuffer, "coretemp") != NULL) return XTRUE;
    if (strstr(sBuffer, "k10temp") != NULL) return XTRUE;
    if (strstr(sBuffer, "zenpower") != NULL) return XTRUE;
    if (strstr(sBuffer, "acpitz") != NULL) return XTRUE;
    if (strstr(sBuffer, "cpu") != NULL) return XTRUE;

    return strstr(sBuffer, "soc") != NULL ? XTRUE : XFALSE;
}

static uint32_t XMon_ReadHWMONCoreTemp(const char *pHWMONPath, int nCoreID)
{
    DIR *pDir = opendir(pHWMONPath);
    if (pDir == NULL) return 0;

    char sBuffer[XPROC_BUFFER_SIZE];
    char sPath[XPATH_MAX];
    uint32_t nTemperature = 0;

    struct dirent *pEntry = readdir(pDir);
    while(pEntry != NULL)
    {
        int nIndex = XMon_ParseHWMONTempIndex(pEntry->d_name, "_label");
        if (!nIndex)
        {
            pEntry = readdir(pDir);
            continue;
        }

        int nTempCoreID = -1;
        xstrncpyf(sPath, sizeof(sPath), "%s/%s", pHWMONPath, pEntry->d_name);

        if (XPath_Read(sPath, (uint8_t*)sBuffer, sizeof(sBuffer)) > 0 &&
            sscanf(sBuffer, "Core %d", &nTempCoreID) == 1 &&
            nTempCoreID == nCoreID)
        {
            nTemperature = XMon_ReadHWMONTempInput(pHWMONPath, nIndex);
            if (nTemperature) break;
        }

        pEntry = readdir(pDir);
    }

    closedir(pDir);
    return nTemperature;
}

static uint32_t XMon_ReadCPUCoreTemp(int nCoreID)
{
    DIR *pDir = opendir(XSYS_CLASS_HWMON);
    if (pDir == NULL) return 0;

    char sPath[XPATH_MAX];
    uint32_t nTemperature = 0;

    struct dirent *pEntry = readdir(pDir);
    while(pEntry != NULL)
    {
        if (!strncmp(pEntry->d_name, "hwmon", 5))
        {
            xstrncpyf(sPath, sizeof(sPath), "%s/%s", XSYS_CLASS_HWMON, pEntry->d_name);
            nTemperature = XMon_ReadHWMONCoreTemp(sPath, nCoreID);
            if (nTemperature) break;
        }

        pEntry = readdir(pDir);
    }

    closedir(pDir);
    return nTemperature;
}

/* The first reading of a sensor whose driver is a CPU's, for a package no label names */
static uint32_t XMon_ReadCPUTempByName(void)
{
    DIR *pDir = opendir(XSYS_CLASS_HWMON);
    if (pDir == NULL) return 0;

    char sPath[XPATH_MAX];
    uint32_t nTemperature = 0;

    struct dirent *pEntry = readdir(pDir);
    while(pEntry != NULL)
    {
        if (!strncmp(pEntry->d_name, "hwmon", 5))
        {
            xstrncpyf(sPath, sizeof(sPath), "%s/%s", XSYS_CLASS_HWMON, pEntry->d_name);
            if (XMon_HWMONNameIsCPU(sPath))
            {
                nTemperature = XMon_ReadFirstHWMONTemp(sPath);
                if (nTemperature) break;
            }
        }

        pEntry = readdir(pDir);
    }

    closedir(pDir);
    return nTemperature;
}

static int XMon_ReadCPUCoreID(int nCPUID)
{
    char sBuffer[XPROC_BUFFER_SIZE];
    char sPath[XPATH_MAX];

    xstrncpyf(sPath, sizeof(sPath), XSYS_CPU_TOPOLOGY_CORE, nCPUID);
    if (XPath_Read(sPath, (uint8_t*)sBuffer, sizeof(sBuffer)) <= 0) return nCPUID;

    return atoi(sBuffer);
}

static void XMon_InitSensors(xmon_sensors_t *pSensors)
{
    memset(pSensors->nPackage, 0, sizeof(pSensors->nPackage));
    pSensors->bScanned = XFALSE;
    pSensors->bTruncated = XFALSE;
    pSensors->nCores = 0;
    pSensors->nHint = 0;
}

/* The reading kept for a core. The search starts at the last one found: the CPUs come in the order of their cores,
   and siblings of one core come one after the other or a whole round apart. */
static xbool_t XMon_FindCoreTemp(xmon_sensors_t *pSensors, int nCoreID, uint32_t *pTemperature)
{
    size_t i;
    for (i = 0; i < pSensors->nCores; i++)
    {
        size_t nIndex = (pSensors->nHint + i) % pSensors->nCores;
        if (pSensors->cores[nIndex].nCoreID != nCoreID) continue;

        *pTemperature = pSensors->cores[nIndex].nTemperature;
        pSensors->nHint = nIndex;
        return XTRUE;
    }

    return XFALSE;
}

/* The one walk of /sys/class/hwmon a sample makes. A package label is matched as anywhere in the label, and a core
   one as "Core N", as each walk did; the first sensor in the walk with a valid reading is the one kept for each. */
static void XMon_ScanSensors(xmon_sensors_t *pSensors)
{
    static const char *pLabels[XMON_PACKAGE_LABELS] = { "Package", "Tctl", "Tdie", "CPU" };
    pSensors->bScanned = XTRUE;

    DIR *pDir = opendir(XSYS_CLASS_HWMON);
    if (pDir == NULL) return;

    char sBuffer[XPROC_BUFFER_SIZE];
    char sHWMONPath[XPATH_MAX];
    char sPath[XPATH_MAX];
    size_t nBest = XMON_PACKAGE_LABELS;

    struct dirent *pEntry;
    while ((pEntry = readdir(pDir)) != NULL)
    {
        if (strncmp(pEntry->d_name, "hwmon", 5)) continue;
        xstrncpyf(sHWMONPath, sizeof(sHWMONPath), "%s/%s", XSYS_CLASS_HWMON, pEntry->d_name);

        DIR *pHWMONDir = opendir(sHWMONPath);
        if (pHWMONDir == NULL) continue;

        struct dirent *pSensor;
        while ((pSensor = readdir(pHWMONDir)) != NULL)
        {
            int nIndex = XMon_ParseHWMONTempIndex(pSensor->d_name, "_label");
            if (!nIndex) continue;

            xstrncpyf(sPath, sizeof(sPath), "%s/%s", sHWMONPath, pSensor->d_name);
            if (XPath_Read(sPath, (uint8_t*)sBuffer, sizeof(sBuffer)) <= 0) continue;

            uint32_t nTemperature = 0;
            xbool_t bRead = XFALSE;
            size_t i;

            /* A label less specific than one with a reading already has nothing left to give */
            for (i = 0; i < nBest; i++)
            {
                if (strstr(sBuffer, pLabels[i]) == NULL) continue;
                if (!bRead) nTemperature = XMon_ReadHWMONTempInput(sHWMONPath, nIndex);
                bRead = XTRUE;

                if (!nTemperature) continue;
                pSensors->nPackage[i] = nTemperature;
                nBest = i;
            }

            uint32_t nKept = 0;
            int nCoreID = -1;

            if (sscanf(sBuffer, "Core %d", &nCoreID) != 1 || XMon_FindCoreTemp(pSensors, nCoreID, &nKept)) continue;
            if (!bRead) nTemperature = XMon_ReadHWMONTempInput(sHWMONPath, nIndex);
            if (!nTemperature) continue;

            /* A core with no room is found by the walk of its own, a reading kept for one would hide it */
            if (pSensors->nCores < XMON_CORE_TEMPS)
            {
                pSensors->cores[pSensors->nCores].nTemperature = nTemperature;
                pSensors->cores[pSensors->nCores++].nCoreID = nCoreID;
            }
            else pSensors->bTruncated = XTRUE;
        }

        closedir(pHWMONDir);
    }

    closedir(pDir);
}

/* The temperature of the sum's line, a nCPUID < 0, is its package's, and that of a CPU its core's */
static uint32_t XMon_SensorTemperature(xmon_sensors_t *pSensors, int nCPUID)
{
    if (!pSensors->bScanned) XMon_ScanSensors(pSensors);
    uint32_t nTemperature = 0;
    size_t i;

    if (nCPUID < 0)
    {
        for (i = 0; i < XMON_PACKAGE_LABELS; i++)
        {
            if (pSensors->nPackage[i])
                return pSensors->nPackage[i];
        }

        return XMon_ReadCPUTempByName();
    }

    /* No core has a reading: which core the CPU is does not matter, and the file that says is not read */
    if (!pSensors->nCores) return 0;
    int nCoreID = XMon_ReadCPUCoreID(nCPUID);

    if (XMon_FindCoreTemp(pSensors, nCoreID, &nTemperature)) return nTemperature;
    return pSensors->bTruncated ? XMon_ReadCPUCoreTemp(nCoreID) : 0;
}

static uint32_t XMon_CPUPercent(uint64_t nCurrent, uint64_t nPrevious, uint64_t nTotal)
{
    if (!nTotal || nCurrent < nPrevious) return XFloatToU32(0.0f);
    return XFloatToU32(((nCurrent - nPrevious) / (float)nTotal) * 100);
}

/* One line of /proc/stat, after its "cpu". The kernel counts in 64 bits and the fields keep 32, so a counter past
   2^32 wraps round in them. It is scanned whole and then cut, which is what 64-bit glibc made of %u: a value %u can
   not hold is undefined, and 32-bit glibc clipped it to UINT32_MAX, where the field then stayed for good. */
static XSTATUS XMon_ParseCPULine(char *pFields, xcpu_info_t *pInfo)
{
    memset(pInfo, 0, sizeof(xcpu_info_t));
    pInfo->nID = -1;

    if (isdigit((unsigned char)*pFields))
    {
        errno = 0;
        long nCPUID = strtol(pFields, &pFields, 10);
        if (errno == ERANGE || nCPUID > INT_MAX) return XSTDERR;
        pInfo->nID = (int)nCPUID;
    }

    if (!isspace((unsigned char)*pFields)) return XSTDERR;
    uint64_t nTicks[10] = { 0 };

    int nFields = sscanf(pFields,
         "%"SCNu64" %"SCNu64" %"SCNu64" %"SCNu64" %"SCNu64
        " %"SCNu64" %"SCNu64" %"SCNu64" %"SCNu64" %"SCNu64,
        &nTicks[0], &nTicks[1], &nTicks[2], &nTicks[3], &nTicks[4],
        &nTicks[5], &nTicks[6], &nTicks[7], &nTicks[8], &nTicks[9]);
    if (nFields < 4) return XSTDERR;

    pInfo->nUserSpaceRaw = (uint32_t)nTicks[0];
    pInfo->nUserSpaceNicedRaw = (uint32_t)nTicks[1];
    pInfo->nKernelSpaceRaw = (uint32_t)nTicks[2];
    pInfo->nIdleTimeRaw = (uint32_t)nTicks[3];
    pInfo->nIOWaitRaw = (uint32_t)nTicks[4];
    pInfo->nHardInterruptsRaw = (uint32_t)nTicks[5];
    pInfo->nSoftInterruptsRaw = (uint32_t)nTicks[6];
    pInfo->nStealRaw = (uint32_t)nTicks[7];
    pInfo->nGuestRaw = (uint32_t)nTicks[8];
    pInfo->nGuestNicedRaw = (uint32_t)nTicks[9];

    /* Guest time is in user time already, the kernel counts it twice */
    pInfo->nTotalRaw = (uint64_t)pInfo->nUserSpaceRaw + pInfo->nUserSpaceNicedRaw + pInfo->nKernelSpaceRaw;
    pInfo->nTotalRaw += (uint64_t)pInfo->nIdleTimeRaw + pInfo->nIOWaitRaw + pInfo->nHardInterruptsRaw;
    pInfo->nTotalRaw += (uint64_t)pInfo->nSoftInterruptsRaw + pInfo->nStealRaw;
    pInfo->nActive = 1;
    return XSTDOK;
}

/* Turns the new counters of a CPU into the shares of the ticks since its last sample, and keeps them for the next */
static void XMon_UpdateCPUInfo(xcpu_info_t *pInfo, xcpu_info_t *pNew)
{
    uint64_t nTotalDiff = pNew->nTotalRaw >= pInfo->nTotalRaw ? pNew->nTotalRaw - pInfo->nTotalRaw : 0;
    pNew->nHardInterrupts = XMon_CPUPercent(pNew->nHardInterruptsRaw, pInfo->nHardInterruptsRaw, nTotalDiff);
    pNew->nSoftInterrupts = XMon_CPUPercent(pNew->nSoftInterruptsRaw, pInfo->nSoftInterruptsRaw, nTotalDiff);
    pNew->nKernelSpace = XMon_CPUPercent(pNew->nKernelSpaceRaw, pInfo->nKernelSpaceRaw, nTotalDiff);
    pNew->nUserSpace = XMon_CPUPercent(pNew->nUserSpaceRaw, pInfo->nUserSpaceRaw, nTotalDiff);
    pNew->nUserSpaceNiced = XMon_CPUPercent(pNew->nUserSpaceNicedRaw, pInfo->nUserSpaceNicedRaw, nTotalDiff);
    pNew->nIdleTime = XMon_CPUPercent(pNew->nIdleTimeRaw, pInfo->nIdleTimeRaw, nTotalDiff);
    pNew->nIOWait = XMon_CPUPercent(pNew->nIOWaitRaw, pInfo->nIOWaitRaw, nTotalDiff);
    pNew->nStealTime = XMon_CPUPercent(pNew->nStealRaw, pInfo->nStealRaw, nTotalDiff);
    pNew->nGuestTime = XMon_CPUPercent(pNew->nGuestRaw, pInfo->nGuestRaw, nTotalDiff);
    pNew->nGuestNiced = XMon_CPUPercent(pNew->nGuestNicedRaw, pInfo->nGuestNicedRaw, nTotalDiff);
    *pInfo = *pNew;
}

static int XMon_ReadCPUStats(xbyte_buffer_t *pBuffer)
{
    xfile_t file;
    if (XFile_Open(&file, XPROC_FILE_STAT, "r", NULL) < 0) return XSTDERR;

    int nRead;
    char sBuffer[XPROC_BUFFER_SIZE];

    while ((nRead = XFile_Read(&file, sBuffer, sizeof(sBuffer))) > 0)
    {
        if (XByteBuffer_Add(pBuffer, (uint8_t*)sBuffer, nRead) < 0)
        {
            nRead = XSTDERR;
            break;
        }
    }

    XFile_Close(&file);
    return nRead < 0 ? XSTDERR : (int)pBuffer->nUsed;
}

/* The CPU time of the monitored process, as a share of the ticks the sum counted since the last sample */
static void XMon_UpdateProcessUsage(xmon_stats_t *pStats)
{
    char sBuffer[XPROC_BUFFER_SIZE];
    char sPath[XPATH_MAX];

    if (pStats->nPID <= 0) xstrncpy(sPath, sizeof(sPath), XPROC_FILE_PIDSTAT);
    else xstrncpyf(sPath, sizeof(sPath), "/proc/%d/stat", pStats->nPID);
    if (XPath_Read(sPath, (uint8_t*)sBuffer, sizeof(sBuffer)) <= 0) return;

    /* The command name is the process's own, brackets and spaces included: the fields come after the last bracket */
    char *pFields = strrchr(sBuffer, ')');
    if (pFields == NULL) return;

    /* At the widths of the fields: utime and stime went through unsigned long, cutime and cstime through long,
       which wrote half of each counter on a 32-bit system and left the other half to whatever the stack held */
    xproc_info_t currCpuUsage;
    int nFields = sscanf(pFields + 1, " %*c %*u %*u %*u %*u %*u %*u %*u %*u %*u %*u %"SCNu64" %"SCNu64" %"SCNd64" %"SCNd64,
        &currCpuUsage.nUserSpace, &currCpuUsage.nKernelSpace, &currCpuUsage.nUserSpaceChilds, &currCpuUsage.nKernelSpaceChilds);
    if (nFields != 4) return;

    xcpu_stats_t *pCpuStats = &pStats->cpuStats;
    xproc_info_t *pLastUsage = &pCpuStats->usage;

    XSync_Lock(&pStats->netLock);
    currCpuUsage.nTotalTime = pCpuStats->sum.nTotalRaw;
    uint64_t nTotalDiff = currCpuUsage.nTotalTime >= pLastUsage->nTotalTime ?
        currCpuUsage.nTotalTime - pLastUsage->nTotalTime : 0;

    currCpuUsage.nUserSpaceUsage = XMon_CPUPercent(currCpuUsage.nUserSpace + currCpuUsage.nUserSpaceChilds,
        pLastUsage->nUserSpace + pLastUsage->nUserSpaceChilds, nTotalDiff);

    currCpuUsage.nKernelSpaceUsage = XMon_CPUPercent(currCpuUsage.nKernelSpace + currCpuUsage.nKernelSpaceChilds,
        pLastUsage->nKernelSpace + pLastUsage->nKernelSpaceChilds, nTotalDiff);

    *pLastUsage = currCpuUsage;
    XSync_Unlock(&pStats->netLock);
}

static void XMon_UpdateCPUStats(xmon_stats_t *pStats)
{
    xbyte_buffer_t buffer;
    XByteBuffer_Init(&buffer, 0, XTRUE);

    if (XMon_ReadCPUStats(&buffer) <= 0)
    {
        XByteBuffer_Clear(&buffer);
        return;
    }

    xcpu_stats_t *pCpuStats = &pStats->cpuStats;
    xmon_sensors_t sensors;
    XMon_InitSensors(&sensors);

    char *pSavePtr = NULL;
    size_t nCoreCount = 0;

    char *ptr = strtok_r((char*)buffer.pData, "\n", &pSavePtr);
    while (ptr != NULL && !strncmp(ptr, "cpu", 3))
    {
        xcpu_info_t cpuInfo;
        if (XMon_ParseCPULine(ptr + 3, &cpuInfo) != XSTDOK) break;
        cpuInfo.nTemperature = XMon_SensorTemperature(&sensors, cpuInfo.nID);

        XSync_Lock(&pStats->netLock);
        xcpu_info_t *pGenCpuInfo = &pCpuStats->sum;
    
        if (cpuInfo.nID >= 0)
        {
            size_t nIndex = nCoreCount;
            for (; nIndex < pCpuStats->cores.nUsed; nIndex++)
            {
                pGenCpuInfo = (xcpu_info_t*)XArray_GetData(&pCpuStats->cores, nIndex);
                if (pGenCpuInfo->nID == cpuInfo.nID) break;
            }

            if (nIndex == pCpuStats->cores.nUsed)
            {
                pGenCpuInfo = nIndex < UINT16_MAX ? (xcpu_info_t*)malloc(sizeof(xcpu_info_t)) : NULL;
                if (pGenCpuInfo != NULL)
                {
                    memcpy(pGenCpuInfo, &cpuInfo, sizeof(xcpu_info_t));
                    if (XMon_AddItem(&pCpuStats->cores, pGenCpuInfo) < 0) pGenCpuInfo = NULL;
                }
            }

            if (pGenCpuInfo != NULL)
            {
                if (nIndex != nCoreCount) XArray_Swap(&pCpuStats->cores, nIndex, nCoreCount);
                nCoreCount++;
            }
        }

        if (pGenCpuInfo != NULL)
            XMon_UpdateCPUInfo(pGenCpuInfo, &cpuInfo);

        XSync_Unlock(&pStats->netLock);
        ptr = strtok_r(NULL, "\n", &pSavePtr);
    }

    XSync_Lock(&pStats->netLock);
    if (ptr == NULL || strncmp(ptr, "cpu", 3))
    {
        while (pCpuStats->cores.nUsed > nCoreCount)
            XArray_Delete(&pCpuStats->cores, pCpuStats->cores.nUsed - 1);
    }

    pCpuStats->nCoreCount = pCpuStats->cores.nUsed;
    XSync_Unlock(&pStats->netLock);

    XByteBuffer_Clear(&buffer);
    XMon_UpdateProcessUsage(pStats);
}

/* Taken on its own: a process that could not be read, one that has exited among them, stopped it too */
static void XMon_UpdateLoadAverage(xmon_stats_t *pStats)
{
    char sBuffer[XPROC_BUFFER_SIZE];
    float fOneMinInterval, fFiveMinInterval, fTenMinInterval;

    if (XPath_Read(XPROC_FILE_LOADAVG, (uint8_t*)sBuffer, sizeof(sBuffer)) <= 0) return;
    if (sscanf(sBuffer, "%f %f %f", &fOneMinInterval, &fFiveMinInterval, &fTenMinInterval) != 3) return;

    XSync_Lock(&pStats->netLock);
    pStats->cpuStats.nLoadAvg[0] = XFloatToU32(fOneMinInterval);
    pStats->cpuStats.nLoadAvg[1] = XFloatToU32(fFiveMinInterval);
    pStats->cpuStats.nLoadAvg[2] = XFloatToU32(fTenMinInterval);
    XSync_Unlock(&pStats->netLock);
}

int XMon_UpdateStats(void* pData)
{
    xmon_stats_t *pStats = (xmon_stats_t*)pData;
    XMon_UpdateCPUStats(pStats);
    XMon_UpdateLoadAverage(pStats);
    XMon_UpdateMemoryInfo(pStats);
    XMon_UpdateNetworkStats(pStats);
    XSYNC_ATOMIC_SET(&pStats->nLoadDone, XTRUE);
    return 0;
}

int XMon_InitCPUStats(xcpu_stats_t *pStats)
{
    XCHECK_NL((pStats != NULL), 0);

    /* Not from a pool: a pool takes a block back only when it was its last, and the sampler frees entries anywhere
       in its tables as CPUs and interfaces come and go, so a pool behind one grew for as long as the monitor ran */
    if (XArray_Init(&pStats->cores, NULL, 1, 0) == NULL) return 0;
    pStats->cores.clearCb = XMon_ClearCb;

    memset(&pStats->usage, 0, sizeof(xproc_info_t));
    memset(&pStats->sum, 0, sizeof(xcpu_info_t));

    pStats->nLoadAvg[0] = pStats->nLoadAvg[1] = 0;
    pStats->nLoadAvg[2] = pStats->nCoreCount = 0;

    return 1;
}

int XMon_InitStats(xmon_stats_t *pStats)
{
    XCHECK_NL((pStats != NULL), XSTDERR);
    memset(pStats, 0, sizeof(xmon_stats_t));

    if (XArray_Init(&pStats->netIfaces, NULL, 1, 0) == NULL) return XSTDERR;
    pStats->netIfaces.clearCb = XMon_ClearCb;

    if (!XMon_InitCPUStats(&pStats->cpuStats))
    {
        XArray_Destroy(&pStats->netIfaces);
        return XSTDERR;
    }

    XSync_Init(&pStats->netLock);
    return XSTDOK;
}

void XMon_DestroyStats(xmon_stats_t *pStats)
{
    XCHECK_VOID_NL((pStats != NULL));

    /* A sampler still running would go on writing into what is freed here */
    if (XMon_IsRunning(&pStats->monitoring))
        XTask_Stop(&pStats->monitoring, XTASK_SLEEP_USEC);

    XArray_Destroy(&pStats->cpuStats.cores);
    XArray_Destroy(&pStats->netIfaces);
    XSync_Destroy(&pStats->netLock);
}

int XMon_StartMonitoring(xmon_stats_t *pStats, uint32_t nIntervalU, xpid_t nPID)
{
    XCHECK_NL((pStats != NULL), XSTDERR);
    if (XMon_IsRunning(&pStats->monitoring)) return XSTDERR;

    if (nPID > 0)
    {
        char sPath[XPATH_MAX];
        xstrncpyf(sPath, sizeof(sPath), "/proc/%d", nPID);
        if (!XPath_Exists(sPath)) return XSTDERR;
    }

    pStats->nIntervalU = nIntervalU;
    pStats->nPID = nPID;

    XTask_Start(&pStats->monitoring, XMon_UpdateStats, pStats, nIntervalU);
    return XSYNC_ATOMIC_GET(&pStats->monitoring.nStatus);
}

uint32_t XMon_WaitLoad(xmon_stats_t *pStats, uint32_t nWaitUsecs)
{
    XCHECK_NL((pStats != NULL), 0);
    uint32_t nSlept = 0;

    while (XSYNC_ATOMIC_GET(&pStats->nLoadDone) != XTRUE)
    {
        /* A monitor that is not running loads nothing. Only a stopped one ended the
           wait: for one that never started, or failed to, it went on forever */
        if (!XMon_IsRunning(&pStats->monitoring)) break;

        if (!nWaitUsecs)
        {
            xyield();
            continue;
        }

        xusleep(nWaitUsecs);
        nSlept = nWaitUsecs > UINT32_MAX - nSlept ? UINT32_MAX : nSlept + nWaitUsecs;
    }

    return nSlept;
}

uint32_t XMon_StopMonitoring(xmon_stats_t *pStats, uint32_t nWaitUsecs)
{
    XCHECK_NL((pStats != NULL), 0);
    xtask_t *pMonTask = &pStats->monitoring;
    return XTask_Stop(pMonTask, nWaitUsecs);
}
#endif /* #ifndef _WIN32 */
