// Custom LibraryApplet loader for pipensx eShop replacement mode.
// Derived from switchbrew/nx-hbloader (ISC License): launches
// sdmc:/switch/pipensx/pipensx.nro with "--eshop-mode", preserves the flag
// across envSetNextLoad self-update hops, and exits cleanly back to HOME
// when pipensx terminates without scheduling another NRO.

#include <fcntl.h>
#include <stdbool.h>
#include <string.h>
#include <switch.h>
#include <unistd.h>

#define DEFAULT_NRO "sdmc:/switch/pipensx/pipensx.nro"
#define DEFAULT_ARGV "\"sdmc:/switch/pipensx/pipensx.nro\" --eshop-mode"
#define ESHOP_FLAG "--eshop-mode"

const char g_noticeText[] = "pipensx-eshop-loader " VERSION;

static char g_argv[2048];
static char g_nextArgv[2048];
static char g_nextNroPath[512];
u64 g_nroAddr = 0;
static u64 g_nroSize = 0;
static NroHeader g_nroHeader;
static bool g_isApplication = false;
static bool g_launchedOnce = false;

static enum {
    CodeMemoryUnavailable = 0,
    CodeMemoryForeignProcess = BIT(0),
    CodeMemorySameProcess = BIT(0) | BIT(1),
} g_codeMemoryCapability = CodeMemoryUnavailable;

static Handle g_procHandle;

static void* g_heapAddr;
static size_t g_heapSize;

static u64 g_appletHeapSize = 0;
static u64 g_appletHeapReservationSize = 0;

static u128 g_userIdStorage;
static u8 g_savedTls[0x100];

u32 __nx_applet_type = AppletType_LibraryApplet;
u32 __nx_fs_num_sessions = 1;
u32 __nx_fsdev_direntry_cache_size = 1;
bool __nx_fsdev_support_cwd = false;

Result g_lastRet = 0;

void NX_NORETURN nroEntrypointTrampoline(const ConfigEntry* entries, u64 handle,
                                         u64 entrypoint);

void __libnx_initheap(void) {
    static char g_innerheap[0x4000];

    extern char* fake_heap_start;
    extern char* fake_heap_end;

    fake_heap_start = &g_innerheap[0];
    fake_heap_end = &g_innerheap[sizeof(g_innerheap)];
}

static Result readSetting(const char* key, void* buf, size_t size) {
    Result rc;
    u64 actual_size = 0;
    const char* const section_name = "hbloader";
    rc = setsysGetSettingsItemValueSize(section_name, key, &actual_size);
    if (R_SUCCEEDED(rc) && actual_size != size)
        rc = MAKERESULT(Module_Libnx, LibnxError_BadInput);
    if (R_SUCCEEDED(rc))
        rc = setsysGetSettingsItemValue(section_name, key, buf, size,
                                        &actual_size);
    if (R_SUCCEEDED(rc) && actual_size != size)
        rc = MAKERESULT(Module_Libnx, LibnxError_BadInput);
    if (R_FAILED(rc))
        memset(buf, 0, size);
    return rc;
}

void __appInit(void) {
    Result rc;

    Handle dummy;
    rc = svcConnectToNamedPort(&dummy, "ams");
    u32 ams_flag = (R_VALUE(rc) != KERNELRESULT(NotFound)) ? BIT(31) : 0;
    if (R_SUCCEEDED(rc))
        svcCloseHandle(dummy);

    rc = smInitialize();
    if (R_FAILED(rc))
        diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 1));

    rc = setsysInitialize();
    if (R_SUCCEEDED(rc)) {
        SetSysFirmwareVersion fw;
        rc = setsysGetFirmwareVersion(&fw);
        if (R_SUCCEEDED(rc))
            hosversionSet(ams_flag |
                          MAKEHOSVERSION(fw.major, fw.minor, fw.micro));
        readSetting("applet_heap_size", &g_appletHeapSize,
                    sizeof(g_appletHeapSize));
        readSetting("applet_heap_reservation_size",
                    &g_appletHeapReservationSize,
                    sizeof(g_appletHeapReservationSize));
        setsysExit();
    }

    rc = fsInitialize();
    if (R_FAILED(rc))
        diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 2));
}

void __wrap_exit(void) {
    diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 39));
}

static void NX_NORETURN selfExitToHome(void) {
    if (R_SUCCEEDED(smInitialize())) {
        if (R_SUCCEEDED(appletInitialize())) {
            appletRequestExitToSelf();
            appletMainLoop();
            appletExit();
            // First appletExit() sets g_appletExitProcessFlag and returns,
            // expecting CRT exit to invoke _appletExitProcess(). Re-entering
            // appletInitialize/appletExit triggers ExitProcessAndReturn directly.
            appletInitialize();
            appletExit();
        }
        smExit();
    }
    svcExitProcess();
    __builtin_unreachable();
}

