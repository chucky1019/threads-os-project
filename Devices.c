/* ------------------------------------------------------------------------
   Devices.c
   College of Applied Science and Technology
   The University of Arizona
   CYBV 489

   Student Names:  Scott Lisk
                   Stephen Hernandez

   ------------------------------------------------------------------------ */

#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <THREADSLib.h>
#include <Messaging.h>    /* declares wait_device, systemCallVector         */
#include <Scheduler.h>    /* declares signaled, MAXPROC, HIGHEST_PRIORITY   */
#include <TList.h>
#include <libuser.h>
#include <SystemCalls.h>
#include <Devices.h>      /* declares DISK_ARM_ALG_* constants               */

   /*
    * libuser.c DiskInfo calls system_call with call_id = SYS_DISKSIZE, but
    * SYS_DISKSIZE is not defined in SystemCalls.h.  An undefined identifier
    * evaluates to 0 at the preprocessor level, meaning DiskInfo would invoke
    * syscall 0 -- which has no registered handler.  Define SYS_DISKSIZE as an
    * alias for SYS_DISKINFO here so our handler is reached correctly.
    */
#ifndef SYS_DISKSIZE
#define SYS_DISKSIZE  SYS_DISKINFO
#endif

static int  ClockDriver(char*);
static int  DiskDriver(char*);
static void sysCall4(system_call_arguments_t* args);
static inline void checkKernelMode(const char* functionName);

#define USERMODE  set_psr(get_psr() & ~PSR_KERNEL_MODE)


typedef struct disk_request_struct
{
    void* buffer;           /* user-supplied data buffer for read or write     */
    int request;            /* operation: DISK_READ or DISK_WRITE              */
    int platter;            /* platter number on the disk                      */
    int sectorCount;        /* total number of sectors to transfer             */
    int currentTrack;       /* track the arm is currently targeting            */
    int currentSector;      /* sector within the current track                 */
    int sectorsProcessed;   /* number of sectors successfully transferred      */
    int status;             /* completion status set by driver: 0=ok, -1=error */
} DiskRequest;

typedef struct devices_proc
{
    struct devices_proc* pNext;     /* TList linkage -- next node               */
    struct devices_proc* pPrev;     /* TList linkage -- previous node           */
    int pid;                        /* PID of the owning process                */
    int wakeTime;                   /* target wake-up time in microseconds      */
    int waitSem;                    /* private semaphore used to block/unblock  */
    DiskRequest activeDiskRequest;  /* pending disk request for this process    */
} devicesProc;

typedef struct
{
    int tracks;                         /* number of tracks on this disk unit   */
    int platters;                       /* number of platters on this disk unit */
    char deviceName[THREADS_MAX_DEVICE_NAME]; /* device name string e.g. "disk0" */
} DiskInformation;

/* Set the disk arm scheduling algorithm.
 * See Devices.h for available constants (DISK_ARM_ALG_FCFS, DISK_ARM_ALG_SSTF, etc.).
 * You must implement FCFS and SSTF. Change this value to test each algorithm.
 * Submissions will be assessed with DISK_ARM_ALG_FCFS and DISK_ARM_ALG_SSTF. */
#ifndef DISK_ARM_ALG
#define DISK_ARM_ALG  DISK_ARM_ALG_FCFS
#endif

 /* Runtime variable initialized from the compile-time DISK_ARM_ALG selection.
  * All scheduling logic branches on this value at runtime. */
static int diskArmAlg = DISK_ARM_ALG;

static int OrderByWakeTime(void* pProc1, void* pProc2);
static int OrderByTrack(void* pReq1, void* pReq2);

static TList       sleepingProcesses;
static int         sleepingProcessesMutex;      /* mutex to protect the sleepingProcs TList */
static devicesProc devicesProcs[MAXPROC];       /* phase 4 proc table */
static int         running;                     /* semaphore to synchronize drivers and start3 */

static int          diskSemaphores[THREADS_MAX_DISKS];  /* notifications for the disk driver */
static DiskInformation diskInfo[THREADS_MAX_DISKS];             /* geometry for each disk unit */
static TList        diskRequestQueue[THREADS_MAX_DISKS];        /* pending I/O request queue per disk */
static int          diskQueueMutex[THREADS_MAX_DISKS];          /* mutex protecting each request queue */


extern int DevicesEntryPoint(char*);

