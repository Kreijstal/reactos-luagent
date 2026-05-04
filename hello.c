/*
 * Serial Shell for ReactOS LiveCD (hello.exe)
 *
 * A lightweight remote shell over COM2, giving headless command-line
 * access to a ReactOS LiveCD from the host machine.
 *
 * Build:
 *   x86_64-w64-mingw32-gcc -o hello.exe hello.c -mconsole
 *
 * Test under Wine:
 *   printf "echo hi\r\nwhoami\r\nexit\r\n" | wine hello.exe --stdio
 *
 * Deploy on LiveCD:
 *   1. Add to the ISO file list:
 *        echo "reactos/system32/hello.exe=/tmp/hello.exe" \
 *          >> build/boot/livecd.Debug.lst
 *   2. Patch userinit.c to launch hello.exe at startup (see below).
 *   3. ninja livecd
 *
 * QEMU (COM1=debug, COM2=shell):
 *   qemu-system-x86_64 -m 512 -cdrom build/livecd.iso -boot d \
 *     -serial file:serial.log -serial pty -enable-kvm -display none
 *
 * Connect:
 *   screen /dev/pts/N 115200
 *   # or: cat /dev/pts/N & printf "whoami\r\n" > /dev/pts/N
 *
 * Userinit autorun hack (not committed):
 *   In base/system/userinit/userinit.c, top of wWinMain():
 *     STARTUPINFOW ssi; PROCESS_INFORMATION spi;
 *     WCHAR szCmd[] = L"hello.exe";
 *     ZeroMemory(&ssi, sizeof(ssi)); ZeroMemory(&spi, sizeof(spi));
 *     ssi.cb = sizeof(ssi);
 *     CreateProcessW(NULL, szCmd, NULL, NULL, FALSE,
 *                    CREATE_NEW_CONSOLE, NULL, NULL, &ssi, &spi);
 *   This only works on a pure LiveCD boot (no installed OS on disk).
 *   With an NTFS install present, the on-disk userinit runs instead;
 *   launch hello.exe manually: D:\reactos\system32\hello.exe
 *
 * Architecture:
 *   Transport (tx_write/tx_read1) is decoupled from the REPL, so the
 *   shell logic can be tested with --stdio under Wine without COM2.
 *
 * Builtins:
 *   echo, cd, pwd, set, exit
 *   diag [host] [port]  - rerun network diagnostics
 *   tcpconnect host port
 *   echoserver [port]
 *   stopserver
 *   luagent [port]
 *
 * External: CreateProcess directly, fallback to cmd.exe /c (10s timeout)
 *
 * Known issues:
 *   - KVM may not deliver COM2 RX interrupts (IRQ 3). Short ReadFile
 *     timeouts (500ms) work around this by polling instead of blocking.
 *   - Double prompt ($ $) on \r\n input — cosmetic, from treating
 *     \r and \n as independent line terminators.
 */

#include <winsock2.h>
#include <windows.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdarg.h>

#ifdef _MSC_VER
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "iphlpapi.lib")
#endif

/* ---- Transport layer ---- */

static HANDLE hIn  = INVALID_HANDLE_VALUE;
static HANDLE hOut = INVALID_HANDLE_VALUE;
static CRITICAL_SECTION gTxLock;
static BOOL gWinsockReady = FALSE;
static SOCKET gEchoListen = INVALID_SOCKET;
static HANDLE gEchoThread = NULL;
static volatile LONG gEchoStop = 0;
static volatile LONG gKeepRunning = 1;
static unsigned short gEchoPort = 7001;
static SERVICE_STATUS_HANDLE gSvcHandle = NULL;
static SERVICE_STATUS gSvcStatus;
static HANDLE gWatchThread = NULL;
static volatile LONG gWatchStop = 0;
static volatile LONG gLuagentStarted = 0;

#define HELLO_SERVICE_NAME "HelloSerial"

#define HELLO_DEFAULT_PROBE_HOST "10.0.2.2"
#define HELLO_DEFAULT_PROBE_PORT 7000
#define HELLO_DEFAULT_LUAGENT_PORT 7000
#define HELLO_WATCH_INTERVAL_MS 3000
#define HELLO_COM2_WAIT_MS 60000
#define HELLO_COM2_RETRY_MS 1000
#define HELLO_MAX_DRIVERS 512
#define HELLO_MAX_VOLUMES 64

typedef struct HELLO_DRIVER_ENTRY
{
    char name[128];
    DWORD state;
} HELLO_DRIVER_ENTRY;

typedef struct HELLO_DRIVER_SNAPSHOT
{
    DWORD count;
    HELLO_DRIVER_ENTRY entries[HELLO_MAX_DRIVERS];
} HELLO_DRIVER_SNAPSHOT;

typedef struct HELLO_VOLUME_ENTRY
{
    char root[8];
    char type_name[16];
    char fs_name[32];
    char volume_label[64];
    ULONGLONG total_mb;
    ULONGLONG free_mb;
} HELLO_VOLUME_ENTRY;

typedef struct HELLO_VOLUME_SNAPSHOT
{
    DWORD count;
    HELLO_VOLUME_ENTRY entries[HELLO_MAX_VOLUMES];
} HELLO_VOLUME_SNAPSHOT;

static BOOL init_com2(void);
static BOOL wait_for_com2(DWORD timeout_ms);
static void init_stdio(void);
static void repl_loop(void);
static void launch_winlogon_shell(void);

static void tx_write(const char *s)
{
    DWORD written;
    EnterCriticalSection(&gTxLock);
    WriteFile(hOut, s, (DWORD)strlen(s), &written, NULL);
    LeaveCriticalSection(&gTxLock);
}

static void tx_writebuf(const char *buf, DWORD len)
{
    DWORD written;
    EnterCriticalSection(&gTxLock);
    WriteFile(hOut, buf, len, &written, NULL);
    LeaveCriticalSection(&gTxLock);
}

static BOOL tx_read1(char *c)
{
    DWORD nread;
    DWORD ticks = 0;
    for (;;) {
        if (InterlockedCompareExchange(&gKeepRunning, 0, 0) == 0)
            return FALSE;
        if (ReadFile(hIn, c, 1, &nread, NULL) && nread == 1)
            return TRUE;
        ticks++;
        if (ticks % 5 == 0)
            OutputDebugStringA("serial-shell: waiting for input\n");
    }
}

/* ---- REPL ---- */

/*
 * Read one line. \r and \n each terminate independently.
 * \r\n produces one line + one empty return (skipped by caller).
 */