static bool endsWith(const char* str, const char* suffix) {
    size_t slen = strlen(str);
    size_t suflen = strlen(suffix);
    if (slen < suflen)
        return false;
    return strcmp(str + slen - suflen, suffix) == 0;
}

static void ensureEshopArgvForPipensx(void) {
    if (!endsWith(g_nextNroPath, "/pipensx.nro"))
        return;
    if (g_nextArgv[0] == '\0') {
        size_t n = strlen(DEFAULT_ARGV);
        if (n >= sizeof(g_nextArgv))
            n = sizeof(g_nextArgv) - 1;
        memcpy(g_nextArgv, DEFAULT_ARGV, n);
        g_nextArgv[n] = '\0';
        return;
    }
    if (strstr(g_nextArgv, ESHOP_FLAG) != NULL)
        return;
    size_t cur = strlen(g_nextArgv);
    const char* extra = " " ESHOP_FLAG;
    size_t elen = strlen(extra);
    if (cur + elen < sizeof(g_nextArgv)) {
        memcpy(g_nextArgv + cur, extra, elen + 1);
    }
}

static u64 calculateMaxHeapSize(void) {
    u64 size = 0;
    u64 mem_available = 0, mem_used = 0;

    svcGetInfo(&mem_available, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&mem_used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);

    if (mem_available > mem_used + 0x200000)
        size = (mem_available - mem_used - 0x200000) & ~0x1FFFFFULL;
    if (size == 0)
        size = 0x2000000ULL * 16;

    return size;
}

static void setupHbHeap(void) {
    void* addr = NULL;
    u64 size = calculateMaxHeapSize();

    if (!g_isApplication) {
        if (g_appletHeapSize) {
            u64 requested_size = (g_appletHeapSize + 0x1FFFFFULL) & ~0x1FFFFFULL;
            if (requested_size < size)
                size = requested_size;
        } else if (g_appletHeapReservationSize) {
            u64 reserved_size =
                (g_appletHeapReservationSize + 0x1FFFFFULL) & ~0x1FFFFFULL;
            if (reserved_size < size)
                size -= reserved_size;
        }
    }

    Result rc = svcSetHeapSize(&addr, size);
    if (R_FAILED(rc) || addr == NULL)
        diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 9));

    g_heapAddr = addr;
    g_heapSize = size;
}

static void procHandleReceiveThread(void* arg) {
    Handle session = (Handle)(uintptr_t)arg;
    Result rc;

    void* base = armGetTls();
    hipcMakeRequestInline(base);

    s32 idx = 0;
    rc = svcReplyAndReceive(&idx, &session, 1, INVALID_HANDLE, UINT64_MAX);
    if (R_FAILED(rc))
        diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 15));

    HipcParsedRequest r = hipcParseRequest(base);
    if (r.meta.num_copy_handles != 1)
        diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 17));

    g_procHandle = r.data.copy_handles[0];
    svcCloseHandle(session);
}

static void getIsApplication(void) {
    u64 flag = 0;
    Result rc =
        svcGetInfo(&flag, InfoType_IsApplication, CUR_PROCESS_HANDLE, 0);
    if (R_SUCCEEDED(rc)) {
        g_isApplication = flag != 0;
        return;
    }
    g_isApplication = false;
}

static void getOwnProcessHandle(void) {
    Result rc;

    Handle server_handle, client_handle;
    rc = svcCreateSession(&server_handle, &client_handle, 0, 0);
    if (R_FAILED(rc))
        diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 12));

    Thread t;
    rc = threadCreate(&t, &procHandleReceiveThread,
                      (void*)(uintptr_t)server_handle, NULL, 0x1000, 0x20, 0);
    if (R_FAILED(rc))
        diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 10));

    rc = threadStart(&t);
    if (R_FAILED(rc))
        diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 13));

    hipcMakeRequestInline(armGetTls(), .num_copy_handles = 1)
        .copy_handles[0] = CUR_PROCESS_HANDLE;

    svcSendSyncRequest(client_handle);
    svcCloseHandle(client_handle);

    threadWaitForExit(&t);
    threadClose(&t);
}

static bool isKernel5xOrLater(void) {
    u64 dummy = 0;
    Result rc = svcGetInfo(&dummy, InfoType_UserExceptionContextAddress,
                           INVALID_HANDLE, 0);
    return R_VALUE(rc) != KERNELRESULT(InvalidEnumValue);
}

static bool isKernel4x(void) {
    u64 dummy = 0;
    Result rc = svcGetInfo(&dummy, InfoType_InitialProcessIdRange,
                           INVALID_HANDLE, 0);
    return R_VALUE(rc) != KERNELRESULT(InvalidEnumValue);
}