int SystemCallsEntryPoint(char* arg)
{
    char buf[25];
    char name[128];
    int  i;
    int  clockPID = 0;
    int  status;

    /* Verify we are in kernel mode before touching kernel data structures */
    checkKernelMode(__func__);

    /* Assign system call handlers */
    systemCallVector[SYS_SLEEP] = sysCall4;
    systemCallVector[SYS_DISKREAD] = sysCall4;
    systemCallVector[SYS_DISKWRITE] = sysCall4;
    systemCallVector[SYS_DISKINFO] = sysCall4;

    /* Initialize the process table */
    for (int i = 0; i < MAXPROC; ++i)
    {
        devicesProcs[i].waitSem = k_semcreate(0);
        devicesProcs[i].pid = -1;
    }

    /* Initialize the sleeping process list and its protecting mutex */
    TListInitialize(&sleepingProcesses, 0, OrderByWakeTime);
    sleepingProcessesMutex = k_semcreate(1);

    /* Initialize per-disk request queues, mutexes, and driver semaphores */
    for (int i = 0; i < THREADS_MAX_DISKS; ++i)
        TListInitialize(&diskRequestQueue[i], 0, OrderByTrack);

    for (int i = 0; i < THREADS_MAX_DISKS; ++i)
        diskQueueMutex[i] = mailbox_create(1, sizeof(int));

    for (int i = 0; i < THREADS_MAX_DISKS; ++i)
        diskSemaphores[i] = k_semcreate(0);

    /* Create and start the clock driver, wait for it to signal ready */
    running = k_semcreate(0);
    clockPID = k_spawn("Clock driver", ClockDriver, NULL, THREADS_MIN_STACK_SIZE, HIGHEST_PRIORITY);
    if (clockPID < 0)
    {
        console_output(TRUE, "start3(): Can't create clock driver\n");
        stop(1);
    }
    k_semp(running);

    /* Create one disk driver per disk and wait for each to signal ready */
    for (i = 0; i < THREADS_MAX_DISKS; i++)
    {
        sprintf(buf, "%d", i);
        sprintf(name, "DiskDriver%d", i);
        if (k_spawn(name, DiskDriver, buf, THREADS_MIN_STACK_SIZE * 4, HIGHEST_PRIORITY) < 0)
        {
            console_output(TRUE, "start3(): Can't create disk driver %d\n", i);
            stop(1);
        }
    }
    /* Wait for both disk drivers (one per disk) to signal ready */
    k_semp(running);
    k_semp(running);

    /* Create first user-level process and wait for it to finish */
    sys_spawn("DevicesEntryPoint", DevicesEntryPoint, NULL, 8 * THREADS_MIN_STACK_SIZE, 3);
    sys_wait(&status);

    /* Tear down the clock driver */
    k_kill(clockPID, SIG_TERM);
    k_wait(&status);

    /* Release disk semaphores to unblock and terminate disk drivers */
    for (i = 0; i < THREADS_MAX_DISKS; i++)
    {
        k_semfree(diskSemaphores[i]);
        k_wait(&status);
    }
    return 0;
}

/* -----------------------------------------------------------------------
 * OrderByWakeTime -- TList comparator for the sleep list.
 * Sorts so the process with the earliest wake time is at the front.
 * Returns positive when pProc2 should sort before pProc1 (pProc1 wakes later),
 * causing TList to maintain ascending wake-time order.
 * ----------------------------------------------------------------------- */
static int OrderByWakeTime(void* pProc1, void* pProc2)
{
    return (((struct devices_proc*)pProc2)->wakeTime -
        ((struct devices_proc*)pProc1)->wakeTime);
}

/* -----------------------------------------------------------------------
 * OrderByTrack -- TList comparator for the disk request queue.
 * Sorts in ascending track order (lowest track number at the front).
 * Returns positive when pProc2 should sort before pProc1 (pProc1 has higher track),
 * causing TList to maintain ascending track order for SSTF and Elevator algorithms.
 * ----------------------------------------------------------------------- */
static int OrderByTrack(void* pProc1, void* pProc2)
{
    return (((struct devices_proc*)pProc2)->activeDiskRequest.currentTrack -
        ((struct devices_proc*)pProc1)->activeDiskRequest.currentTrack);
}

/* -----------------------------------------------------------------------
 * ClockDriver
 * Kernel process that implements SleepSeconds by unblocking processes
 * whose requested sleep duration has expired.
 * ----------------------------------------------------------------------- */
