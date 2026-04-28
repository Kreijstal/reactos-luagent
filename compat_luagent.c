/*
 * Minimal ReactOS-compatible luagent server.
 *
 * This keeps the luagent wire protocol usable on ReactOS builds whose
 * IPHLPAPI.DLL is too old for the packaged libuv DLL.
 */
#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LUAGENT_MAGIC "RXSH"
#define FRAME_HELLO 1
#define FRAME_ACK 2
#define FRAME_ERROR 3
#define FRAME_OP 10
#define FRAME_OP_RESULT 11
#define FRAME_PING 50
#define FRAME_PONG 51

typedef unsigned char U8;
typedef unsigned int U32;

static void debug_log(const char *text)
{
    OutputDebugStringA(text);
}

static int recv_all(SOCKET s, void *buf, int len)
{
    char *p = (char *)buf;
    int got = 0;
    while (got < len)
    {
        int n = recv(s, p + got, len - got, 0);
        if (n <= 0)
            return -1;
        got += n;
    }
    return 0;
}

static int send_frame(SOCKET s, U8 type, U32 req_id, const char *payload)
{
    U8 hdr[14];
    U32 len = payload ? (U32)strlen(payload) : 0;
    char log[128];

    _snprintf(log, sizeof(log), "compat luagent: send type=%u req=%lu len=%lu\n",
              (unsigned)type, (unsigned long)req_id, (unsigned long)len);
    log[sizeof(log) - 1] = 0;
    debug_log(log);

    memcpy(hdr, LUAGENT_MAGIC, 4);
    hdr[4] = type;
    hdr[5] = 0;
    memcpy(&hdr[6], &req_id, 4);
    memcpy(&hdr[10], &len, 4);
    if (send(s, (const char *)hdr, sizeof(hdr), 0) != sizeof(hdr))
        return -1;
    if (len && send(s, payload, (int)len, 0) != (int)len)
        return -1;
    return 0;
}

static const char *find_kv(const char *payload, const char *key, char *out, size_t out_len)
{
    size_t key_len = strlen(key);
    const char *p = payload;

    if (out_len)
        out[0] = 0;

    while (p && *p)
    {
        const char *eol = strchr(p, '\n');
        size_t line_len = eol ? (size_t)(eol - p) : strlen(p);
        if (line_len > key_len && memcmp(p, key, key_len) == 0 && p[key_len] == '=')
        {
            size_t val_len = line_len - key_len - 1;
            if (val_len >= out_len)
                val_len = out_len - 1;
            memcpy(out, p + key_len + 1, val_len);
            out[val_len] = 0;
            return out;
        }
        p = eol ? eol + 1 : NULL;
    }

    return NULL;
}

static void write_list_result(char *out, size_t out_len, const char *path)
{
    char pattern[MAX_PATH];
    char line[MAX_PATH + 128];
    WIN32_FIND_DATAA data;
    HANDLE find;
    size_t used;

    _snprintf(out, out_len, "status=ok\npath=%s\n", path);
    out[out_len - 1] = 0;
    used = strlen(out);

    _snprintf(pattern, sizeof(pattern), "%s\\*", path);
    pattern[sizeof(pattern) - 1] = 0;
    find = FindFirstFileA(pattern, &data);
    if (find == INVALID_HANDLE_VALUE)
    {
        _snprintf(out, out_len, "status=error\nmessage=FindFirstFile failed %lu\n", GetLastError());
        out[out_len - 1] = 0;
        return;
    }

    do
    {
        DWORD attr = data.dwFileAttributes;
        _snprintf(line, sizeof(line), "%c %s\n",
                  (attr & FILE_ATTRIBUTE_DIRECTORY) ? 'd' : 'f',
                  data.cFileName);
        line[sizeof(line) - 1] = 0;
        if (used + strlen(line) + 1 >= out_len)
            break;
        strcpy(out + used, line);
        used += strlen(line);
    } while (FindNextFileA(find, &data));

    FindClose(find);
}

static unsigned long parse_ulong_default(const char *payload, const char *key, unsigned long fallback)
{
    char value[32];

    if (!find_kv(payload, key, value, sizeof(value)))
        return fallback;

    return strtoul(value, NULL, 0);
}

static DWORD fnv1a_update(DWORD hash, const U8 *data, DWORD length)
{
    DWORD i;

    for (i = 0; i < length; i++)
    {
        hash ^= data[i];
        hash *= 16777619u;
    }

    return hash;
}