static void getCodeMemoryCapability(void) {
    if (detectMesosphere()) {
        g_codeMemoryCapability = CodeMemorySameProcess;
    } else if (isKernel5xOrLater()) {
        Handle code;
        Result rc = svcCreateCodeMemory(&code, g_heapAddr, 0x1000);
        if (R_SUCCEEDED(rc)) {
            rc = svcControlCodeMemory(code, (CodeMapOperation)-1, 0, 0x1000, 0);
            svcCloseHandle(code);
            if (R_VALUE(rc) == KERNELRESULT(InvalidEnumValue))
                g_codeMemoryCapability = CodeMemorySameProcess;
            else
                g_codeMemoryCapability = CodeMemoryForeignProcess;
        }
    } else if (isKernel4x()) {
        g_codeMemoryCapability = CodeMemorySameProcess;
    } else {
        g_codeMemoryCapability = CodeMemoryUnavailable;
    }
}

void loadNro(void) {
    NroHeader* header = NULL;
    size_t rw_size = 0;
    Result rc = 0;

    memcpy((u8*)armGetTls() + 0x100, g_savedTls, 0x100);

    if (g_nroSize > 0) {
        header = &g_nroHeader;
        rw_size = header->segments[2].size + header->bss_size;
        rw_size = (rw_size + 0xFFF) & ~0xFFF;

        svcBreak(BreakReason_NotificationOnlyFlag | BreakReason_PreUnloadDll,
                 g_nroAddr, g_nroSize);

        rc = svcUnmapProcessCodeMemory(
            g_procHandle, g_nroAddr + header->segments[0].file_off,
            ((u64)g_heapAddr) + header->segments[0].file_off,
            header->segments[0].size);
        if (R_FAILED(rc))
            diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 24));

        rc = svcUnmapProcessCodeMemory(
            g_procHandle, g_nroAddr + header->segments[1].file_off,
            ((u64)g_heapAddr) + header->segments[1].file_off,
            header->segments[1].size);
        if (R_FAILED(rc))
            diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 25));

        rc = svcUnmapProcessCodeMemory(
            g_procHandle, g_nroAddr + header->segments[2].file_off,
            ((u64)g_heapAddr) + header->segments[2].file_off, rw_size);
        if (R_FAILED(rc))
            diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 26));

        svcBreak(BreakReason_NotificationOnlyFlag | BreakReason_PostUnloadDll,
                 g_nroAddr, g_nroSize);

        g_nroAddr = g_nroSize = 0;
    }

    if (g_nextNroPath[0] == '\0') {
        if (g_launchedOnce) {
            selfExitToHome();
        }
        memcpy(g_nextNroPath, DEFAULT_NRO, sizeof(DEFAULT_NRO));
        memcpy(g_nextArgv, DEFAULT_ARGV, sizeof(DEFAULT_ARGV));
        g_launchedOnce = true;
    } else {
        ensureEshopArgvForPipensx();
    }

    memcpy(g_argv, g_nextArgv, sizeof(g_argv));

    svcBreak(BreakReason_NotificationOnlyFlag | BreakReason_PreLoadDll,
             (uintptr_t)g_argv, sizeof(g_argv));

    uint8_t* nrobuf = (uint8_t*)g_heapAddr;
    NroStart* start = (NroStart*)(nrobuf + 0);
    header = (NroHeader*)(nrobuf + sizeof(NroStart));
    uint8_t* rest =
        (uint8_t*)(nrobuf + sizeof(NroStart) + sizeof(NroHeader));

    rc = fsdevMountSdmc();
    if (R_FAILED(rc))
        selfExitToHome();

    int fd = open(g_nextNroPath, O_RDONLY);
    if (fd < 0) {
        fsdevUnmountAll();
        selfExitToHome();
    }

    g_nextNroPath[0] = '\0';
    g_nextArgv[0] = '\0';

    if (read(fd, start, sizeof(*start)) != (ssize_t)sizeof(*start) ||
        read(fd, header, sizeof(*header)) != (ssize_t)sizeof(*header) ||
        header->magic != NROHEADER_MAGIC) {
        close(fd);
        fsdevUnmountAll();
        selfExitToHome();
    }

    size_t rest_size = header->size - (sizeof(NroStart) + sizeof(NroHeader));
    if (header->size + header->bss_size > g_heapSize ||
        read(fd, rest, rest_size) != (ssize_t)rest_size) {
        close(fd);
        fsdevUnmountAll();
        selfExitToHome();
    }

    close(fd);
    fsdevUnmountAll();

    size_t total_size = header->size + header->bss_size;
    total_size = (total_size + 0xFFF) & ~0xFFF;

    rw_size = header->segments[2].size + header->bss_size;
    rw_size = (rw_size + 0xFFF) & ~0xFFF;

    for (int i = 0; i < 3; i++) {
        if (header->segments[i].file_off >= header->size ||
            header->segments[i].size > header->size ||
            (header->segments[i].file_off + header->segments[i].size) >
                header->size) {
            selfExitToHome();
        }
    }

    memcpy(&g_nroHeader, header, sizeof(g_nroHeader));
    header = &g_nroHeader;

    virtmemLock();
    void* map_addr = virtmemFindCodeMemory(total_size, 0);
    rc = svcMapProcessCodeMemory(g_procHandle, (u64)map_addr, (u64)nrobuf,
                                 total_size);
    virtmemUnlock();

    if (R_FAILED(rc))
        diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 18));

    rc = svcSetProcessMemoryPermission(
        g_procHandle, (u64)map_addr + header->segments[0].file_off,
        header->segments[0].size, Perm_R | Perm_X);
    if (R_FAILED(rc))
        diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 19));

    rc = svcSetProcessMemoryPermission(
        g_procHandle, (u64)map_addr + header->segments[1].file_off,
        header->segments[1].size, Perm_R);
    if (R_FAILED(rc))
        diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 20));

    rc = svcSetProcessMemoryPermission(
        g_procHandle, (u64)map_addr + header->segments[2].file_off, rw_size,
        Perm_Rw);
    if (R_FAILED(rc))
        diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 21));

    u64 nro_size = header->segments[2].file_off + rw_size;
    u64 nro_heap_start = ((u64)g_heapAddr) + nro_size;
    u64 nro_heap_size = g_heapSize + (u64)g_heapAddr - (u64)nro_heap_start;