static int ClockDriver(char* arg)
{
    int result;
    int status;
    int curTime;
    devicesProc* pProc = NULL;

    /* Signal the parent that we are running, then enable interrupts */
    k_semv(running);
    set_psr(get_psr() | PSR_INTERRUPTS);

    while (!signaled())
    {
        /* Block until the clock device signals a timer interrupt */
        result = wait_device("clock", &status);
        if (result != 0)
            return 0;

        /* Compute the current time and wake up any processes
         * whose sleep duration has expired */
        curTime = system_clock();

        /* Lock the sleep list while checking for expired processes */
        k_semp(sleepingProcessesMutex);
        pProc = TListGetNextNode(&sleepingProcesses, NULL);
        while (pProc != NULL)
        {
            if (pProc->wakeTime < curTime)
            {
                pProc = TListPopNode(&sleepingProcesses);
                k_semv(pProc->waitSem);
                pProc = TListGetNextNode(&sleepingProcesses, NULL);
            }
            else
            {
                pProc = NULL;
            }
        }
        k_semv(sleepingProcessesMutex);
    }
    return 0;
}

/* -----------------------------------------------------------------------
 * GetNextRequestingProc
 * Selects the next disk request to service based on diskArmAlg.
 * ----------------------------------------------------------------------- */
static devicesProc* GetNextRequestingProc(TList* pQueue,
    devicesProc* pCurProc,
    int* pForwardDirection,
    int currentArmPos)
{
    /* Default return value -- updated below based on the selected algorithm */
    devicesProc* pNext = pCurProc;

    /* if FCFS, just pop and return */
    if (diskArmAlg == DISK_ARM_ALG_FCFS)
    {
        return TListPopNode(pQueue);
    }

    if (diskArmAlg == DISK_ARM_ALG_SSTF)
    {
        /* If there is no current proc, then find the nearest track */
        if (pCurProc == NULL)
        {
            int lastDistance = 2500; /* max tracks or greater */
            int distance = 0;
            devicesProc* pProc = NULL;

            /* find the nearest requested track */
            while ((pProc = TListGetNextNode(pQueue, pProc)) != NULL)
            {
                distance = abs(currentArmPos - pProc->activeDiskRequest.currentTrack);
                if (distance < lastDistance)
                {
                    pNext = pProc;
                    lastDistance = distance;
                }
                else
                {
                    /* break because the TList is ordered and distance increased */
                    break;
                }
            }
        }
        else
        {
            /* get the closest relative to the current, looks in both directions */
            pNext = TListGetClosestNode(pQueue, pCurProc);
        }
    }
    else if (diskArmAlg == DISK_ARM_ALG_ELEVATOR)
    {
        devicesProc* pProc = NULL;

        if (pCurProc == NULL)
        {
            /* find the next based on direction */
            for (int i = 0; i < 2; i++)
            {
                /* find the nearest requested track */
                do
                {
                    if (*pForwardDirection)
                    {
                        /* find one that is greater than the current and stop */
                        pProc = TListGetNextNode(pQueue, pProc);
                        if (pProc != NULL &&
                            currentArmPos <= pProc->activeDiskRequest.currentTrack)
                        {
                            pNext = pProc;
                            break;
                        }
                    }
                    else
                    {
                        /* find one that is less than the current and stop */
                        pProc = TListGetPreviousNode(pQueue, pProc);
                        if (pProc != NULL &&
                            currentArmPos >= pProc->activeDiskRequest.currentTrack)
                        {
                            pNext = pProc;
                            break;
                        }
                    }
                } while (pProc != NULL);

                if (pProc == NULL && pQueue->count > 0)
                {
                    /* none met the criteria, reverse and look again */
                    *pForwardDirection = ((*pForwardDirection) + 1) % 2;
                }
                else
                {
                    break;
                }
            }
        }
        else
        {
            if (*pForwardDirection)
            {
                pNext = TListGetNextNode(pQueue, pCurProc);
                if (pNext == NULL)
                {
                    pNext = TListGetPreviousNode(pQueue, pCurProc);
                    if (pNext != NULL)
                    {
                        /* swap the arm direction */
                        *pForwardDirection = ((*pForwardDirection) + 1) % 2;
                    }
                }
            }
            else
            {
                pNext = TListGetPreviousNode(pQueue, pCurProc);
                if (pNext == NULL)
                {
                    pNext = TListGetNextNode(pQueue, pCurProc);
                    if (pNext != NULL)
                    {
                        /* swap the arm direction */
                        *pForwardDirection = ((*pForwardDirection) + 1) % 2;
                    }
                }
            }
        }
    }
    else if (diskArmAlg == DISK_ARM_ALG_ONE_DIRECTION)
    {
        devicesProc* pProc = NULL;

        if (pCurProc == NULL)
        {
            /* find the nearest requested track looking forward only */
            do
            {
                pProc = TListGetNextNode(pQueue, pProc);
                if (pProc != NULL &&
                    currentArmPos <= pProc->activeDiskRequest.currentTrack)
                {
                    pNext = pProc;
                    break;
                }
            } while (pProc != NULL);

            if (pProc == NULL)
            {
                /* Wrapped past the highest track; restart from the lowest */
                pNext = TListGetNextNode(pQueue, NULL);
            }
        }
        else
        {
            /* arm is mid-sweep; continue to the next track in the forward direction */
            pNext = TListGetNextNode(pQueue, pCurProc);
        }
    }

    return pNext;
}