static void write_frame_hash_result(char *out, size_t out_len, const char *payload)
{
    int screen_w = GetSystemMetrics(SM_CXSCREEN);
    int screen_h = GetSystemMetrics(SM_CYSCREEN);
    int x = (int)parse_ulong_default(payload, "x", 0);
    int y = (int)parse_ulong_default(payload, "y", 0);
    int w = (int)parse_ulong_default(payload, "w", screen_w > 0 ? (unsigned long)screen_w : 800);
    int h = (int)parse_ulong_default(payload, "h", screen_h > 0 ? (unsigned long)screen_h : 600);
    HDC screen_dc = NULL;
    HDC mem_dc = NULL;
    HBITMAP bitmap = NULL;
    HGDIOBJ old_bitmap = NULL;
    BITMAPINFO bmi;
    U8 *bits = NULL;
    DWORD hash = 2166136261u;
    BOOL ok = FALSE;

    if (screen_w <= 0)
        screen_w = 800;
    if (screen_h <= 0)
        screen_h = 600;

    if (x < 0)
        x = 0;
    if (y < 0)
        y = 0;
    if (w <= 0)
        w = screen_w;
    if (h <= 0)
        h = screen_h;
    if (x >= screen_w)
        x = screen_w - 1;
    if (y >= screen_h)
        y = screen_h - 1;
    if (x + w > screen_w)
        w = screen_w - x;
    if (y + h > screen_h)
        h = screen_h - y;

    debug_log("compat luagent: frame.hash before GetDC\n");
    screen_dc = GetDC(NULL);
    debug_log("compat luagent: frame.hash after GetDC\n");
    if (screen_dc == NULL)
        goto Done;

    debug_log("compat luagent: frame.hash before CreateCompatibleDC\n");
    mem_dc = CreateCompatibleDC(screen_dc);
    debug_log("compat luagent: frame.hash after CreateCompatibleDC\n");
    if (mem_dc == NULL)
        goto Done;

    ZeroMemory(&bmi, sizeof(bmi));
    bmi.bmiHeader.biSize = sizeof(bmi.bmiHeader);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    debug_log("compat luagent: frame.hash before CreateDIBSection\n");
    bitmap = CreateDIBSection(screen_dc, &bmi, DIB_RGB_COLORS, (void **)&bits, NULL, 0);
    debug_log("compat luagent: frame.hash after CreateDIBSection\n");
    if (bitmap == NULL || bits == NULL)
        goto Done;

    debug_log("compat luagent: frame.hash before SelectObject\n");
    old_bitmap = SelectObject(mem_dc, bitmap);
    debug_log("compat luagent: frame.hash after SelectObject\n");
    if (old_bitmap == NULL)
        goto Done;

    debug_log("compat luagent: frame.hash before BitBlt\n");
    if (!BitBlt(mem_dc, 0, 0, w, h, screen_dc, x, y, SRCCOPY))
        goto Done;
    debug_log("compat luagent: frame.hash after BitBlt\n");

    hash = fnv1a_update(hash, bits, (DWORD)(w * h * 4));
    ok = TRUE;

Done:
    if (old_bitmap != NULL && mem_dc != NULL)
        SelectObject(mem_dc, old_bitmap);
    if (bitmap != NULL)
        DeleteObject(bitmap);
    if (mem_dc != NULL)
        DeleteDC(mem_dc);
    if (screen_dc != NULL)
        ReleaseDC(NULL, screen_dc);

    if (ok)
    {
        _snprintf(out, out_len,
                  "status=ok\nx=%d\ny=%d\nw=%d\nh=%d\nscreen_w=%d\nscreen_h=%d\nhash=0x%08lx\ntick_ms=%lu\n",
                  x,
                  y,
                  w,
                  h,
                  screen_w,
                  screen_h,
                  (unsigned long)hash,
                  GetTickCount());
    }
    else
    {
        _snprintf(out, out_len,
                  "status=error\nmessage=frame hash failed\nlast_error=%lu\ntick_ms=%lu\n",
                  GetLastError(),
                  GetTickCount());
    }
    out[out_len - 1] = 0;
}

static void write_frame_pulse_result(char *out, size_t out_len, const char *payload)
{
    int screen_w = GetSystemMetrics(SM_CXSCREEN);
    int screen_h = GetSystemMetrics(SM_CYSCREEN);
    int x = (int)parse_ulong_default(payload, "x", 760);
    int y = (int)parse_ulong_default(payload, "y", 560);
    int w = (int)parse_ulong_default(payload, "w", 24);
    int h = (int)parse_ulong_default(payload, "h", 24);
    HDC screen_dc;
    BOOL ok;

    if (screen_w <= 0)
        screen_w = 800;
    if (screen_h <= 0)
        screen_h = 600;

    if (x < 0)
        x = 0;
    if (y < 0)
        y = 0;
    if (w <= 0)
        w = 24;
    if (h <= 0)
        h = 24;
    if (x >= screen_w)
        x = screen_w - 1;
    if (y >= screen_h)
        y = screen_h - 1;
    if (x + w > screen_w)
        w = screen_w - x;
    if (y + h > screen_h)
        h = screen_h - y;

    debug_log("compat luagent: frame.pulse before GetDC\n");
    screen_dc = GetDC(NULL);
    debug_log("compat luagent: frame.pulse after GetDC\n");
    if (screen_dc == NULL)
    {
        _snprintf(out, out_len,
                  "status=error\nmessage=GetDC failed\nlast_error=%lu\ntick_ms=%lu\n",
                  GetLastError(),
                  GetTickCount());
        out[out_len - 1] = 0;
        return;
    }

    debug_log("compat luagent: frame.pulse before PatBlt\n");
    ok = PatBlt(screen_dc, x, y, w, h, DSTINVERT);
    debug_log("compat luagent: frame.pulse after PatBlt\n");
    ReleaseDC(NULL, screen_dc);

    if (ok)
    {
        _snprintf(out, out_len,
                  "status=ok\nx=%d\ny=%d\nw=%d\nh=%d\nscreen_w=%d\nscreen_h=%d\ntick_ms=%lu\n",
                  x,
                  y,
                  w,
                  h,
                  screen_w,
                  screen_h,
                  GetTickCount());
    }
    else
    {
        _snprintf(out, out_len,
                  "status=error\nmessage=PatBlt failed\nlast_error=%lu\ntick_ms=%lu\n",
                  GetLastError(),
                  GetTickCount());
    }
    out[out_len - 1] = 0;
}