#define M EntryFlag_IsMandatory

    static ConfigEntry entries[] = {
        {EntryType_MainThreadHandle, 0, {0, 0}},
        {EntryType_ProcessHandle, 0, {0, 0}},
        {EntryType_AppletType, 0, {AppletType_LibraryApplet, 0}},
        {EntryType_OverrideHeap, M, {0, 0}},
        {EntryType_Argv, 0, {0, 0}},
        {EntryType_NextLoadPath, 0, {0, 0}},
        {EntryType_LastLoadResult, 0, {0, 0}},
        {EntryType_SyscallAvailableHint, 0, {UINT64_MAX, UINT64_MAX}},
        {EntryType_SyscallAvailableHint2, 0, {UINT64_MAX, 0}},
        {EntryType_RandomSeed, 0, {0, 0}},
        {EntryType_UserIdStorage, 0, {(u64)(uintptr_t)&g_userIdStorage, 0}},
        {EntryType_HosVersion, 0, {0, 0}},
        {EntryType_EndOfList,
         0,
         {(u64)(uintptr_t)g_noticeText, sizeof(g_noticeText)}},
    };

    ConfigEntry* entry_AppletType = &entries[2];
    ConfigEntry* entry_Syscalls = &entries[7];

    if (g_isApplication) {
        entry_AppletType->Value[0] = AppletType_SystemApplication;
        entry_AppletType->Value[1] = EnvAppletFlags_ApplicationOverride;
    }

    if (!(g_codeMemoryCapability & BIT(0))) {
        entry_Syscalls->Value[0x4B / 64] &= ~(1UL << (0x4B % 64));
    }
    if (!(g_codeMemoryCapability & BIT(1))) {
        entry_Syscalls->Value[0x4C / 64] &= ~(1UL << (0x4C % 64));
    }

    entries[0].Value[0] = envGetMainThreadHandle();
    entries[1].Value[0] = g_procHandle;
    entries[3].Value[0] = nro_heap_start;
    entries[3].Value[1] = nro_heap_size;
    entries[4].Value[1] = (u64)(uintptr_t)&g_argv[0];
    entries[5].Value[0] = (u64)(uintptr_t)&g_nextNroPath[0];
    entries[5].Value[1] = (u64)(uintptr_t)&g_nextArgv[0];
    entries[6].Value[0] = g_lastRet;
    entries[9].Value[0] = randomGet64();
    entries[9].Value[1] = randomGet64();
    entries[11].Value[0] = hosversionGet();
    entries[11].Value[1] =
        hosversionIsAtmosphere() ? 0x41544d4f53504852UL : 0;

    g_nroAddr = (u64)map_addr;
    g_nroSize = nro_size;

    svcBreak(BreakReason_NotificationOnlyFlag | BreakReason_PostLoadDll,
             g_nroAddr, g_nroSize);

    nroEntrypointTrampoline(&entries[0], -1, g_nroAddr);
}

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;
    memcpy(g_savedTls, (const u8*)armGetTls() + 0x100, 0x100);

    getIsApplication();
    smExit();
    setupHbHeap();
    getOwnProcessHandle();
    getCodeMemoryCapability();
    loadNro();

    selfExitToHome();
    return 0;
}