static int repl_readline(char *buf, int max)
{
    int pos = 0;

    while (pos < max - 1) {
        char c;
        if (!tx_read1(&c))
            continue;

        if (c == '\r' || c == '\n') {
            buf[pos] = '\0';
            if (pos > 0)
                tx_write("\r\n");
            return pos;
        }

        if (c == '\b' || c == 0x7f) {
            if (pos > 0) {
                pos--;
                tx_write("\b \b");
            }
            continue;
        }

        buf[pos] = c;
        tx_writebuf(&c, 1);
        pos++;
    }
    buf[pos] = '\0';
    return pos;
}

static DWORD WINAPI pipe_output(LPVOID ctx)
{
    HANDLE hRd = (HANDLE)ctx;
    char buf[256];
    DWORD br;
    while (ReadFile(hRd, buf, sizeof(buf), &br, NULL) && br > 0) {
        DWORD i, start = 0;
        for (i = 0; i < br; i++) {
            if (buf[i] == '\n') {
                if (i > start)
                    tx_writebuf(&buf[start], i - start);
                tx_write("\r\n");
                start = i + 1;
            }
        }
        if (start < br)
            tx_writebuf(&buf[start], br - start);
    }
    return 0;
}

/* ---- Network diagnostics ---- */

static void tx_printf(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;

    va_start(ap, fmt);
    _vsnprintf(buf, sizeof(buf) - 1, fmt, ap);
    va_end(ap);
    buf[sizeof(buf) - 1] = '\0';
    tx_write(buf);
}

static const char *driver_state_name(DWORD state)
{
    switch (state)
    {
        case SERVICE_STOPPED: return "stopped";
        case SERVICE_START_PENDING: return "start-pending";
        case SERVICE_STOP_PENDING: return "stop-pending";
        case SERVICE_RUNNING: return "running";
        case SERVICE_CONTINUE_PENDING: return "continue-pending";
        case SERVICE_PAUSE_PENDING: return "pause-pending";
        case SERVICE_PAUSED: return "paused";
        default: return "other";
    }
}

static const char *drive_type_name(UINT type, const char *root)
{
    if ((root[0] == 'A' || root[0] == 'B') &&
        root[1] == ':' && root[2] == '\\' &&
        type == DRIVE_REMOVABLE)
    {
        return "floppy";
    }

    switch (type)
    {
        case DRIVE_REMOVABLE: return "removable";
        case DRIVE_FIXED: return "harddrive";
        case DRIVE_REMOTE: return "remote";
        case DRIVE_CDROM: return "cd";
        case DRIVE_RAMDISK: return "ramdisk";
        case DRIVE_NO_ROOT_DIR: return "noroot";
        case DRIVE_UNKNOWN:
        default:
            return "unknown";
    }
}

static int compare_driver_entries(const void *lhs, const void *rhs)
{
    const HELLO_DRIVER_ENTRY *a = (const HELLO_DRIVER_ENTRY *)lhs;
    const HELLO_DRIVER_ENTRY *b = (const HELLO_DRIVER_ENTRY *)rhs;
    return _stricmp(a->name, b->name);
}

static int compare_volume_entries(const void *lhs, const void *rhs)
{
    const HELLO_VOLUME_ENTRY *a = (const HELLO_VOLUME_ENTRY *)lhs;
    const HELLO_VOLUME_ENTRY *b = (const HELLO_VOLUME_ENTRY *)rhs;
    return _stricmp(a->root, b->root);
}

static BOOL capture_driver_snapshot(HELLO_DRIVER_SNAPSHOT *snap)
{
    SC_HANDLE scm = NULL;
    DWORD bytes_needed = 0, count = 0, resume = 0, i;
    BYTE *buf = NULL;

    ZeroMemory(snap, sizeof(*snap));

    scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_ENUMERATE_SERVICE);
    if (!scm)
    {
        tx_printf("[diag] OpenSCManager failed: %lu\r\n", GetLastError());
        return FALSE;
    }

    EnumServicesStatusExA(scm,
                          SC_ENUM_PROCESS_INFO,
                          SERVICE_DRIVER,
                          SERVICE_STATE_ALL,
                          NULL,
                          0,
                          &bytes_needed,
                          &count,
                          &resume,
                          NULL);

    if (GetLastError() != ERROR_MORE_DATA || bytes_needed == 0)
    {
        tx_printf("[diag] EnumServicesStatusEx size probe failed: %lu\r\n", GetLastError());
        CloseServiceHandle(scm);
        return FALSE;
    }

    buf = (BYTE *)malloc(bytes_needed);
    if (!buf)
    {
        tx_write("[diag] out of memory while enumerating drivers\r\n");
        CloseServiceHandle(scm);
        return FALSE;
    }

    if (!EnumServicesStatusExA(scm,
                               SC_ENUM_PROCESS_INFO,
                               SERVICE_DRIVER,
                               SERVICE_STATE_ALL,
                               buf,
                               bytes_needed,
                               &bytes_needed,
                               &count,
                               &resume,
                               NULL))
    {
        tx_printf("[diag] EnumServicesStatusEx failed: %lu\r\n", GetLastError());
        free(buf);
        CloseServiceHandle(scm);
        return FALSE;
    }

    if (count > HELLO_MAX_DRIVERS)
        count = HELLO_MAX_DRIVERS;

    snap->count = count;
    for (i = 0; i < count; ++i)
    {
        ENUM_SERVICE_STATUS_PROCESSA *svc = ((ENUM_SERVICE_STATUS_PROCESSA *)buf) + i;
        lstrcpynA(snap->entries[i].name, svc->lpServiceName, ARRAYSIZE(snap->entries[i].name));
        snap->entries[i].state = svc->ServiceStatusProcess.dwCurrentState;
    }

    qsort(snap->entries, snap->count, sizeof(snap->entries[0]), compare_driver_entries);

    free(buf);
    CloseServiceHandle(scm);
    return TRUE;
}