static void handle_op(SOCKET s, U32 req_id, const char *payload)
{
    char name[64];
    char path[MAX_PATH];
    char result[16384];

    if (!find_kv(payload, "name", name, sizeof(name)))
    {
        send_frame(s, FRAME_ERROR, req_id, "code=bad_request\nmessage=missing name\n");
        return;
    }

    if (strcmp(name, "debug.stats") == 0)
    {
        DWORD tick = GetTickCount();
        _snprintf(result, sizeof(result),
                  "status=ok\ncompat=1\ntick_ms=%lu\npid=%lu\n",
                  tick,
                  GetCurrentProcessId());
        result[sizeof(result) - 1] = 0;
        send_frame(s, FRAME_OP_RESULT, req_id, result);
        return;
    }

    if (strcmp(name, "list") == 0)
    {
        if (!find_kv(payload, "path", path, sizeof(path)))
            strcpy(path, ".");
        write_list_result(result, sizeof(result), path);
        send_frame(s, FRAME_OP_RESULT, req_id, result);
        return;
    }

    if (strcmp(name, "frame.hash") == 0)
    {
        write_frame_hash_result(result, sizeof(result), payload);
        send_frame(s, FRAME_OP_RESULT, req_id, result);
        return;
    }

    if (strcmp(name, "frame.pulse") == 0)
    {
        write_frame_pulse_result(result, sizeof(result), payload);
        send_frame(s, FRAME_OP_RESULT, req_id, result);
        return;
    }

    send_frame(s, FRAME_ERROR, req_id, "code=unknown_op\nmessage=unsupported compat op\n");
}

static DWORD WINAPI client_thread(LPVOID param)
{
    SOCKET s = (SOCKET)(ULONG_PTR)param;
    DWORD timeout = 3000;

    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&timeout, sizeof(timeout));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&timeout, sizeof(timeout));

    {
        U8 hdr[14];
        U8 type;
        U32 req_id;
        U32 len;
        char *payload = NULL;

        if (recv_all(s, hdr, sizeof(hdr)) != 0)
            goto Done;
        if (memcmp(hdr, LUAGENT_MAGIC, 4) != 0)
            goto Done;

        type = hdr[4];
        memcpy(&req_id, &hdr[6], 4);
        memcpy(&len, &hdr[10], 4);
        {
            char log[128];
            _snprintf(log, sizeof(log), "compat luagent: recv type=%u req=%lu len=%lu\n",
                      (unsigned)type, (unsigned long)req_id, (unsigned long)len);
            log[sizeof(log) - 1] = 0;
            debug_log(log);
        }
        if (len > 65536)
            goto Done;

        payload = (char *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, len + 1);
        if (!payload)
            goto Done;
        if (len && recv_all(s, payload, (int)len) != 0)
        {
            HeapFree(GetProcessHeap(), 0, payload);
            goto Done;
        }

        if (type == FRAME_HELLO)
            send_frame(s, FRAME_ACK, req_id, "status=ok\nmessage=hello\ncompat=1\n");
        else if (type == FRAME_PING)
            send_frame(s, FRAME_PONG, req_id, "status=ok\n");
        else if (type == FRAME_OP)
            handle_op(s, req_id, payload);
        else
            send_frame(s, FRAME_ERROR, req_id, "code=bad_type\nmessage=unsupported frame type\n");

        HeapFree(GetProcessHeap(), 0, payload);
    }
Done:
    closesocket(s);
    return 0;
}

int main(int argc, char **argv)
{
    WSADATA wsa;
    SOCKET ls;
    struct sockaddr_in addr;
    int port = 7000;

    if (argc > 1)
        port = atoi(argv[1]);
    if (port <= 0)
        port = 7000;

    debug_log("compat luagent: starting\n");
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
        return 1;

    ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET)
        return 1;

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((u_short)port);

    if (bind(ls, (struct sockaddr *)&addr, sizeof(addr)) != 0)
        return 1;
    if (listen(ls, 8) != 0)
        return 1;

    debug_log("compat luagent: listening\n");
    for (;;)
    {
        SOCKET cs = accept(ls, NULL, NULL);
        HANDLE thread;
        if (cs == INVALID_SOCKET)
            break;
        thread = CreateThread(NULL, 0, client_thread, (LPVOID)(ULONG_PTR)cs, 0, NULL);
        if (thread)
            CloseHandle(thread);
        else
            closesocket(cs);
    }

    closesocket(ls);
    WSACleanup();
    return 0;
}