/* -----------------------------------------------------------------------
 * DiskTrackIO
 * Reads or writes sectors from the current track position until either
 * the full request is complete or the end of the current track is reached.
 * Returns 1 if the full request is complete, 0 if more tracks remain.
 * ----------------------------------------------------------------------- */
static int DiskTrackIO(DiskRequest* pRequest, int unit)
{
    int completedRequest = 0;
    int finishedIO = 0;
    int status;
    device_control_block_t devRequest;
    int result;

    while (!finishedIO)
    {
        devRequest.command = pRequest->request;     /* DISK_READ or DISK_WRITE        */
        devRequest.control1 = pRequest->platter;     /* platter number                  */
        devRequest.control2 = pRequest->currentSector; /* sector within the current track */
        devRequest.data_length = THREADS_DISK_SECTOR_SIZE; /* bytes per sector transfer     */

        /* Set both input_data and output_data to the current buffer position */
        devRequest.input_data = (void*)((unsigned char*)pRequest->buffer +
            (pRequest->sectorsProcessed * THREADS_DISK_SECTOR_SIZE));
        devRequest.output_data = devRequest.input_data;

        result = device_control(diskInfo[unit].deviceName, devRequest);
        if (result != 0)
            stop(1);

        wait_device(diskInfo[unit].deviceName, &status);

        /* successfully processed the sector */
        pRequest->sectorsProcessed++;
        pRequest->currentSector++;

        /* check to see if we are finished with the request */
        if (pRequest->sectorCount == pRequest->sectorsProcessed)
        {
            completedRequest = 1;
            finishedIO = 1;
        }
        else if (pRequest->currentSector >= THREADS_DISK_SECTOR_COUNT)
        {
            /* reset the sector back to 0 and advance the track */
            pRequest->currentSector = 0;
            pRequest->currentTrack =
                (pRequest->currentTrack + 1) % diskInfo[unit].tracks;
            finishedIO = 1;
        }
    }
    return completedRequest;
}

/* -----------------------------------------------------------------------
 * DiskDriver
 * Kernel process that services all disk I/O requests for one disk unit.
 * ----------------------------------------------------------------------- */