static BOOL capture_volume_snapshot(HELLO_VOLUME_SNAPSHOT *snap)
{
    char drives[512];
    char *p;
    DWORD n;

    ZeroMemory(snap, sizeof(*snap));

    n = GetLogicalDriveStringsA(sizeof(drives), drives);
    if (n == 0 || n > sizeof(drives))
    {
        tx_printf("[diag] GetLogicalDriveStrings failed: %lu\r\n", GetLastError());
        return FALSE;
    }

    for (p = drives; *p && snap->count < HELLO_MAX_VOLUMES; p += strlen(p) + 1)
    {
        HELLO_VOLUME_ENTRY *entry = &snap->entries[snap->count];
        UINT type = GetDriveTypeA(p);
        ULARGE_INTEGER free_bytes, total_bytes, total_free;
        char fs_name[MAX_PATH] = "";
        char label[MAX_PATH] = "";

        ZeroMemory(entry, sizeof(*entry));
        lstrcpynA(entry->root, p, ARRAYSIZE(entry->root));
        lstrcpynA(entry->type_name, drive_type_name(type, p), ARRAYSIZE(entry->type_name));

        if (GetVolumeInformationA(p,
                                  label,
                                  sizeof(label),
                                  NULL,
                                  NULL,
                                  NULL,
                                  fs_name,
                                  sizeof(fs_name)))
        {
            lstrcpynA(entry->fs_name, fs_name, ARRAYSIZE(entry->fs_name));
            lstrcpynA(entry->volume_label, label, ARRAYSIZE(entry->volume_label));
        }
        else
        {
            lstrcpynA(entry->fs_name, "unknown", ARRAYSIZE(entry->fs_name));
            lstrcpynA(entry->volume_label, "-", ARRAYSIZE(entry->volume_label));
        }

        if (GetDiskFreeSpaceExA(p, &free_bytes, &total_bytes, &total_free))
        {
            entry->total_mb = total_bytes.QuadPart / (1024ULL * 1024ULL);
            entry->free_mb = total_free.QuadPart / (1024ULL * 1024ULL);
        }

        ++snap->count;
    }

    qsort(snap->entries, snap->count, sizeof(snap->entries[0]), compare_volume_entries);
    return TRUE;
}

static BOOL ensure_winsock(void)
{
    WSADATA wsa;
    int err;

    if (gWinsockReady)
        return TRUE;

    err = WSAStartup(MAKEWORD(2, 2), &wsa);
    if (err != 0)
    {
        tx_printf("[diag] WSAStartup failed: %d\r\n", err);
        return FALSE;
    }

    gWinsockReady = TRUE;
    return TRUE;
}

static void print_adapter_info(void)
{
    DWORD len = 0;
    IP_ADAPTER_INFO *info = NULL;
    IP_ADAPTER_INFO *cur;
    DWORD err;

    err = GetAdaptersInfo(NULL, &len);
    if (err != ERROR_BUFFER_OVERFLOW)
    {
        tx_printf("[diag] GetAdaptersInfo size probe failed: %lu\r\n", err);
        return;
    }

    info = (IP_ADAPTER_INFO *)malloc(len);
    if (!info)
    {
        tx_write("[diag] out of memory while querying adapters\r\n");
        return;
    }

    err = GetAdaptersInfo(info, &len);
    if (err != NO_ERROR)
    {
        tx_printf("[diag] GetAdaptersInfo failed: %lu\r\n", err);
        free(info);
        return;
    }

    for (cur = info; cur; cur = cur->Next)
    {
        tx_printf("[diag] adapter=%s ip=%s mask=%s gw=%s dhcp=%s\r\n",
                  cur->Description,
                  cur->IpAddressList.IpAddress.String,
                  cur->IpAddressList.IpMask.String,
                  cur->GatewayList.IpAddress.String,
                  cur->DhcpEnabled ? "on" : "off");
    }

    free(info);
}

static void print_memory_info(void)
{
    MEMORYSTATUSEX ms;

    ZeroMemory(&ms, sizeof(ms));
    ms.dwLength = sizeof(ms);
    if (!GlobalMemoryStatusEx(&ms))
    {
        tx_printf("[diag] GlobalMemoryStatusEx failed: %lu\r\n", GetLastError());
        return;
    }

    tx_printf("[diag] memory load=%lu%% total_phys=%I64uMB avail_phys=%I64uMB total_page=%I64uMB avail_page=%I64uMB\r\n",
              ms.dwMemoryLoad,
              (unsigned long long)(ms.ullTotalPhys / (1024ULL * 1024ULL)),
              (unsigned long long)(ms.ullAvailPhys / (1024ULL * 1024ULL)),
              (unsigned long long)(ms.ullTotalPageFile / (1024ULL * 1024ULL)),
              (unsigned long long)(ms.ullAvailPageFile / (1024ULL * 1024ULL)));
}

static void print_drive_info(void)
{
    HELLO_VOLUME_SNAPSHOT snap;
    DWORD i;

    if (!capture_volume_snapshot(&snap))
        return;

    for (i = 0; i < snap.count; ++i)
    {
        HELLO_VOLUME_ENTRY *entry = &snap.entries[i];
        tx_printf("[diag] drive=%s type=%s fs=%s label=%s total=%I64uMB free=%I64uMB\r\n",
                  entry->root,
                  entry->type_name,
                  entry->fs_name[0] ? entry->fs_name : "unknown",
                  entry->volume_label[0] ? entry->volume_label : "-",
                  (unsigned long long)entry->total_mb,
                  (unsigned long long)entry->free_mb);
    }
}

static void print_driver_info(void)
{
    HELLO_DRIVER_SNAPSHOT snap;
    DWORD i;

    if (!capture_driver_snapshot(&snap))
        return;

    tx_printf("[diag] drivers detected=%lu\r\n", snap.count);
    for (i = 0; i < snap.count; ++i)
    {
        tx_printf("[diag] driver=%s state=%s\r\n",
                  snap.entries[i].name,
                  driver_state_name(snap.entries[i].state));
    }
}

static BOOL resolve_ipv4(const char *host, struct sockaddr_in *addr)
{
    unsigned long ip;
    struct hostent *he;

    ZeroMemory(addr, sizeof(*addr));
    addr->sin_family = AF_INET;

    ip = inet_addr(host);
    if (ip != INADDR_NONE)
    {
        addr->sin_addr.s_addr = ip;
        return TRUE;
    }

    he = gethostbyname(host);
    if (!he || he->h_addrtype != AF_INET || he->h_length != sizeof(addr->sin_addr))
        return FALSE;

    memcpy(&addr->sin_addr, he->h_addr_list[0], sizeof(addr->sin_addr));
    return TRUE;
}

