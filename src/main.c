#include "server.h"

#include <winsock2.h>
#include <windows.h>
#include <iphlpapi.h>
#include <ws2tcpip.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int choose_bind_host(char *host, size_t host_size)
{
    IP_ADAPTER_ADDRESSES *addrs = NULL;
    IP_ADAPTER_ADDRESSES *addr;
    ULONG size = 0;
    ULONG flags = GAA_FLAG_SKIP_ANYCAST |
                  GAA_FLAG_SKIP_MULTICAST |
                  GAA_FLAG_SKIP_DNS_SERVER;
    DWORD rc;

    if (host == NULL || host_size == 0) {
        return -1;
    }

    rc = GetAdaptersAddresses(AF_INET, flags, NULL, NULL, &size);
    if (rc != ERROR_BUFFER_OVERFLOW || size == 0) {
        return -1;
    }

    addrs = (IP_ADAPTER_ADDRESSES *) malloc(size);
    if (addrs == NULL) {
        return -1;
    }

    rc = GetAdaptersAddresses(AF_INET, flags, NULL, addrs, &size);
    if (rc != NO_ERROR) {
        free(addrs);
        return -1;
    }

    for (addr = addrs; addr != NULL; addr = addr->Next) {
        IP_ADAPTER_UNICAST_ADDRESS *ua;

        if (addr->OperStatus != IfOperStatusUp) {
            continue;
        }

        for (ua = addr->FirstUnicastAddress; ua != NULL; ua = ua->Next) {
            const struct sockaddr_in *sin;
            DWORD out_size = (DWORD) host_size;

            if (ua->Address.lpSockaddr == NULL ||
                ua->Address.lpSockaddr->sa_family != AF_INET) {
                continue;
            }

            sin = (const struct sockaddr_in *) ua->Address.lpSockaddr;
            if (sin->sin_addr.S_un.S_addr == htonl(INADDR_LOOPBACK) ||
                sin->sin_addr.S_un.S_addr == htonl(INADDR_ANY)) {
                continue;
            }

            if (WSAAddressToStringA((LPSOCKADDR) sin, sizeof(*sin), NULL,
                                    host, &out_size) == 0) {
                free(addrs);
                return 0;
            }
        }
    }

    free(addrs);
    return -1;
}

#ifdef _WIN32
/* Writes a line to luagent.log alongside the running exe, so we can tell from
 * the host whether luagent reached main() at all — even when spawned detached
 * with no stdio. Path is resolved from GetModuleFileName so nothing is
 * hardcoded to a specific volume. Always also emits via OutputDebugStringA.
 * Best-effort: silent on any failure. */
static void early_log(const char *msg)
{
    OutputDebugStringA(msg);

    char path[MAX_PATH];
    DWORD n = GetModuleFileNameA(NULL, path, sizeof(path));
    if (n == 0 || n >= sizeof(path)) return;

    char *slash = strrchr(path, '\\');
    if (slash == NULL) slash = strrchr(path, '/');
    if (slash == NULL) return;
    size_t dir_len = (size_t) (slash - path) + 1;
    if (dir_len + sizeof("luagent.log") > sizeof(path)) return;
    memcpy(path + dir_len, "luagent.log", sizeof("luagent.log"));

    HANDLE h = CreateFileA(path, FILE_APPEND_DATA,
                           FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    SetFilePointer(h, 0, NULL, FILE_END);
    DWORD wrote = 0;
    WriteFile(h, msg, (DWORD) strlen(msg), &wrote, NULL);
    CloseHandle(h);
}
#else
static void early_log(const char *msg) { fputs(msg, stderr); }
#endif

int main(int argc, char **argv)
{
    int port = 7000;
    char bind_host[64];
    char logbuf[256];
    int rc;

    early_log("luagent: entering main\n");

    if (argc > 1) {
        port = atoi(argv[1]);
        if (port <= 0) {
            fprintf(stderr, "invalid port: %s\n", argv[1]);
            return 1;
        }
    }

    _snprintf(logbuf, sizeof(logbuf), "luagent: server_run 0.0.0.0:%d\n", port);
    logbuf[sizeof(logbuf) - 1] = '\0';
    early_log(logbuf);

    rc = server_run("0.0.0.0", port);
    if (rc == 0) {
        return 0;
    }

    _snprintf(logbuf, sizeof(logbuf),
              "luagent: server_run 0.0.0.0 failed rc=%d, trying fallback\n", rc);
    logbuf[sizeof(logbuf) - 1] = '\0';
    early_log(logbuf);

    if (choose_bind_host(bind_host, sizeof(bind_host)) != 0) {
        early_log("luagent: fallback bind failed — no non-loopback IPv4\n");
        return 1;
    }

    _snprintf(logbuf, sizeof(logbuf),
              "luagent: fallback bind host=%s port=%d\n", bind_host, port);
    logbuf[sizeof(logbuf) - 1] = '\0';
    early_log(logbuf);
    rc = server_run(bind_host, port);
    _snprintf(logbuf, sizeof(logbuf), "luagent: exit rc=%d\n", rc);
    logbuf[sizeof(logbuf) - 1] = '\0';
    early_log(logbuf);
    return rc == 0 ? 0 : 1;
}