static int DiskDriver(char* arg)
{
    int requestCompleted;
    int unit = atoi(arg);
    DiskRequest* pCurrentRequest;
    devicesProc* pRequestingProc = NULL;
    devicesProc* pNextRequestingProc = NULL;
    int currentTrack = 0;
    int result;
    int status;
    int myMutex;
    int forward = 1;  /* direction of arm travel */
    TList* pQueue;
    device_control_block_t devRequest;

    /* Enable interrupts so the driver can receive device completion signals */
    set_psr(get_psr() | PSR_INTERRUPTS);
    myMutex = diskQueueMutex[unit];

    sprintf(diskInfo[unit].deviceName, "disk%d", unit);

    /* Get the number of tracks and platters for this disk */
    devRequest.command = DISK_INFO;
    result = device_control(diskInfo[unit].deviceName, devRequest);
    if (result != 0)
    {
        console_output(TRUE, "DiskDriver %d: did not get DEV_OK on DISK_INFO call\n", unit);
        console_output(TRUE, "DiskDriver %d: is the file disk%d present???\n", unit, unit);
        stop(1);
    }
    wait_device(diskInfo[unit].deviceName, &status);
    /* DISK_INFO returns geometry packed into the status word:
     * low 16 bits = track count, high 16 bits = platter count */
    diskInfo[unit].tracks = status & 0xffff;
    diskInfo[unit].platters = status >> 16;

    /* Seek to track 0 to establish a known starting arm position */
    devRequest.command = DISK_SEEK;
    devRequest.control1 = 0;
    devRequest.control2 = 0;
    result = device_control(diskInfo[unit].deviceName, devRequest);
    wait_device(diskInfo[unit].deviceName, &status);
    currentTrack = 0;

    /* Signal the parent that this disk driver is ready */
    k_semv(running);

    while (!signaled())
    {
        /* Block waiting for a request. k_semp returns non-zero when the
         * semaphore has been freed (driver teardown), signaling exit. */
        if (k_semp(diskSemaphores[unit]) != 0)
            break;

        pRequestingProc = NULL;

        while (pQueue->count > 0)
        {
            pRequestingProc = GetNextRequestingProc(pQueue, NULL, &forward, currentTrack);

            do
            {
                /* Snapshot the request under the mutex so a concurrent
                 * sys_disk_io call cannot overwrite this slot while the
                 * driver is blocked on wait_device. */
                mailbox_send(myMutex, NULL, 0, TRUE);
                pCurrentRequest = &pRequestingProc->activeDiskRequest;
                DiskRequest localRequest = *pCurrentRequest;

                /* Move the arm if needed */
                if (localRequest.currentTrack != currentTrack)
                {
                    currentTrack = localRequest.currentTrack;

                    devRequest.command = DISK_SEEK;
                    devRequest.control1 = currentTrack;
                    devRequest.control2 = 0;
                    result = device_control(diskInfo[unit].deviceName, devRequest);
                    if (result != 0)
                        stop(1);

                    wait_device(diskInfo[unit].deviceName, &status);
                }

                /* Perform the I/O */
                requestCompleted = DiskTrackIO(&localRequest, unit);

                /* Write updated position back so multi-track requests resume correctly */
                pCurrentRequest->currentTrack = localRequest.currentTrack;
                pCurrentRequest->currentSector = localRequest.currentSector;
                pCurrentRequest->sectorsProcessed = localRequest.sectorsProcessed;

                mailbox_receive(myMutex, NULL, 0, TRUE);

                if (requestCompleted)
                {
                    devicesProc* pDoneProc = pRequestingProc;

                    /* move to the next one in the TList */
                    pRequestingProc = GetNextRequestingProc(
                        pQueue, pRequestingProc, &forward, currentTrack);

                    /* in FCFS the current request is already off the TList */
                    if (diskArmAlg != DISK_ARM_ALG_FCFS)
                        TListRemoveNode(pQueue, pDoneProc);

                    /* signal the process of the completed I/O */
                    pDoneProc->activeDiskRequest.status = 0;
                    k_semv(pDoneProc->waitSem);
                }
                else
                {
                    /* get the next node from the TList */
                    pNextRequestingProc = GetNextRequestingProc(
                        pQueue, pRequestingProc, &forward, currentTrack);

                    /* remove the request and re-insert in the ordered TList */
                    TListRemoveNode(pQueue, pRequestingProc);
                    TListAddNodeInOrder(pQueue, pRequestingProc);

                    /* move the current proc pointers */
                    pRequestingProc = pNextRequestingProc;
                }
            } while (pRequestingProc != NULL);
        }
    }
    return 0;
}

/* -----------------------------------------------------------------------
 * sys_disk_io
 *
 * Call entry point for disk input/output.
 *
 * Validates all input parameters against the disk geometry populated
 * during DiskDriver initialization (tracks and platters from DISK_INFO).
 *
 * Return Value: 0 means success, -1 means error occurs
 * ----------------------------------------------------------------------- */