static BOOL tcp_probe_connect(const char *host, unsigned short port, DWORD timeout_ms)
{
    SOCKET s;
    struct sockaddr_in addr;
    u_long nonblock = 1;
    fd_set wfds;
    struct timeval tv;
    int err;
    int soerr;
    int soerr_len = sizeof(soerr);

    if (!ensure_winsock())
        return FALSE;

    if (!resolve_ipv4(host, &addr))
    {
        tx_printf("[diag] resolve failed for %s\r\n", host);
        return FALSE;
    }

    addr.sin_port = htons(port);
    s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET)
    {
        tx_printf("[diag] socket failed: %d\r\n", WSAGetLastError());
        return FALSE;
    }

    ioctlsocket(s, FIONBIO, &nonblock);
    err = connect(s, (struct sockaddr *)&addr, sizeof(addr));
    if (err == SOCKET_ERROR)
    {
        err = WSAGetLastError();
        if (err != WSAEWOULDBLOCK && err != WSAEINPROGRESS && err != WSAEINVAL)
        {
            tx_printf("[diag] connect %s:%u failed immediately: %d\r\n", host, port, err);
            closesocket(s);
            return FALSE;
        }

        FD_ZERO(&wfds);
        FD_SET(s, &wfds);
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;

        err = select(0, NULL, &wfds, NULL, &tv);
        if (err <= 0)
        {
            tx_printf("[diag] connect %s:%u timed out\r\n", host, port);
            closesocket(s);
            return FALSE;
        }

        if (getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&soerr, &soerr_len) != 0 || soerr != 0)
        {
            tx_printf("[diag] connect %s:%u failed: %d\r\n", host, port,
                      soerr ? soerr : WSAGetLastError());
            closesocket(s);
            return FALSE;
        }
    }

    tx_printf("[diag] connect %s:%u ok\r\n", host, port);
    closesocket(s);
    return TRUE;
}

static DWORD WINAPI echo_server_main(LPVOID ctx)
{
    SOCKET listen_sock = (SOCKET)ctx;

    while (InterlockedCompareExchange(&gEchoStop, 0, 0) == 0)
    {
        struct sockaddr_in peer;
        int peer_len = sizeof(peer);
        SOCKET client = accept(listen_sock, (struct sockaddr *)&peer, &peer_len);
        if (client == INVALID_SOCKET)
        {
            int err = WSAGetLastError();
            if (InterlockedCompareExchange(&gEchoStop, 0, 0) != 0)
                break;
            tx_printf("[diag] echoserver accept failed: %d\r\n", err);
            Sleep(250);
            continue;
        }

        tx_printf("[diag] echoserver client=%s:%u\r\n",
                  inet_ntoa(peer.sin_addr), ntohs(peer.sin_port));

        for (;;)
        {
            char buf[512];
            int n = recv(client, buf, sizeof(buf), 0);
            if (n <= 0)
                break;
            send(client, buf, n, 0);
        }

        closesocket(client);
        tx_write("[diag] echoserver client disconnected\r\n");
    }

    return 0;
}

static BOOL start_echo_server(unsigned short port)
{
    SOCKET s;
    struct sockaddr_in addr;
    BOOL opt = TRUE;

    if (!ensure_winsock())
        return FALSE;

    if (gEchoThread)
    {
        tx_printf("[diag] echoserver already running on %u\r\n", gEchoPort);
        return TRUE;
    }

    s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET)
    {
        tx_printf("[diag] echoserver socket failed: %d\r\n", WSAGetLastError());
        return FALSE;
    }

    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char *)&opt, sizeof(opt));

    ZeroMemory(&addr, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);

    if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) == SOCKET_ERROR)
    {
        tx_printf("[diag] echoserver bind %u failed: %d\r\n", port, WSAGetLastError());
        closesocket(s);
        return FALSE;
    }

    if (listen(s, 4) == SOCKET_ERROR)
    {
        tx_printf("[diag] echoserver listen %u failed: %d\r\n", port, WSAGetLastError());
        closesocket(s);
        return FALSE;
    }

    InterlockedExchange(&gEchoStop, 0);
    gEchoListen = s;
    gEchoPort = port;
    gEchoThread = CreateThread(NULL, 0, echo_server_main, (LPVOID)s, 0, NULL);
    if (!gEchoThread)
    {
        tx_printf("[diag] echoserver thread failed: %lu\r\n", GetLastError());
        closesocket(s);
        gEchoListen = INVALID_SOCKET;
        return FALSE;
    }

    tx_printf("[diag] echoserver listening on %u\r\n", gEchoPort);
    return TRUE;
}

static void stop_echo_server(void)
{
    if (!gEchoThread)
        return;

    InterlockedExchange(&gEchoStop, 1);
    if (gEchoListen != INVALID_SOCKET)
    {
        closesocket(gEchoListen);
        gEchoListen = INVALID_SOCKET;
    }

    WaitForSingleObject(gEchoThread, 3000);
    CloseHandle(gEchoThread);
    gEchoThread = NULL;
    tx_write("[diag] echoserver stopped\r\n");
}

static void run_network_diagnostics(const char *host, unsigned short port)
{
    char name[256];

    tx_write("[diag] startup network diagnostics\r\n");
    if (!ensure_winsock())
        return;

    if (gethostname(name, sizeof(name)) == 0)
        tx_printf("[diag] hostname=%s\r\n", name);
    else
        tx_printf("[diag] gethostname failed: %d\r\n", WSAGetLastError());

    print_adapter_info();
    start_echo_server(gEchoPort);
    tcp_probe_connect(host, port, 3000);
}

static void run_system_diagnostics(const char *host, unsigned short port)
{
    print_memory_info();
    print_drive_info();
    print_driver_info();
    run_network_diagnostics(host, port);
}

static const HELLO_DRIVER_ENTRY *find_driver_entry(const HELLO_DRIVER_SNAPSHOT *snap, const char *name)
{
    DWORD i;
    for (i = 0; i < snap->count; ++i)
    {
        if (_stricmp(snap->entries[i].name, name) == 0)
            return &snap->entries[i];
    }
    return NULL;
}

static const HELLO_VOLUME_ENTRY *find_volume_entry(const HELLO_VOLUME_SNAPSHOT *snap, const char *root)
{
    DWORD i;
    for (i = 0; i < snap->count; ++i)
    {
        if (_stricmp(snap->entries[i].root, root) == 0)
            return &snap->entries[i];
    }
    return NULL;
}