static int sys_disk_io(char* deviceName, int operation, void* dataBuffer,
    int platter, int track, int firstSector, int sectors, int* status)
{
    int procPosition;
    DiskRequest* pRequest;
    int deviceHandle;
    int unit;
    int shouldSignal;

    /* Resolve the device name to a handle and derive the zero-based unit index */
    deviceHandle = device_handle(deviceName);
    if (deviceHandle <= 0)
        return -1;

    unit = deviceHandle - 1;
    if (unit < 0 || unit >= THREADS_MAX_DISKS)
        return -1;

    /* Parameter validation -- basic sanity checks plus upper-bound checks
     * against the disk geometry populated during DiskDriver initialization. */
    if (track < 0 || track >= diskInfo[unit].tracks ||
        firstSector < 0 || firstSector >= THREADS_DISK_SECTOR_COUNT ||
        platter < 0 || platter >= diskInfo[unit].platters)
        return -1;

    /* Map the calling process PID to a slot in the proc table */
    procPosition = k_getpid() % MAXPROC; to prevent TList corruption
        * when a slot is reused by a new process after a previous one completes.* /
        devicesProcs[procPosition].pid = k_getpid();
    devicesProcs[procPosition].pNext = NULL;
    devicesProcs[procPosition].pPrev = NULL;
    pRequest = &devicesProcs[procPosition].activeDiskRequest;

    pRequest->buffer = dataBuffer;
    pRequest->currentTrack = track;
    pRequest->currentSector = firstSector;
    pRequest->sectorCount = sectors;
    pRequest->platter = platter;
    pRequest->request = operation;
    pRequest->sectorsProcessed = 0;
    pRequest->status = -1;

    mailbox_send(diskQueueMutex[unit], NULL, 0, TRUE);

    if (diskArmAlg == DISK_ARM_ALG_FCFS)
        TListAddNode(&diskRequestQueue[unit], &devicesProcs[procPosition]);
    else
        TListAddNodeInOrder(&diskRequestQueue[unit], &devicesProcs[procPosition]);

    /*
     * Only wake the driver if this is the first request in the queue.
     * The driver's inner loop drains all pending requests, so one
     * semV per idle-to-busy transition is sufficient.
     */
    shouldSignal = (diskRequestQueue[unit].count == 1);

    mailbox_receive(diskQueueMutex[unit], NULL, 0, TRUE);

    if (shouldSignal)
        k_semv(diskSemaphores[unit]);

    /* Block until the driver completes this request */
    k_semp(devicesProcs[procPosition].waitSem);

    *status = pRequest->status;

    return 0;
}

/* -----------------------------------------------------------------------
 * sys_diskinfo
 *
 * Call entry point for getting the disk size.
 *
 * Return Value: 0 means success, -1 means error occurs
 * ----------------------------------------------------------------------- */
int sys_diskinfo(char* deviceName, int* sectorSize, int* sectorCount,
    int* trackCount, int* platterCount)
{
    int deviceHandle;
    int unit;

    deviceHandle = device_handle(deviceName);
    unit = deviceHandle - 1;

    if (unit < 0 || unit >= THREADS_MAX_DISKS)
        return -1;

    /* Return geometry values populated during DiskDriver initialization
     * via the DISK_INFO command.  THREADS_DISK_SECTOR_SIZE and
     * THREADS_DISK_SECTOR_COUNT are compile-time constants from THREADSLib.h. */
    if (sectorSize != NULL) *sectorSize = THREADS_DISK_SECTOR_SIZE;
    if (trackCount != NULL) *trackCount = diskInfo[unit].tracks;
    if (sectorCount != NULL) *sectorCount = THREADS_DISK_SECTOR_COUNT;
    if (platterCount != NULL) *platterCount = diskInfo[unit].platters;

    return 0;
}

/* -----------------------------------------------------------------------
 * sleep_real
 *
 * Implementation for timed delay.
 *
 * Return Value: 0 means success, -1 means error occurs
 * ----------------------------------------------------------------------- */
int sleep_real(int seconds)
{
    int procPosition;
    int curTime;

    if (seconds <= 0)
        return -1;

    /* Map the calling process PID to a slot in the proc table */
    procPosition = k_getpid() % MAXPROC;
    /* Get the current system time in microseconds */
    curTime = system_clock();

    /* save the wake up time in microseconds */
    devicesProcs[procPosition].wakeTime = curTime + (seconds * 1000 * 1000);

    /* Lock the sleep list while inserting, then release before blocking */
    k_semp(sleepingProcessesMutex);
    /* add this to the TList of sleeping processes */
    TListAddNodeInOrder(&sleepingProcesses, &devicesProcs[procPosition]);
    k_semv(sleepingProcessesMutex);

    /* Block until the ClockDriver unblocks this process at the wake time */
    k_semp(devicesProcs[procPosition].waitSem);

    return 0;
}

/* -----------------------------------------------------------------------
 * sysCall4
 *
 *   SYS_SLEEP:
 *     IN:  arguments[0] = seconds
 *     OUT: arguments[3] = return value
 *
 *   SYS_DISKREAD / SYS_DISKWRITE:
 *     IN:  arguments[0] = deviceName
 *          arguments[1] = dataBuffer
 *          arguments[2] = platter
 *          arguments[3] = track
 *          arguments[4] = firstSector
 *          arguments[5] = sectors
 *     OUT: arguments[0] = completion status  (libuser reads *status from here)
 *          arguments[3] = return value
 *
 *   SYS_DISKINFO:
 *     IN:  arguments[0] = deviceName
 *     OUT: arguments[0] = sectorSize
 *          arguments[1] = sectorCount
 *          arguments[2] = trackCount
 *          arguments[4] = platterCount
 *          arguments[3] = return value
 * ----------------------------------------------------------------------- */
static void sysCall4(system_call_arguments_t* args)
{
    char* pFunctionName = "Undefined";

    if (args == NULL)
    {
        console_output(TRUE, "sysCall4(): called with NULL arguments pointer\n");
        sys_exit(1);
    }

    switch (args->call_id)
    {
    case SYS_SLEEP:
        pFunctionName = "SYS_SLEEP";
        args->arguments[3] = (intptr_t)sleep_real((int)args->arguments[0]);
        break;

    case SYS_DISKREAD:
        pFunctionName = "SYS_DISKREAD";
        args->arguments[3] = (intptr_t)sys_disk_io(
            (char*)args->arguments[0],   /* deviceName  */

            DISK_READ,
            (void*)args->arguments[1],   /* dataBuffer  */
            (int)args->arguments[2],     /* platter     */
            (int)args->arguments[3],     /* track       */
            (int)args->arguments[4],     /* firstSector */
            (int)args->arguments[5],     /* sectors     */
            (int*)&args->arguments[0]);  /* status out -- libuser reads from arguments[0] */
        break;

    case SYS_DISKWRITE:
        pFunctionName = "SYS_DISKWRITE";
        args->arguments[3] = (intptr_t)sys_disk_io(
            (char*)args->arguments[0],   /* deviceName  */
            DISK_WRITE,
            (void*)args->arguments[1],   /* dataBuffer  */
            (int)args->arguments[2],     /* platter     */
            (int)args->arguments[3],     /* track       */
            (int)args->arguments[4],     /* firstSector */
            (int)args->arguments[5],     /* sectors     */
            (int*)&args->arguments[0]);  /* status out -- libuser reads from arguments[0] */
        break;

    case SYS_DISKINFO:
        pFunctionName = "SYS_DISKINFO";
        args->arguments[3] = (intptr_t)sys_diskinfo(
            (char*)args->arguments[0],   /* deviceName   */
            (int*)&args->arguments[0],   /* sectorSize   */
            (int*)&args->arguments[1],   /* sectorCount  */
            (int*)&args->arguments[2],   /* trackCount   */
            (int*)&args->arguments[4]);  /* platterCount */
        break;

    default:
        console_output(TRUE, "sysCall4(): unrecognised system call number %d\n",
            args->call_id);
        stop(1);
        break;
    }

    /* if signaled when in the sys handler, then terminate */
    if (signaled())
    {
        console_output(TRUE, "%s - Process signaled while in system call.\n",
            pFunctionName);
        sys_exit(0);
    }

    USERMODE;
}

/*****************************************************************************
   Name - checkKernelMode
   Purpose - Checks the PSR for kernel mode and stops if in user mode
   Side Effects - Will stop if not in kernel mode
****************************************************************************/
struct psr_bits {
    unsigned int cur_int_enable : 1;
    unsigned int cur_mode : 1;
    unsigned int prev_int_enable : 1;
    unsigned int prev_mode : 1;
    unsigned int unused : 28;
};

union psr_values {
    struct psr_bits bits;
    unsigned int    integer_part;
};

static inline void checkKernelMode(const char* functionName)
{
    union psr_values psrValue;
    psrValue.integer_part = get_psr();
    if (psrValue.bits.cur_mode == 0)
    {
        console_output(FALSE, "Kernel mode expected, but function called in user mode.\n");
        stop(1);
    }
}