static void report_driver_changes(const HELLO_DRIVER_SNAPSHOT *prev, const HELLO_DRIVER_SNAPSHOT *cur)
{
    DWORD i;

    for (i = 0; i < cur->count; ++i)
    {
        const HELLO_DRIVER_ENTRY *old = find_driver_entry(prev, cur->entries[i].name);
        if (!old)
        {
            tx_printf("[watch] driver-added name=%s state=%s\r\n",
                      cur->entries[i].name,
                      driver_state_name(cur->entries[i].state));
            continue;
        }

        if (old->state != cur->entries[i].state)
        {
            tx_printf("[watch] driver-state name=%s %s -> %s\r\n",
                      cur->entries[i].name,
                      driver_state_name(old->state),
                      driver_state_name(cur->entries[i].state));
        }
    }

    for (i = 0; i < prev->count; ++i)
    {
        if (!find_driver_entry(cur, prev->entries[i].name))
        {
            tx_printf("[watch] driver-removed name=%s last_state=%s\r\n",
                      prev->entries[i].name,
                      driver_state_name(prev->entries[i].state));
        }
    }
}

static void report_volume_changes(const HELLO_VOLUME_SNAPSHOT *prev, const HELLO_VOLUME_SNAPSHOT *cur)
{
    DWORD i;

    for (i = 0; i < cur->count; ++i)
    {
        const HELLO_VOLUME_ENTRY *old = find_volume_entry(prev, cur->entries[i].root);
        if (!old)
        {
            tx_printf("[watch] volume-added root=%s type=%s fs=%s label=%s total=%I64uMB free=%I64uMB\r\n",
                      cur->entries[i].root,
                      cur->entries[i].type_name,
                      cur->entries[i].fs_name,
                      cur->entries[i].volume_label,
                      (unsigned long long)cur->entries[i].total_mb,
                      (unsigned long long)cur->entries[i].free_mb);
            continue;
        }

        if (_stricmp(old->type_name, cur->entries[i].type_name) != 0 ||
            _stricmp(old->fs_name, cur->entries[i].fs_name) != 0 ||
            _stricmp(old->volume_label, cur->entries[i].volume_label) != 0)
        {
            tx_printf("[watch] volume-meta root=%s type=%s->%s fs=%s->%s label=%s->%s\r\n",
                      cur->entries[i].root,
                      old->type_name, cur->entries[i].type_name,
                      old->fs_name, cur->entries[i].fs_name,
                      old->volume_label, cur->entries[i].volume_label);
        }

        if (old->total_mb != cur->entries[i].total_mb || old->free_mb != cur->entries[i].free_mb)
        {
            tx_printf("[watch] volume-size root=%s total=%I64uMB->%I64uMB free=%I64uMB->%I64uMB\r\n",
                      cur->entries[i].root,
                      (unsigned long long)old->total_mb,
                      (unsigned long long)cur->entries[i].total_mb,
                      (unsigned long long)old->free_mb,
                      (unsigned long long)cur->entries[i].free_mb);
        }
    }

    for (i = 0; i < prev->count; ++i)
    {
        if (!find_volume_entry(cur, prev->entries[i].root))
        {
            tx_printf("[watch] volume-removed root=%s type=%s fs=%s label=%s\r\n",
                      prev->entries[i].root,
                      prev->entries[i].type_name,
                      prev->entries[i].fs_name,
                      prev->entries[i].volume_label);
        }
    }
}

static DWORD WINAPI watch_thread_main(LPVOID ctx)
{
    HELLO_DRIVER_SNAPSHOT prev_drivers, cur_drivers;
    HELLO_VOLUME_SNAPSHOT prev_volumes, cur_volumes;
    (void)ctx;

    ZeroMemory(&prev_drivers, sizeof(prev_drivers));
    ZeroMemory(&prev_volumes, sizeof(prev_volumes));

    capture_driver_snapshot(&prev_drivers);
    capture_volume_snapshot(&prev_volumes);

    while (InterlockedCompareExchange(&gWatchStop, 0, 0) == 0 &&
           InterlockedCompareExchange(&gKeepRunning, 0, 0) != 0)
    {
        Sleep(HELLO_WATCH_INTERVAL_MS);
        if (InterlockedCompareExchange(&gWatchStop, 0, 0) != 0 ||
            InterlockedCompareExchange(&gKeepRunning, 0, 0) == 0)
        {
            break;
        }

        if (capture_driver_snapshot(&cur_drivers))
        {
            report_driver_changes(&prev_drivers, &cur_drivers);
            prev_drivers = cur_drivers;
        }

        if (capture_volume_snapshot(&cur_volumes))
        {
            report_volume_changes(&prev_volumes, &cur_volumes);
            prev_volumes = cur_volumes;
        }
    }

    return 0;
}

static void start_watch_thread(void)
{
    if (gWatchThread)
        return;

    InterlockedExchange(&gWatchStop, 0);
    gWatchThread = CreateThread(NULL, 0, watch_thread_main, NULL, 0, NULL);
    if (!gWatchThread)
        tx_printf("[diag] watch thread failed: %lu\r\n", GetLastError());
    else
        tx_printf("[diag] watch thread started interval=%ums\r\n", HELLO_WATCH_INTERVAL_MS);
}

static void stop_watch_thread(void)
{
    if (!gWatchThread)
        return;

    InterlockedExchange(&gWatchStop, 1);
    WaitForSingleObject(gWatchThread, HELLO_WATCH_INTERVAL_MS + 2000);
    CloseHandle(gWatchThread);
    gWatchThread = NULL;
    tx_write("[diag] watch thread stopped\r\n");
}

static void start_luagent(unsigned short port)
{
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    char exe_path[MAX_PATH];
    char workdir[MAX_PATH];
    char cmd[256];
    UINT len;
    DWORD exit_code = 0;

    if (InterlockedCompareExchange(&gLuagentStarted, 1, 0) != 0) {
        tx_printf("[diag] luagent already started port=%u\r\n", (unsigned int) port);
        return;
    }

    len = GetSystemDirectoryA(workdir, sizeof(workdir));
    if (len == 0 || len >= sizeof(workdir)) {
        tx_printf("[diag] GetSystemDirectory failed: %lu\r\n", GetLastError());
        return;
    }

    if (_snprintf(exe_path, sizeof(exe_path), "%s\\luagent.exe", workdir) < 0) {
        tx_write("[diag] luagent path too long\r\n");
        return;
    }

    if (_snprintf(cmd, sizeof(cmd), "\"%s\" %u", exe_path, (unsigned int) port) < 0) {
        tx_write("[diag] luagent command too long\r\n");
        return;
    }

    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    ZeroMemory(&pi, sizeof(pi));

    /* DETACHED_PROCESS, not CREATE_NO_WINDOW: luagent has no stdio use.
     * CREATE_NO_WINDOW forces consrv to allocate/inherit a console, which
     * fails when spawned from a session-0 service (STATUS 0xC0000142). */
    if (!CreateProcessA(exe_path, cmd, NULL, NULL, FALSE,
                        CREATE_NEW_PROCESS_GROUP | DETACHED_PROCESS,
                        NULL, workdir, &si, &pi)) {
        tx_printf("[diag] luagent start failed (%lu)\r\n", GetLastError());
        InterlockedExchange(&gLuagentStarted, 0);
        return;
    }

    tx_printf("[diag] luagent started pid=%lu port=%u cwd=%s\r\n",
              pi.dwProcessId, (unsigned int) port, workdir);

    /* Give the loader ~500 ms to fail early; report the exit code so the
     * operator sees loader failures instead of silently assuming success. */
    if (WaitForSingleObject(pi.hProcess, 500) == WAIT_OBJECT_0 &&
        GetExitCodeProcess(pi.hProcess, &exit_code)) {
        tx_printf("[diag] luagent exited early code=0x%08lx\r\n", exit_code);
        InterlockedExchange(&gLuagentStarted, 0);
    }

    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
}

/* Hard upper bound on a single command's runtime. pacman -Syu over a
 * slow mirror can comfortably take a minute; give it five. */
#define HELLO_RUN_CMD_TIMEOUT_MS  (5 * 60 * 1000)

static void run_cmd(const char *line)
{
    SECURITY_ATTRIBUTES sa;
    HANDLE hOutR = INVALID_HANDLE_VALUE, hOutW = INVALID_HANDLE_VALUE;
    HANDLE hInR  = INVALID_HANDLE_VALUE, hInW  = INVALID_HANDLE_VALUE;
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    char cmd[600];
    DWORD start_tick;

    ZeroMemory(&sa, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    /* Output: child writes stdout/stderr → parent forwards to COM2. */
    if (!CreatePipe(&hOutR, &hOutW, &sa, 0)) {
        tx_write("CreatePipe(out) failed\r\n");
        return;
    }
    SetHandleInformation(hOutR, HANDLE_FLAG_INHERIT, 0);

    /* Input: parent writes (from COM2) → child reads stdin. Without this
     * the child gets NUL on stdin and can't be driven interactively
     * (e.g. pacman's "Proceed? [Y/n]" prompt). */
    if (!CreatePipe(&hInR, &hInW, &sa, 0)) {
        tx_write("CreatePipe(in) failed\r\n");
        CloseHandle(hOutR);
        CloseHandle(hOutW);
        return;
    }
    SetHandleInformation(hInW, HANDLE_FLAG_INHERIT, 0);

    ZeroMemory(&si, sizeof(si));
    si.cb         = sizeof(si);
    si.dwFlags    = STARTF_USESTDHANDLES;
    si.hStdOutput = hOutW;
    si.hStdError  = hOutW;
    si.hStdInput  = hInR;

    ZeroMemory(&pi, sizeof(pi));

    /* Try running directly, fall back to cmd.exe /c */
    _snprintf(cmd, sizeof(cmd), "%s", line);
    if (!CreateProcessA(NULL, cmd, NULL, NULL, TRUE,
                        CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        _snprintf(cmd, sizeof(cmd), "cmd.exe /c %s", line);
        if (!CreateProcessA(NULL, cmd, NULL, NULL, TRUE,
                            CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
            char err[256];
            _snprintf(err, sizeof(err), "exec failed (%lu): %s\r\n",
                      GetLastError(), line);
            tx_write(err);
            CloseHandle(hOutW);
            CloseHandle(hInR);
            CloseHandle(hOutR);
            CloseHandle(hInW);
            return;
        }
    }

    /* Parent doesn't need its copies of the child-side handles. */
    CloseHandle(hOutW);
    CloseHandle(hInR);

    /* Spawn output drain thread so the child's stdout pipe never fills
     * up and stalls it. Existing thread reads hOutR until EOF. */
    {
        HANDLE hDrain = CreateThread(NULL, 0, pipe_output, hOutR, 0, NULL);

        /* Forward COM2 input to the child's stdin while it runs. COM2
         * has ReadTotalTimeoutConstant=500ms (see init_com2), so each
         * ReadFile returns within ~500ms regardless of activity. That
         * lets us cooperatively poll for child exit without spawning
         * yet another thread. */
        start_tick = GetTickCount();
        /* repl_readline returned on \r; the paired \n is still queued
         * on COM2.  Eat at most one leading \n so it isn't fed to the
         * child as a spurious empty line ahead of any real input. */
        {
            BOOL skip_pair_newline = TRUE;
            for (;;) {
                DWORD wait;
                char rxbuf[64];
                char xlated[64];
                DWORD nread = 0;
                DWORD nwritten;
                DWORD i, k;
                BOOL saw_cr = FALSE;

                wait = WaitForSingleObject(pi.hProcess, 0);
                if (wait != WAIT_TIMEOUT)
                    break;
                if (GetTickCount() - start_tick >= HELLO_RUN_CMD_TIMEOUT_MS) {
                    tx_write("\r\n[timeout - killed]\r\n");
                    TerminateProcess(pi.hProcess, 1);
                    break;
                }
                if (InterlockedCompareExchange(&gKeepRunning, 0, 0) == 0) {
                    TerminateProcess(pi.hProcess, 1);
                    break;
                }

                if (!ReadFile(hIn, rxbuf, sizeof(rxbuf), &nread, NULL) || nread == 0)
                    continue;

                {
                    DWORD off = 0;
                    if (skip_pair_newline) {
                        if (rxbuf[0] == '\n') {
                            off = 1;
                        }
                        skip_pair_newline = FALSE;
                    }
                    if (off >= nread)
                        continue;
                    /* Echo back to COM2 for visibility. */
                    tx_writebuf(rxbuf + off, nread - off);
                    /* Translate \r → \n and forward the chunk in one
                     * batched WriteFile so the child's ReadFile sees the
                     * full line atomically. */
                    k = 0;
                    for (i = off; i < nread; i++) {
                        char c = rxbuf[i];
                        if (c == '\r') {
                            xlated[k++] = '\n';
                            tx_write("\r\n");
                            saw_cr = TRUE;
                        } else if (c == '\n' && saw_cr) {
                            saw_cr = FALSE;
                        } else {
                            xlated[k++] = c;
                            saw_cr = FALSE;
                        }
                    }
                    if (k > 0)
                        WriteFile(hInW, xlated, k, &nwritten, NULL);
                }
            }
        }
        /* EOF the child's stdin in case it's still in a blocking read,
         * then drain remaining stdout. */
        CloseHandle(hInW);
        hInW = INVALID_HANDLE_VALUE;

        if (hDrain) {
            WaitForSingleObject(hDrain, 3000);
            CloseHandle(hDrain);
        }
    }

    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    CloseHandle(hOutR);
    if (hInW != INVALID_HANDLE_VALUE)
        CloseHandle(hInW);
}

/* Handle shell builtins. Returns TRUE if handled. */
static BOOL handle_builtin(const char *line)
{
    if (_strnicmp(line, "echo ", 5) == 0) {
        tx_write(line + 5);
        tx_write("\r\n");
        return TRUE;
    }
    if (_stricmp(line, "echo") == 0) {
        tx_write("\r\n");
        return TRUE;
    }
    if (_strnicmp(line, "cd ", 3) == 0) {
        if (!SetCurrentDirectoryA(line + 3)) {
            char err[256];
            _snprintf(err, sizeof(err), "cd failed (%lu)\r\n", GetLastError());
            tx_write(err);
        }
        return TRUE;
    }
    if (_stricmp(line, "cd") == 0 || _stricmp(line, "pwd") == 0) {
        char cwd[MAX_PATH];
        if (GetCurrentDirectoryA(sizeof(cwd), cwd)) {
            tx_write(cwd);
            tx_write("\r\n");
        }
        return TRUE;
    }
    if (_strnicmp(line, "set ", 4) == 0) {
        char *eq = strchr(line + 4, '=');
        if (eq) {
            *eq = '\0';
            SetEnvironmentVariableA(line + 4, eq + 1);
            *eq = '=';
        }
        return TRUE;
    }
    if (_strnicmp(line, "diag", 4) == 0) {
        const char *host = HELLO_DEFAULT_PROBE_HOST;
        unsigned short port = HELLO_DEFAULT_PROBE_PORT;
        char hostbuf[256];

        if (sscanf(line, "diag %255s %hu", hostbuf, &port) >= 1)
            host = hostbuf;
        run_system_diagnostics(host, port);
        return TRUE;
    }
    if (_strnicmp(line, "tcpconnect ", 11) == 0) {
        char host[256];
        unsigned short port;
        if (sscanf(line + 11, "%255s %hu", host, &port) == 2)
            tcp_probe_connect(host, port, 3000);
        else
            tx_write("usage: tcpconnect host port\r\n");
        return TRUE;
    }
    if (_strnicmp(line, "echoserver", 10) == 0) {
        unsigned short port = gEchoPort;
        sscanf(line, "echoserver %hu", &port);
        start_echo_server(port);
        return TRUE;
    }
    if (_stricmp(line, "stopserver") == 0) {
        stop_echo_server();
        return TRUE;
    }
    {
        /* Accept "luagent [port]", "start luagent [port]", "start /B luagent [port]".
         * We always spawn detached regardless, so "start"/"start /B" are redundant
         * — but users type them out of cmd.exe habit, and routing through cmd.exe
         * previously triggered a consrv console-inheritance failure. */
        const char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (_strnicmp(p, "start", 5) == 0 && (p[5] == ' ' || p[5] == '\t')) {
            p += 5;
            while (*p == ' ' || *p == '\t') p++;
            if (p[0] == '/' && (p[1] == 'b' || p[1] == 'B') &&
                (p[2] == '\0' || p[2] == ' ' || p[2] == '\t')) {
                p += 2;
                while (*p == ' ' || *p == '\t') p++;
            }
        }
        if (_strnicmp(p, "luagent", 7) == 0 &&
            (p[7] == '\0' || p[7] == ' ' || p[7] == '\t')) {
            unsigned short port = HELLO_DEFAULT_LUAGENT_PORT;
            sscanf(p, "luagent %hu", &port);
            start_luagent(port);
            return TRUE;
        }
    }
    return FALSE;
}

static void repl_loop(void)
{
    char line[512];
    tx_write("\r\n=== ReactOS Serial Shell ===\r\n");
    tx_write("Builtins: diag, tcpconnect, echoserver, stopserver, luagent\r\n");
    run_system_diagnostics(HELLO_DEFAULT_PROBE_HOST, HELLO_DEFAULT_PROBE_PORT);
    start_luagent(HELLO_DEFAULT_LUAGENT_PORT);
    start_watch_thread();

    for (;;) {
        tx_write("$ ");
        int n = repl_readline(line, sizeof(line));
        if (InterlockedCompareExchange(&gKeepRunning, 0, 0) == 0)
            break;
        if (n == 0)
            continue;
        if (_stricmp(line, "exit") == 0 || _stricmp(line, "quit") == 0)
            break;
        if (!handle_builtin(line))
            run_cmd(line);
    }
    tx_write("Bye!\r\n");
}

static void service_set_status(DWORD state, DWORD exit_code, DWORD hint)
{
    if (!gSvcHandle)
        return;

    ZeroMemory(&gSvcStatus, sizeof(gSvcStatus));
    gSvcStatus.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    gSvcStatus.dwCurrentState = state;
    gSvcStatus.dwWin32ExitCode = exit_code;
    gSvcStatus.dwWaitHint = hint;
    gSvcStatus.dwControlsAccepted = (state == SERVICE_START_PENDING) ? 0 : SERVICE_ACCEPT_STOP;
    SetServiceStatus(gSvcHandle, &gSvcStatus);
}

static DWORD WINAPI service_ctrl_handler(DWORD ctrl, DWORD evtype, LPVOID evdata, LPVOID ctx)
{
    (void)evtype;
    (void)evdata;
    (void)ctx;

    if (ctrl == SERVICE_CONTROL_STOP)
    {
        service_set_status(SERVICE_STOP_PENDING, NO_ERROR, 3000);
        InterlockedExchange(&gKeepRunning, 0);
        if (hIn != INVALID_HANDLE_VALUE)
        {
            CloseHandle(hIn);
            hIn = INVALID_HANDLE_VALUE;
        }
        if (hOut == hIn)
            hOut = INVALID_HANDLE_VALUE;
        stop_watch_thread();
        stop_echo_server();
        service_set_status(SERVICE_STOPPED, NO_ERROR, 0);
        return NO_ERROR;
    }

    return ERROR_CALL_NOT_IMPLEMENTED;
}

static VOID WINAPI service_main(DWORD argc, LPSTR *argv)
{
    (void)argc;
    (void)argv;

    gSvcHandle = RegisterServiceCtrlHandlerExA(HELLO_SERVICE_NAME, service_ctrl_handler, NULL);
    if (!gSvcHandle)
        return;

    service_set_status(SERVICE_START_PENDING, NO_ERROR, 3000);
    if (!wait_for_com2(HELLO_COM2_WAIT_MS))
    {
        service_set_status(SERVICE_STOPPED, ERROR_OPEN_FAILED, 0);
        return;
    }

    service_set_status(SERVICE_RUNNING, NO_ERROR, 0);
    repl_loop();
    stop_watch_thread();
    stop_echo_server();
    service_set_status(SERVICE_STOPPED, NO_ERROR, 0);
}

/* ---- Transport init ---- */

static BOOL init_com2(void)
{
    HANDLE h = CreateFileA("\\\\.\\COM2",
                           GENERIC_READ | GENERIC_WRITE,
                           0, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return FALSE;

    DCB dcb;
    ZeroMemory(&dcb, sizeof(dcb));
    dcb.DCBlength = sizeof(dcb);
    GetCommState(h, &dcb);
    dcb.BaudRate = CBR_115200;
    dcb.ByteSize = 8;
    dcb.StopBits = ONESTOPBIT;
    dcb.Parity   = NOPARITY;
    dcb.fBinary  = TRUE;
    dcb.fDtrControl = DTR_CONTROL_ENABLE;
    dcb.fRtsControl = RTS_CONTROL_ENABLE;
    SetCommState(h, &dcb);

    COMMTIMEOUTS to;
    ZeroMemory(&to, sizeof(to));
    to.ReadIntervalTimeout        = 100;
    to.ReadTotalTimeoutMultiplier = 0;
    to.ReadTotalTimeoutConstant   = 500;
    SetCommTimeouts(h, &to);

    hIn = hOut = h;
    return TRUE;
}

static BOOL wait_for_com2(DWORD timeout_ms)
{
    DWORD waited = 0;

    while (InterlockedCompareExchange(&gKeepRunning, 0, 0) != 0)
    {
        if (init_com2())
            return TRUE;

        if (waited >= timeout_ms)
            break;

        OutputDebugStringA("serial-shell: waiting for COM2\n");
        Sleep(HELLO_COM2_RETRY_MS);
        waited += HELLO_COM2_RETRY_MS;
    }

    return FALSE;
}

static void init_stdio(void)
{
    hIn  = GetStdHandle(STD_INPUT_HANDLE);
    hOut = GetStdHandle(STD_OUTPUT_HANDLE);
}

/*
 * hello.exe is registered as Userinit, so winlogon expects it to launch the
 * interactive Shell. Spawn it up front so the desktop comes up regardless of
 * whether COM2 is available.
 */
static void launch_winlogon_shell(void)
{
    HKEY hKey;
    char shell[MAX_PATH] = "";
    char expanded[MAX_PATH];
    DWORD type = 0, size = sizeof(shell);
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;

    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE,
                      "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Winlogon",
                      0, KEY_QUERY_VALUE, &hKey) == ERROR_SUCCESS) {
        if (RegQueryValueExA(hKey, "Shell", NULL, &type,
                             (LPBYTE)shell, &size) != ERROR_SUCCESS ||
            (type != REG_SZ && type != REG_EXPAND_SZ)) {
            shell[0] = '\0';
        }
        RegCloseKey(hKey);
    }

    if (!shell[0])
        lstrcpynA(shell, "%SystemRoot%\\explorer.exe", sizeof(shell));

    if (!ExpandEnvironmentStringsA(shell, expanded, sizeof(expanded)))
        lstrcpynA(expanded, shell, sizeof(expanded));

    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_SHOWNORMAL;
    ZeroMemory(&pi, sizeof(pi));

    if (CreateProcessA(NULL, expanded, NULL, NULL, FALSE,
                       NORMAL_PRIORITY_CLASS, NULL, NULL, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    } else {
        char msg[256];
        _snprintf(msg, sizeof(msg),
                  "serial-shell: launch Shell '%s' failed: %lu\n",
                  expanded, GetLastError());
        OutputDebugStringA(msg);
    }
}

int main(int argc, char **argv)
{
    int service_mode = 0;
    InitializeCriticalSection(&gTxLock);
    InterlockedExchange(&gKeepRunning, 1);

    if (argc > 1 && strcmp(argv[1], "--service") == 0)
        service_mode = 1;

    if (service_mode)
    {
        SERVICE_TABLE_ENTRYA table[] = {
            { HELLO_SERVICE_NAME, service_main },
            { NULL, NULL }
        };

        if (!StartServiceCtrlDispatcherA(table))
        {
            DeleteCriticalSection(&gTxLock);
            return 1;
        }

        if (gWinsockReady)
            WSACleanup();
        DeleteCriticalSection(&gTxLock);
        return 0;
    }

    if (argc > 1 && strcmp(argv[1], "--stdio") == 0) {
        init_stdio();
    } else {
        /* userinit (or another launcher) may already have started the
         * shell.  Wait briefly for a shell window to appear; only if none
         * shows up do we launch one ourselves.  Without this, two
         * explorers race and both register systray icons, etc. */
        DWORD waited = 0;
        while (waited < 5000 && GetShellWindow() == NULL) {
            Sleep(100);
            waited += 100;
        }
        if (GetShellWindow() == NULL) {
            OutputDebugStringA("serial-shell: no shell window after 5s, launching one\n");
            launch_winlogon_shell();
        } else {
            OutputDebugStringA("serial-shell: shell window already present, skipping launch\n");
        }
        start_luagent(HELLO_DEFAULT_LUAGENT_PORT);
        if (!wait_for_com2(HELLO_COM2_WAIT_MS)) {
            OutputDebugStringA("serial-shell: Failed to open COM2, exiting (shell and luagent already launched)\n");
            DeleteCriticalSection(&gTxLock);
            return 0;
        }
        OutputDebugStringA("serial-shell: ready on COM2\n");
    }

    repl_loop();

    stop_watch_thread();
    stop_echo_server();
    if (gWinsockReady)
        WSACleanup();
    if (hIn == hOut && hIn != INVALID_HANDLE_VALUE)
        CloseHandle(hIn);
    DeleteCriticalSection(&gTxLock);
    return 0;
}
