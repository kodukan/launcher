// -----------------------------------------------------------------------------
//
// Launcher - 1.3.0
// Copyright (C) 2026
//
// Starts and stops a sequence of programs defined in an INI file.
// Platforms: Windows, Linux and macOS. One source file; the platform layer
// is selected with #ifdef _WIN32 / __APPLE__.
//
// -----------------------------------------------------------------------------
//
// MIT License
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.
//
// -----------------------------------------------------------------------------
//
// Each section (other than [General]) describes one program. Sections are
// launched in the order they appear in the file. Before launching the next
// program, the launcher optionally waits until the previous one reports
// ready (HTTP health endpoint or TCP port), then sleeps an extra delay.
//
// Usage:
//     launcher start [--config file]   Launch the sequence, record state.
//     launcher stop                    Terminate in reverse order.
//     launcher status                  Report recorded programs.
//
// 'start' records every launched program (section, pid, creation time) in
// launcher.state beside the executable. 'stop' and 'status' read that file
// instead of the config, so they keep working even if the config changed.
// A recorded pid is only terminated after its creation time is verified to
// match, so a recycled pid is never touched.
//
// Config file defaults to launcher.ini beside the executable. The file is
// read as UTF-8 (a leading byte order mark is skipped). Binary paths and
// arguments inside the file support full Unicode on Windows; the config,
// state and log file paths themselves use the platform's file APIs.
//
// Build notes:
//   - Windows: the console subsystem and the winsock library are requested
//     via #pragma comment below, so a plain "clang launcher.c -o launcher.exe"
//     build works with no extra flags.
//   - Linux: a plain "clang launcher.c -o launcher" build works with no extra
//     flags either; the platform layer is selected with #ifdef _WIN32.
//   - macOS: same plain build as Linux; the process layer uses libproc,
//     which is part of the system libraries, so nothing extra is needed.
//
// -----------------------------------------------------------------------------

// The MSVC CRT marks fopen/strcpy/sscanf as deprecated in favor of the
// non-portable *_s variants. The project targets standard C99, so the
// deprecation warnings are disabled instead.
#define _CRT_SECURE_NO_WARNINGS

#ifdef _WIN32

#include <winsock2.h> // Must precede windows.h for the winsock declarations.
#include <ws2tcpip.h>
#include <windows.h>
#include <tlhelp32.h> // Process snapshots for the tree termination in 'stop'.

#include <wchar.h>

#define PLATFORM_MAX_PATH MAX_PATH
#define PATH_CHAR         '\\'

#pragma comment(lib, "ws2_32.lib")
#pragma comment(linker, "/SUBSYSTEM:CONSOLE")

#else // POSIX (Linux and macOS)

// -std=c99 hides the POSIX declarations unless a feature test macro is set
// before the first system include.
#define _POSIX_C_SOURCE 200809L

#ifdef __APPLE__
// The macOS SDK additionally hides the BSD extensions (u_char, u_short,
// rusage_info_t, SOCK_MAXADDRLEN, ...) when only _POSIX_C_SOURCE is
// defined; <libproc.h> and the headers it pulls in need them.
// _DARWIN_C_SOURCE restores full visibility. Like the macro above, it must
// precede the first system include.
#define _DARWIN_C_SOURCE 1
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netdb.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifdef __APPLE__
#include <libproc.h>       // Process discovery: proc_listpids, proc_pidinfo.
#include <mach-o/dyld.h>   // _NSGetExecutablePath: the executable's own path.
#include <sys/syslimits.h> // PATH_MAX is defined here on macOS.
#endif

// Not every platform's <limits.h> defines PATH_MAX.
#ifndef PATH_MAX
#define PATH_MAX 1024
#endif

#define PLATFORM_MAX_PATH PATH_MAX
#define PATH_CHAR         '/'

#endif

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BUFFER_IMPLEMENTATION
#define CONFIG_IMPLEMENTATION
#include "config.h"

#define LAUNCHER_VERSION "1.3.0"

#define DEFAULT_CONFIG_FILE_NAME "launcher.ini"
#define STATE_FILE_NAME          "launcher.state"
#define LOG_FILE_NAME            "launcher.log"

#define READY_POLL_INTERVAL_MS   250
#define PROBE_ATTEMPT_TIMEOUT_MS 1000
#define DEFAULT_READY_TIMEOUT_MS 30000
#define STOP_GRACE_PERIOD_MS     2000 // Grace between SIGTERM and SIGKILL in 'stop'.

#define MAX_HOST_SIZE            256
#define MAX_URL_PATH_SIZE        512
#define MAX_LOG_MESSAGE_SIZE     1024
#define MAX_HTTP_RESPONSE_SIZE   65536 // Read limit for the ready_contains body search.
#define INITIAL_PROGRAM_CAPACITY 8
#define INITIAL_SECTION_CAPACITY 8
#define MAX_STATE_SECTION_SIZE   256
#define INITIAL_STATE_CAPACITY   8

typedef struct ready_spec_t {
    bool is_http;
    char host[MAX_HOST_SIZE];
    uint16_t port;
    char path[MAX_URL_PATH_SIZE]; // Empty means "/".
} ready_spec_t;

typedef struct program_t {
    const char* section;
    const char* binary;
    const char* args;
    bool console;               // Child gets its own console window, or none.
    const char* working_dir;    // Child working directory, NULL when absent.
    const char* ready;          // Raw ready value from the config, NULL when absent.
    const char* ready_contains; // Text the HTTP response body must contain, NULL when absent.
    ready_spec_t ready_spec;
    int32_t ready_timeout_ms;
    int32_t delay_ms;
} program_t;

typedef struct program_list_t {
    program_t* items;
    size_t count;
    size_t capacity;
} program_list_t;

typedef struct section_list_t {
    const char** names; // Pointers into the config arena.
    size_t count;
    size_t capacity;
} section_list_t;

typedef struct state_entry_t {
    char section[MAX_STATE_SECTION_SIZE + 1];
    uint32_t pid;
    // Process creation stamp, recorded by 'start' and re-verified by 'stop'
    // and 'status': FILETIME packed into 64 bits on Windows, the /proc
    // start-time field (clock ticks since boot) on Linux.
    uint64_t creation_time;
} state_entry_t;

typedef struct state_entry_list_t {
    state_entry_t* items;
    size_t count;
    size_t capacity;
} state_entry_list_t;

typedef enum ready_result_t {
    READY_RESULT_READY = 0,
    READY_RESULT_TIMEOUT,
    READY_RESULT_PROCESS_EXITED,
    READY_RESULT_ERROR,
} ready_result_t;

static bool g_logging_enabled = true;
static FILE* g_log_file = NULL;

static bool text_equal_ignore_case(const char* left, const char* right)
{
    while ((*left != '\0') && (*right != '\0'))
    {
        char a = *left;
        char b = *right;
        if ((a >= 'A') && (a <= 'Z')) a = (char)(a + ('a' - 'A'));
        if ((b >= 'A') && (b <= 'Z')) b = (char)(b + ('a' - 'A'));
        if (a != b) return false;
        ++left;
        ++right;
    }
    return (*left == '\0') && (*right == '\0');
}

static bool text_starts_with_ignore_case(const char* text, const char* prefix)
{
    while (*prefix != '\0')
    {
        char a = *text;
        char b = *prefix;
        if ((a >= 'A') && (a <= 'Z')) a = (char)(a + ('a' - 'A'));
        if ((b >= 'A') && (b <= 'Z')) b = (char)(b + ('a' - 'A'));
        if (a != b) return false;
        ++text;
        ++prefix;
    }
    return true;
}

static bool text_ends_with_ignore_case(const char* text, const char* suffix)
{
    size_t text_len = strlen(text);
    size_t suffix_len = strlen(suffix);
    if (suffix_len > text_len) return false;
    return text_equal_ignore_case(text + (text_len - suffix_len), suffix);
}

static bool text_contains(const char* text, size_t text_size, const char* needle)
{
    size_t needle_size = strlen(needle);
    if ((needle_size == 0) || (needle_size > text_size)) return false;

    for (size_t i = 0; ((i + needle_size) <= text_size); ++i)
    {
        if (memcmp(text + i, needle, needle_size) == 0) return true;
    }
    return false;
}

static void log_open(const char* file_path)
{
    g_log_file = fopen(file_path, "a");
    if (g_log_file == NULL) fprintf(stderr, "Warning: cannot open log file '%s'.\n", file_path);
}

static void log_close(void)
{
    if (g_log_file != NULL)
    {
        fclose(g_log_file);
        g_log_file = NULL;
    }
}

// Local wall-clock stamp with millisecond resolution, as used by log_line.
static void local_time_stamp(char* out, size_t out_capacity)
{
#ifdef _WIN32
    SYSTEMTIME time = { 0 };
    GetLocalTime(&time);
    snprintf(out, out_capacity, "%04u-%02u-%02u %02u:%02u:%02u.%03u", (unsigned)time.wYear, (unsigned)time.wMonth,
             (unsigned)time.wDay, (unsigned)time.wHour, (unsigned)time.wMinute, (unsigned)time.wSecond,
             (unsigned)time.wMilliseconds);
#else
    struct timespec now = { 0 };
    clock_gettime(CLOCK_REALTIME, &now);

    struct tm local_time = { 0 };
    localtime_r(&now.tv_sec, &local_time);

    snprintf(out, out_capacity, "%04d-%02d-%02d %02d:%02d:%02d.%03u", (local_time.tm_year + 1900),
             (local_time.tm_mon + 1), (local_time.tm_mday), (local_time.tm_hour), (local_time.tm_min),
             (local_time.tm_sec), (unsigned)(now.tv_nsec / 1000000));
#endif
}

static void log_line(const char* fmt, ...)
{
    if (g_logging_enabled == false) return;

    char stamp[48] = { 0 };
    local_time_stamp(stamp, sizeof(stamp));

    char prefix[64] = { 0 };
    sprintf(prefix, "[%s] ", stamp);

    char message[MAX_LOG_MESSAGE_SIZE] = { 0 };
    va_list args;
    va_start(args, fmt);
    vsnprintf(message, sizeof(message), fmt, args);
    va_end(args);

    fputs(prefix, stdout);
    fputs(message, stdout);
    fputc('\n', stdout);
    fflush(stdout);

    if (g_log_file != NULL)
    {
        fputs(prefix, g_log_file);
        fputs(message, g_log_file);
        fputc('\n', g_log_file);
        fflush(g_log_file);
    }
}

// Fatal problems: always visible on stderr, and additionally journaled as a
// timestamped ERROR line when logging is enabled.
static void error_line(const char* fmt, ...)
{
    char message[MAX_LOG_MESSAGE_SIZE] = { 0 };
    va_list args;
    va_start(args, fmt);
    vsnprintf(message, sizeof(message), fmt, args);
    va_end(args);

    fprintf(stderr, "Error: %s\n", message);
    if (g_logging_enabled != false) log_line("ERROR: %s", message);
}

// Command output for 'stop' and 'status': always visible on stdout,
// independent of the logging setting (those commands do not read the config).
static void report(const char* fmt, ...)
{
    char message[MAX_LOG_MESSAGE_SIZE] = { 0 };
    va_list args;
    va_start(args, fmt);
    vsnprintf(message, sizeof(message), fmt, args);
    va_end(args);

    fputs(message, stdout);
    fputc('\n', stdout);
    fflush(stdout);
}

static bool get_exe_directory(char* out_path, size_t out_capacity)
{
    char path[PLATFORM_MAX_PATH] = { 0 };

#ifdef _WIN32
    DWORD length = GetModuleFileNameA(NULL, path, (DWORD)sizeof(path));
    if ((length == 0) || (length >= sizeof(path))) return false;

    char* slash = strrchr(path, '\\');
    if (slash == NULL) slash = strrchr(path, '/');
    if (slash == NULL) return false;
    *slash = '\0';
#elif defined(__APPLE__)
    // macOS has no /proc; dyld knows the executable's own path.
    uint32_t path_size = (uint32_t)sizeof(path);
    if (_NSGetExecutablePath(path, &path_size) != 0) return false;

    char* slash = strrchr(path, '/');
    if (slash == NULL) return false;
    *slash = '\0';
#else
    ssize_t length = readlink("/proc/self/exe", path, sizeof(path) - 1);
    if (length <= 0) return false;
    path[length] = '\0';

    char* slash = strrchr(path, '/');
    if (slash == NULL) return false;
    *slash = '\0';
#endif

    if (strlen(path) >= out_capacity) return false;
    memcpy(out_path, path, strlen(path) + 1);
    return true;
}

static bool build_path(const char* directory, const char* file_name, char* out_path, size_t out_capacity)
{
    size_t directory_len = strlen(directory);
    size_t file_name_len = strlen(file_name);
    if (((directory_len + 1) + file_name_len + 1) > out_capacity) return false;

    memcpy(out_path, directory, directory_len);
    out_path[directory_len] = PATH_CHAR;
    memcpy(out_path + directory_len + 1, file_name, file_name_len);
    out_path[directory_len + 1 + file_name_len] = '\0';
    return true;
}

// True when the path exists as a regular file (not a directory).
static bool platform_file_exists(const char* path)
{
#ifdef _WIN32
    DWORD attributes = GetFileAttributesA(path);
    return ((attributes != INVALID_FILE_ATTRIBUTES) && ((attributes & FILE_ATTRIBUTE_DIRECTORY) == 0));
#else
    struct stat info = { 0 };
    return ((stat(path, &info) == 0) && (S_ISREG(info.st_mode) != false));
#endif
}

static void platform_file_delete(const char* path)
{
#ifdef _WIN32
    DeleteFileA(path);
#else
    remove(path);
#endif
}

static bool parse_uint16(const char* text, size_t text_size, uint16_t* out_value)
{
    if ((text_size == 0) || (text_size > 5)) return false;

    uint32_t value = 0;
    for (size_t i = 0; i < text_size; ++i)
    {
        char c = text[i];
        if ((c < '0') || (c > '9')) return false;
        value = (value * 10) + (uint32_t)(c - '0');
    }
    if (value == 0) return false;
    if (value > UINT16_MAX) return false;

    *out_value = (uint16_t)value;
    return true;
}

static bool parse_ready_spec(const char* text, ready_spec_t* out_spec)
{
    memset(out_spec, 0, sizeof(*out_spec));

    const char* rest = text;
    if (text_starts_with_ignore_case(text, "http://") != false)
    {
        out_spec->is_http = true;
        rest += strlen("http://");
        if (*rest == '\0') return false;
    }

    // Split off the path component, if any.
    const char* path_start = strchr(rest, '/');
    const char* hostport_end = (path_start != NULL) ? path_start : (rest + strlen(rest));

    // Split host and port at the last colon. IPv6 literals are not supported.
    const char* colon = NULL;
    for (const char* ptr = rest; ptr < hostport_end; ++ptr)
    {
        if (*ptr == ':') colon = ptr;
    }

    size_t host_size = 0;
    if (colon != NULL)
    {
        host_size = (size_t)(colon - rest);
        uint16_t port = 0;
        if (parse_uint16(colon + 1, (size_t)(hostport_end - colon - 1), &port) == false) return false;
        out_spec->port = port;
    }
    else
    {
        // No colon: either a bare port shorthand or a host with the default port.
        uint16_t port = 0;
        if (parse_uint16(rest, (size_t)(hostport_end - rest), &port) != false)
        {
            out_spec->port = port;
            host_size = 0;
        }
        else
        {
            host_size = (size_t)(hostport_end - rest);
            out_spec->port = (out_spec->is_http != false) ? 80 : 0;
        }
    }

    if (host_size == 0)
    {
        strcpy(out_spec->host, "127.0.0.1");
    }
    else
    {
        if (host_size >= sizeof(out_spec->host)) return false;
        memcpy(out_spec->host, rest, host_size);
        out_spec->host[host_size] = '\0';
    }

    if ((out_spec->port == 0) && (out_spec->is_http == false)) return false;

    if (path_start != NULL)
    {
        size_t path_size = strlen(path_start);
        if (path_size >= sizeof(out_spec->path)) return false;
        memcpy(out_spec->path, path_start, path_size);
        out_spec->path[path_size] = '\0';
    }

    return true;
}

// -----------------------------------------------------------------------------
// Socket layer: the ready probes speak plain TCP/HTTP, so the probe code is
// shared; only these small hooks differ between winsock and POSIX.
// -----------------------------------------------------------------------------

#ifdef _WIN32

typedef SOCKET platform_socket_t;
#define PLATFORM_INVALID_SOCKET INVALID_SOCKET

static bool platform_socket_set_non_blocking(platform_socket_t socket_handle, bool enable)
{
    u_long mode = (enable != false) ? 1 : 0;
    return (ioctlsocket(socket_handle, FIONBIO, &mode) == 0);
}

static bool platform_socket_set_timeout(platform_socket_t socket_handle, int32_t timeout_ms)
{
    DWORD timeout = (DWORD)timeout_ms;
    if ((setsockopt(socket_handle, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeout, sizeof(timeout)) != 0) ||
        (setsockopt(socket_handle, SOL_SOCKET, SO_SNDTIMEO, (const char*)&timeout, sizeof(timeout)) != 0))
        return false;
    return true;
}

static void platform_socket_close(platform_socket_t socket_handle)
{
    closesocket(socket_handle);
}

// True right after a non-blocking connect that did not complete yet: the
// normal in-progress case, not a real error.
static bool platform_socket_connect_pending(void)
{
    return (WSAGetLastError() == WSAEWOULDBLOCK);
}

// Waits for a pending non-blocking connect to settle; true when it completed
// without error.
static bool platform_socket_connect_wait(platform_socket_t socket_handle, int32_t timeout_ms)
{
    fd_set write_set;
    FD_ZERO(&write_set);
    FD_SET(socket_handle, &write_set);

    struct timeval timeout = { 0 };
    timeout.tv_sec = timeout_ms / 1000;
    timeout.tv_usec = (timeout_ms % 1000) * 1000;

    int selected = select(0, NULL, &write_set, NULL, &timeout);
    if ((selected == SOCKET_ERROR) && (WSAGetLastError() != WSAEINTR)) selected = 0;
    if (selected <= 0) return false;

    int socket_error = 0;
    int error_size = sizeof(socket_error);
    if ((getsockopt(socket_handle, SOL_SOCKET, SO_ERROR, (char*)&socket_error, &error_size) != 0) ||
        (socket_error != 0))
        return false;
    return true;
}

static bool platform_socket_send(platform_socket_t socket_handle, const char* data, size_t size)
{
    return (send(socket_handle, data, (int)size, 0) != SOCKET_ERROR);
}

static int platform_socket_recv(platform_socket_t socket_handle, char* buffer, size_t size)
{
    return recv(socket_handle, buffer, (int)size, 0);
}

#else // POSIX

typedef int platform_socket_t;
#define PLATFORM_INVALID_SOCKET (-1)

static bool platform_socket_set_non_blocking(platform_socket_t socket_handle, bool enable)
{
    int flags = fcntl(socket_handle, F_GETFL, 0);
    if (flags == -1) return false;

    if (enable != false)
        flags |= O_NONBLOCK;
    else
        flags &= ~O_NONBLOCK;

    return (fcntl(socket_handle, F_SETFL, flags) == 0);
}

static bool platform_socket_set_timeout(platform_socket_t socket_handle, int32_t timeout_ms)
{
    struct timeval timeout = { 0 };
    timeout.tv_sec = timeout_ms / 1000;
    timeout.tv_usec = (timeout_ms % 1000) * 1000;

    if ((setsockopt(socket_handle, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0) ||
        (setsockopt(socket_handle, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) != 0))
        return false;
    return true;
}

static void platform_socket_close(platform_socket_t socket_handle)
{
    close(socket_handle);
}

static bool platform_socket_connect_pending(void)
{
    return (errno == EINPROGRESS);
}

static bool platform_socket_connect_wait(platform_socket_t socket_handle, int32_t timeout_ms)
{
    fd_set write_set;
    FD_ZERO(&write_set);
    FD_SET(socket_handle, &write_set);

    struct timeval timeout = { 0 };
    timeout.tv_sec = timeout_ms / 1000;
    timeout.tv_usec = (timeout_ms % 1000) * 1000;

    int selected = select(socket_handle + 1, NULL, &write_set, NULL, &timeout);
    if ((selected < 0) && (errno != EINTR)) selected = 0;
    if (selected <= 0) return false;

    int socket_error = 0;
    socklen_t error_size = sizeof(socket_error);
    if ((getsockopt(socket_handle, SOL_SOCKET, SO_ERROR, &socket_error, &error_size) != 0) || (socket_error != 0))
        return false;
    return true;
}

static bool platform_socket_send(platform_socket_t socket_handle, const char* data, size_t size)
{
    return (send(socket_handle, data, size, 0) >= 0);
}

static int platform_socket_recv(platform_socket_t socket_handle, char* buffer, size_t size)
{
    return (int)recv(socket_handle, buffer, size, 0);
}

#endif

// Winsock needs explicit startup and cleanup; POSIX sockets only need the
// SIGPIPE rule above.
static bool platform_socket_startup(void)
{
#ifdef _WIN32
    WSADATA wsa_data = { 0 };
    return (WSAStartup(MAKEWORD(2, 2), &wsa_data) == 0);
#else
    // A readiness probe writing to a server that hangs up would otherwise
    // kill the launcher with SIGPIPE; ignored, send() fails with EPIPE
    // instead and the probe treats it as a failed attempt.
    signal(SIGPIPE, SIG_IGN);
    return true;
#endif
}

static void platform_socket_cleanup(void)
{
#ifdef _WIN32
    WSACleanup();
#endif
}

static platform_socket_t ready_connect(const ready_spec_t* spec, int32_t timeout_ms)
{
    struct addrinfo hints = { 0 };
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    char port_text[8] = { 0 };
    sprintf(port_text, "%u", (unsigned)spec->port);

    struct addrinfo* results = NULL;
    if (getaddrinfo(spec->host, port_text, &hints, &results) != 0) return PLATFORM_INVALID_SOCKET;

    platform_socket_t connected = PLATFORM_INVALID_SOCKET;
    for (struct addrinfo* candidate = results; candidate != NULL; candidate = candidate->ai_next)
    {
        platform_socket_t socket_handle = socket(candidate->ai_family, candidate->ai_socktype, candidate->ai_protocol);
        if (socket_handle == PLATFORM_INVALID_SOCKET) continue;

        if (platform_socket_set_non_blocking(socket_handle, true) == false)
        {
            platform_socket_close(socket_handle);
            continue;
        }

        int connect_result = connect(socket_handle, candidate->ai_addr, (socklen_t)candidate->ai_addrlen);
        bool established = (connect_result == 0);

        if ((connect_result != 0) && (platform_socket_connect_pending() != false))
        {
            established = platform_socket_connect_wait(socket_handle, timeout_ms);
        }

        if (established != false)
        {
            connected = socket_handle;
            break;
        }

        platform_socket_close(socket_handle);
    }

    freeaddrinfo(results);
    return connected;
}

static bool ready_probe_http(const ready_spec_t* spec, const char* contains)
{
    platform_socket_t socket_handle = ready_connect(spec, PROBE_ATTEMPT_TIMEOUT_MS);
    if (socket_handle == PLATFORM_INVALID_SOCKET) return false;

    if ((platform_socket_set_non_blocking(socket_handle, false) == false) ||
        (platform_socket_set_timeout(socket_handle, PROBE_ATTEMPT_TIMEOUT_MS) == false))
    {
        platform_socket_close(socket_handle);
        return false;
    }

    const char* path = ((spec->path[0] != '\0') ? spec->path : "/");

    char host_header[MAX_HOST_SIZE + 16] = { 0 };
    if (spec->port == 80)
        sprintf(host_header, "%s", spec->host);
    else
        sprintf(host_header, "%s:%u", spec->host, (unsigned)spec->port);

    char request[1024] = { 0 };
    sprintf(request,
            "GET %s HTTP/1.0\r\n"
            "Host: %s\r\n"
            "User-Agent: launcher\r\n"
            "Connection: close\r\n"
            "\r\n",
            path, host_header);

    if (platform_socket_send(socket_handle, request, strlen(request)) == false)
    {
        platform_socket_close(socket_handle);
        return false;
    }

    // Read the status line one byte at a time; it is all that matters when
    // there is no search text.
    char line[512] = { 0 };
    size_t line_length = 0;
    bool line_complete = false;

    while (line_length < (sizeof(line) - 1))
    {
        char c = '\0';
        int received = platform_socket_recv(socket_handle, &c, 1);
        if (received <= 0) break;
        line[line_length++] = c;
        if ((line_length >= 2) && (line[line_length - 2] == '\r') && (line[line_length - 1] == '\n'))
        {
            line[line_length] = '\0';
            line_complete = true;
            break;
        }
    }

    // With a search text, read the rest of the response (headers and body)
    // as well; the status line alone would not be enough.
    bool has_contains = ((contains != NULL) && (*contains != '\0'));
    char response[MAX_HTTP_RESPONSE_SIZE] = { 0 };
    size_t response_size = 0;

    if ((line_complete != false) && (has_contains != false))
    {
        while (response_size < (sizeof(response) - 1))
        {
            int received =
                platform_socket_recv(socket_handle, response + response_size, (sizeof(response) - 1) - response_size);
            if (received <= 0) break; // Closed, timed out or errored: keep what arrived.
            response_size += (size_t)received;
        }
    }

    platform_socket_close(socket_handle);
    if (line_complete == false) return false;

    // Expected shape: "HTTP/1.x NNN reason". The status code is the first
    // token after the version, not the first token after "HTTP/".
    if (strncmp(line, "HTTP/", 5) != 0) return false;

    const char* after_version = strchr(line + 5, ' ');
    if (after_version == NULL) return false;

    int status = 0;
    if (sscanf(after_version + 1, "%d", &status) != 1) return false;

    if ((status < 200) || (status > 399)) return false;
    if (has_contains == false) return true;

    // The search text must appear in the body: everything after the blank
    // line that ends the headers.
    const char* body = NULL;
    for (size_t i = 0; ((i + 3) < response_size); ++i)
    {
        if ((response[i] == '\r') && (response[i + 1] == '\n') && (response[i + 2] == '\r') && (response[i + 3] == '\n'))
        {
            body = response + i + 4;
            break;
        }
    }
    if (body == NULL) return false;

    return text_contains(body, response_size - (size_t)(body - response), contains);
}

static bool ready_probe_tcp(const ready_spec_t* spec, int32_t timeout_ms)
{
    platform_socket_t socket_handle = ready_connect(spec, timeout_ms);
    if (socket_handle == PLATFORM_INVALID_SOCKET) return false;

    platform_socket_close(socket_handle);
    return true;
}

// -----------------------------------------------------------------------------
// Process layer: handles on Windows, pids on POSIX.
// -----------------------------------------------------------------------------

#ifdef _WIN32

typedef HANDLE process_handle_t;
#define PROCESS_HANDLE_NULL NULL

static uint64_t pack_filetime(const FILETIME* file_time)
{
    return ((uint64_t)file_time->dwHighDateTime << 32) | (uint64_t)file_time->dwLowDateTime;
}

// The state file's creation stamp: the process creation time.
static uint32_t process_get_id(process_handle_t process_handle)
{
    return GetProcessId(process_handle);
}

static bool process_record_creation(process_handle_t process_handle, uint64_t* out_creation)
{
    FILETIME creation = { 0 };
    FILETIME exit_time = { 0 };
    FILETIME kernel_time = { 0 };
    FILETIME user_time = { 0 };
    if (GetProcessTimes(process_handle, &creation, &exit_time, &kernel_time, &user_time) == false) return false;

    *out_creation = pack_filetime(&creation);
    return true;
}

static void process_release(process_handle_t process_handle)
{
    CloseHandle(process_handle);
}

#else

typedef uint32_t process_handle_t; // The child's pid.
#define PROCESS_HANDLE_NULL ((uint32_t)0)

#ifndef __APPLE__

// Reads /proc/<pid>/stat and extracts the fields the launcher needs: the
// state character, the parent pid, and the start time in clock ticks since
// boot. The comment field is parenthesized and may contain spaces and
// parentheses, so field parsing starts after the last ')'.
static bool proc_stat_read(uint32_t pid, char* out_state, uint32_t* out_ppid, uint64_t* out_starttime)
{
    char path[64];
    sprintf(path, "/proc/%lu/stat", (unsigned long)pid);

    FILE* file = fopen(path, "r");
    if (file == NULL) return false;

    char contents[2048] = { 0 };
    size_t read_size = fread(contents, 1, (sizeof(contents) - 1), file);
    fclose(file);
    contents[read_size] = '\0';

    char* comm_end = strrchr(contents, ')');
    if (comm_end == NULL) return false;

    // Fields after the comment: 1 = state, 2 = ppid, 20 = starttime
    // (field 22 of the full /proc/<pid>/stat layout).
    char* ptr = comm_end + 1;
    char state = '\0';
    unsigned long ppid_value = 0;
    unsigned long long starttime_value = 0;
    int field = 0;

    while ((field < 20) && (*ptr != '\0'))
    {
        while ((*ptr != '\0') && (*ptr == ' ')) ++ptr;
        if (*ptr == '\0') break;

        ++field;

        if (field == 1)
        {
            state = *ptr;
            while ((*ptr != '\0') && (*ptr != ' ')) ++ptr;
        }
        else if (field == 2)
        {
            ppid_value = strtoul(ptr, &ptr, 10);
        }
        else if (field == 20)
        {
            starttime_value = strtoull(ptr, &ptr, 10);
        }
        else
        {
            while ((*ptr != '\0') && (*ptr != ' ')) ++ptr;
        }
    }

    if ((state == '\0') || (field < 20)) return false;

    *out_state = state;
    *out_ppid = (uint32_t)ppid_value;
    *out_starttime = starttime_value;
    return true;
}

#endif // __APPLE__

static uint32_t process_get_id(process_handle_t process_handle)
{
    return process_handle; // The handle is the pid.
}

#ifdef __APPLE__

// The state file's creation stamp: the process start time reported by
// libproc, with whole and fractional microseconds packed into one 64-bit
// value. It identifies the process instance, so a recycled pid is detected
// exactly like the Windows creation time does.
static bool process_record_creation(process_handle_t process_handle, uint64_t* out_creation)
{
    struct proc_bsdinfo info = { 0 };
    if (proc_pidinfo((int)process_handle, PROC_PIDTBSDINFO, 0, &info, (int)sizeof(info)) < 0) return false;

    *out_creation = ((uint64_t)info.pbi_start_tvsec * 1000000ULL) + (uint64_t)info.pbi_start_tvusec;
    return true;
}

#else // Linux

// The state file's creation stamp: the /proc start time, in clock ticks
// since boot. It identifies the process instance, so a recycled pid is
// detected exactly like the Windows creation time does.
static bool process_record_creation(process_handle_t process_handle, uint64_t* out_creation)
{
    char state = '\0';
    uint32_t ppid = 0;
    uint64_t starttime = 0;

    if (proc_stat_read(process_handle, &state, &ppid, &starttime) == false) return false;

    *out_creation = starttime;
    return true;
}

#endif // __APPLE__

static void process_release(process_handle_t process_handle)
{
    // The pid needs no release. The child outlives the launcher and is
    // reparented when the launcher exits.
    (void)process_handle;
}

#endif

// Monotonic milliseconds, for timeouts and elapsed-time reporting.
static uint64_t platform_now_ms(void)
{
#ifdef _WIN32
    return GetTickCount64();
#else
    struct timespec now = { 0 };
    clock_gettime(CLOCK_MONOTONIC, &now);
    return ((uint64_t)now.tv_sec * 1000ULL) + ((uint64_t)now.tv_nsec / 1000000ULL);
#endif
}

static void platform_sleep_ms(uint32_t milliseconds)
{
#ifdef _WIN32
    Sleep((DWORD)milliseconds);
#else
    struct timespec delay = { 0 };
    delay.tv_sec = (time_t)(milliseconds / 1000);
    delay.tv_nsec = (long)(milliseconds % 1000) * 1000000L;

    // nanosleep leaves the remaining time in the second argument on EINTR.
    while (nanosleep(&delay, &delay) == -1)
    {
        if (errno != EINTR) break;
    }
#endif
}

// True when the process has exited; exit_code_out receives the exit code
// when the platform can provide one.
static bool process_has_exited(process_handle_t process_handle, unsigned long* out_exit_code)
{
#ifdef _WIN32
    DWORD exit_code = 0;
    if (GetExitCodeProcess(process_handle, &exit_code) == false) return true; // Cannot tell; treat as gone.
    *out_exit_code = (unsigned long)exit_code;
    return (exit_code != STILL_ACTIVE);
#else
    int status = 0;
    pid_t waited = waitpid((pid_t)process_handle, &status, WNOHANG);

    if (waited == 0) return false; // Still running.

    if (waited == (pid_t)process_handle)
    {
        *out_exit_code = (WIFEXITED(status) != false) ? (unsigned long)WEXITSTATUS(status)
                                                      : (128UL + (unsigned long)WTERMSIG(status));
        return true;
    }

    // ECHILD: already reaped or not a child of this process; cannot tell,
    // treat as gone.
    *out_exit_code = 255;
    return true;
#endif
}

static ready_result_t wait_for_ready(const program_t* program, process_handle_t process_handle,
                                     uint64_t* out_elapsed_ms, unsigned long* out_exit_code)
{
    uint64_t start = platform_now_ms();
    uint64_t deadline = start + (uint64_t)program->ready_timeout_ms;

    while (true)
    {
        unsigned long exit_code = 0;
        if (process_has_exited(process_handle, &exit_code) != false)
        {
            *out_elapsed_ms = platform_now_ms() - start;
            *out_exit_code = exit_code;
            return READY_RESULT_PROCESS_EXITED;
        }

        bool ready = false;
        if (program->ready_spec.is_http != false)
            ready = ready_probe_http(&program->ready_spec, program->ready_contains);
        else
            ready = ready_probe_tcp(&program->ready_spec, PROBE_ATTEMPT_TIMEOUT_MS);

        if (ready != false)
        {
            *out_elapsed_ms = platform_now_ms() - start;
            return READY_RESULT_READY;
        }

        uint64_t now = platform_now_ms();
        if (now >= deadline)
        {
            *out_elapsed_ms = now - start;
            return READY_RESULT_TIMEOUT;
        }

        uint64_t remaining = deadline - now;
        uint32_t sleep_ms =
            (remaining < (uint64_t)READY_POLL_INTERVAL_MS) ? (uint32_t)remaining : (uint32_t)READY_POLL_INTERVAL_MS;
        platform_sleep_ms(sleep_ms);
    }
}

#ifdef _WIN32

static wchar_t* utf8_to_wide(const char* utf8)
{
    if (utf8 == NULL) return NULL;

    int size = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, NULL, 0);
    if (size <= 0) return NULL;

    wchar_t* wide = (wchar_t*)malloc((size_t)size * sizeof(wchar_t));
    if (wide == NULL) return NULL;

    if (MultiByteToWideChar(CP_UTF8, 0, utf8, -1, wide, size) <= 0)
    {
        free(wide);
        return NULL;
    }

    return wide;
}

static wchar_t* quote_if_needed(const wchar_t* text)
{
    bool needs_quotes = (wcschr(text, ' ') != NULL);
    size_t length = wcslen(text);

    wchar_t* result = (wchar_t*)malloc((length + 3) * sizeof(wchar_t));
    if (result == NULL) return NULL;

    wchar_t* ptr = result;
    if (needs_quotes != false) *ptr++ = L'"';
    wmemcpy(ptr, text, length);
    ptr += length;
    if (needs_quotes != false) *ptr++ = L'"';
    *ptr = L'\0';

    return result;
}

// .bat and .cmd files are not PE executables; CreateProcessW cannot run them
// directly, so they are wrapped as cmd.exe /d /s /c "<binary> <args>". The /s
// switch makes cmd strip exactly the outer quote pair, preserving the inner
// quoting of the binary path and arguments.
static bool launch_program(const program_t* program, process_handle_t* out_process_handle)
{
    *out_process_handle = PROCESS_HANDLE_NULL;

    bool is_script = (text_ends_with_ignore_case(program->binary, ".bat") != false) ||
                     (text_ends_with_ignore_case(program->binary, ".cmd") != false);
    bool has_args = ((program->args != NULL) && (*program->args != '\0'));

    wchar_t* binary_wide = utf8_to_wide(program->binary);
    if (binary_wide == NULL)
    {
        error_line("cannot convert binary path to Unicode: '%s'", program->binary);
        return false;
    }

    wchar_t* quoted_binary = quote_if_needed(binary_wide);
    if (quoted_binary == NULL)
    {
        error_line("out of memory while launching '%s'", program->section);
        free(binary_wide);
        return false;
    }

    wchar_t* args_wide = NULL;
    if (has_args != false)
    {
        args_wide = utf8_to_wide(program->args);
        if (args_wide == NULL)
        {
            error_line("cannot convert arguments to Unicode for '%s'", program->section);
            free(quoted_binary);
            free(binary_wide);
            return false;
        }
    }

    wchar_t* working_dir_wide = NULL;
    if ((program->working_dir != NULL) && (*program->working_dir != '\0'))
    {
        working_dir_wide = utf8_to_wide(program->working_dir);
        if (working_dir_wide == NULL)
        {
            error_line("cannot convert working_dir to Unicode for '%s'", program->section);
            free(args_wide);
            free(quoted_binary);
            free(binary_wide);
            return false;
        }

        // Check the directory up front so a bad path produces a clear error
        // instead of a generic CreateProcessW failure.
        DWORD attributes = GetFileAttributesW(working_dir_wide);
        if ((attributes == INVALID_FILE_ATTRIBUTES) || ((attributes & FILE_ATTRIBUTE_DIRECTORY) == 0))
        {
            error_line("section '%s': working_dir does not exist or is not a directory: '%s'", program->section,
                       program->working_dir);
            free(working_dir_wide);
            free(args_wide);
            free(quoted_binary);
            free(binary_wide);
            return false;
        }
    }

    // How CreateProcessW resolves the binary:
    //  - lpApplicationName with a bare file name fails in this environment
    //    (observed: error 2 even for cmd.exe), so bare names are carried in
    //    the command line instead, where the standard search (executable
    //    directory, current directory, system directory, PATH) applies.
    //  - Paths containing a separator work fine as lpApplicationName.
    //  - Scripts are wrapped in cmd.exe and resolved through the command
    //    line like bare names.
    // The application name is never written by CreateProcessW, so the binary
    // buffer is safe here. The command line below is always a fresh mutable
    // buffer; CreateProcessW may write into it in place (a read-only string
    // literal faults).
    bool has_separator = (wcschr(binary_wide, L'\\') != NULL) || (wcschr(binary_wide, L'/') != NULL);
    bool use_app_name = (is_script == false) && (has_separator != false);
    const wchar_t* app_name = (use_app_name != false) ? binary_wide : NULL;

    size_t quoted_length = wcslen(quoted_binary);
    size_t args_length = (has_args != false) ? wcslen(args_wide) : 0;

    wchar_t* command_line = NULL;

    if (is_script != false)
    {
        // cmd.exe /d /s /c "<binary> [args]" - cmd strips the outer quote pair.
        static const wchar_t cmd_prefix[] = L"cmd.exe /d /s /c ";
        size_t prefix_length = wcslen(cmd_prefix);
        size_t total = prefix_length + 1 + quoted_length + ((has_args != false) ? (1 + args_length) : 0) + 1 + 1;

        command_line = (wchar_t*)malloc(total * sizeof(wchar_t));
        if (command_line == NULL)
        {
            error_line("out of memory while launching '%s'", program->section);
            free(args_wide);
            free(quoted_binary);
            free(binary_wide);
            return false;
        }

        wchar_t* ptr = command_line;
        wmemcpy(ptr, cmd_prefix, prefix_length);
        ptr += prefix_length;
        *ptr++ = L'"';
        wmemcpy(ptr, quoted_binary, quoted_length);
        ptr += quoted_length;
        if (has_args != false)
        {
            *ptr++ = L' ';
            wmemcpy(ptr, args_wide, args_length);
            ptr += args_length;
        }
        *ptr++ = L'"';
        *ptr = L'\0';
    }
    else
    {
        // Plain executable: the binary path is the first command line token,
        // followed by the arguments verbatim.
        size_t total = quoted_length + ((has_args != false) ? (1 + args_length) : 0) + 1;

        command_line = (wchar_t*)malloc(total * sizeof(wchar_t));
        if (command_line == NULL)
        {
            error_line("out of memory while launching '%s'", program->section);
            free(args_wide);
            free(quoted_binary);
            free(binary_wide);
            return false;
        }

        wchar_t* ptr = command_line;
        wmemcpy(ptr, quoted_binary, quoted_length);
        ptr += quoted_length;
        if (has_args != false)
        {
            *ptr++ = L' ';
            wmemcpy(ptr, args_wide, args_length);
            ptr += args_length;
        }
        *ptr = L'\0';
    }

    STARTUPINFOW startup_info = { 0 };
    startup_info.cb = sizeof(startup_info);
    PROCESS_INFORMATION process_info = { 0 };

    // The launcher itself owns a console now (CONSOLE subsystem), so creation
    // flags of 0 would make children share it and their output would
    // intertwine with the launcher's log lines. console=true children get
    // their own console window instead; console=false children get no
    // console at all.
    DWORD flags = (program->console != false) ? CREATE_NEW_CONSOLE : CREATE_NO_WINDOW;
    bool launched =
        CreateProcessW(app_name, command_line, NULL, NULL, FALSE, flags, NULL, working_dir_wide, &startup_info, &process_info);

    free(command_line);
    free(args_wide);
    free(working_dir_wide);
    free(quoted_binary);
    free(binary_wide);

    if (launched == false)
    {
        error_line("failed to launch '%s' (%s), error %lu", program->section, program->binary, (unsigned long)GetLastError());
        return false;
    }

    CloseHandle(process_info.hThread);
    *out_process_handle = process_info.hProcess;
    return true;
}

#else // POSIX (Linux and macOS)

// Splits an args string into tokens. Tokens are separated by spaces and
// tabs; double quotes group text into one token and are removed. Windows
// hands the args string to the child's CRT, which parses it with its own
// rules; on POSIX the launcher does the splitting itself. The tokens point
// into one allocated copy, returned through out_copy.
static bool tokenize_args(const char* text, char*** out_argv, char** out_copy, size_t* out_count)
{
    *out_argv = NULL;
    *out_copy = NULL;
    *out_count = 0;

    if ((text == NULL) || (*text == '\0')) return true;

    // malloc + memcpy rather than strdup, so the build stays warning-free
    // on every platform.
    size_t text_size = strlen(text) + 1;
    char* copy = (char*)malloc(text_size);
    if (copy == NULL) return false;
    memcpy(copy, text, text_size);

    size_t capacity = 8;
    char** argv = (char**)malloc(capacity * sizeof(char*));
    if (argv == NULL)
    {
        free(copy);
        return false;
    }

    size_t count = 0;
    char* ptr = copy;

    while (*ptr != '\0')
    {
        while ((*ptr == ' ') || (*ptr == '\t')) ++ptr;
        if (*ptr == '\0') break;

        if (count == capacity)
        {
            size_t next_capacity = capacity * 2;
            char** resized = (char**)realloc(argv, next_capacity * sizeof(char*));
            if (resized == NULL)
            {
                free(argv);
                free(copy);
                return false;
            }
            argv = resized;
            capacity = next_capacity;
        }

        argv[count] = ptr;
        ++count;

        // Scan the token to its end, removing double quotes in place.
        bool in_quotes = false;
        char* read = ptr;
        char* write = ptr;
        while (*read != '\0')
        {
            char c = *read;
            if (c == '"')
            {
                in_quotes = !in_quotes;
                ++read;
                continue;
            }
            if (((c == ' ') || (c == '\t')) && (in_quotes == false)) break;
            *write++ = c;
            ++read;
        }
        *write = '\0';
        ptr = read;
    }

    // Room for the NULL terminator execvp expects.
    if (count == capacity)
    {
        char** resized = (char**)realloc(argv, (capacity + 1) * sizeof(char*));
        if (resized == NULL)
        {
            free(argv);
            free(copy);
            return false;
        }
        argv = resized;
    }
    argv[count] = NULL;

    *out_argv = argv;
    *out_copy = copy;
    *out_count = count;
    return true;
}

// The child reports exec failures back through a pipe whose write end is
// closed on exec: EOF means the exec succeeded, data means it failed.
static bool launch_program(const program_t* program, process_handle_t* out_process_handle)
{
    *out_process_handle = PROCESS_HANDLE_NULL;

    // Check the working directory up front so a bad path produces a clear
    // error instead of a failure buried in the child.
    if ((program->working_dir != NULL) && (*program->working_dir != '\0'))
    {
        struct stat dir_info = { 0 };
        if ((stat(program->working_dir, &dir_info) != 0) || (S_ISDIR(dir_info.st_mode) == false))
        {
            error_line("section '%s': working_dir does not exist or is not a directory: '%s'", program->section,
                       program->working_dir);
            return false;
        }
    }

    char* tokens_copy = NULL;
    char** tokens = NULL;
    size_t token_count = 0;
    bool has_args = ((program->args != NULL) && (*program->args != '\0'));

    if ((has_args != false) && (tokenize_args(program->args, &tokens, &tokens_copy, &token_count) == false))
    {
        error_line("out of memory while launching '%s'", program->section);
        return false;
    }

    // argv[0] is the program name, matching what the Windows command line
    // implies; execvp resolves bare names through PATH.
    char** argv = (char**)malloc((token_count + 2) * sizeof(char*));
    if (argv == NULL)
    {
        free(tokens);
        free(tokens_copy);
        error_line("out of memory while launching '%s'", program->section);
        return false;
    }

    argv[0] = (char*)program->binary;
    for (size_t i = 0; i < token_count; ++i) argv[i + 1] = tokens[i];
    argv[token_count + 1] = NULL;

    int error_pipe[2] = { -1, -1 };
    if (pipe(error_pipe) != 0)
    {
        error_line("cannot create the launch error pipe for '%s'", program->section);
        free(argv);
        free(tokens);
        free(tokens_copy);
        return false;
    }

    if (fcntl(error_pipe[1], F_SETFD, FD_CLOEXEC) == -1)
    {
        error_line("cannot mark the launch error pipe close-on-exec for '%s'", program->section);
        close(error_pipe[0]);
        close(error_pipe[1]);
        free(argv);
        free(tokens);
        free(tokens_copy);
        return false;
    }

    pid_t child = fork();
    if (child == -1)
    {
        error_line("failed to fork for '%s': %s", program->section, strerror(errno));
        close(error_pipe[0]);
        close(error_pipe[1]);
        free(argv);
        free(tokens);
        free(tokens_copy);
        return false;
    }

    if (child == 0)
    {
        // Child. The read end is useless here; the write end stays open only
        // long enough to report an exec failure.
        close(error_pipe[0]);

        if ((program->working_dir != NULL) && (*program->working_dir != '\0'))
        {
            if (chdir(program->working_dir) != 0)
            {
                char message[256];
                sprintf(message, "chdir: %s", strerror(errno));
                ssize_t written = write(error_pipe[1], message, strlen(message));
                (void)written;
                _exit(127);
            }
        }

        if (program->console == false)
        {
            // Detached: a new session, so the child outlives the launcher and
            // a closing terminal, and no stdio at all.
            setsid();

            int null_fd = open("/dev/null", O_RDWR);
            if (null_fd != -1)
            {
                dup2(null_fd, STDIN_FILENO);
                dup2(null_fd, STDOUT_FILENO);
                dup2(null_fd, STDERR_FILENO);
                if (null_fd > STDERR_FILENO) close(null_fd);
            }
        }

        execvp(program->binary, argv);

        char message[256];
        sprintf(message, "exec: %s", strerror(errno));
        ssize_t written = write(error_pipe[1], message, strlen(message));
        (void)written;
        _exit(127);
    }

    // Parent. The child has its own copy of the argv arrays, so they can be
    // released right away.
    close(error_pipe[1]);

    char error_message[256] = { 0 };
    ssize_t received = read(error_pipe[0], error_message, sizeof(error_message) - 1);
    close(error_pipe[0]);

    free(argv);
    free(tokens);
    free(tokens_copy);

    if (received > 0)
    {
        error_message[received] = '\0'; // read does not terminate; belt and braces.
        error_line("failed to launch '%s' (%s): %s", program->section, program->binary, error_message);
        return false;
    }

    if (received < 0)
    {
        error_line("failed to launch '%s' (%s): %s", program->section, program->binary, strerror(errno));
        return false;
    }

    // EOF: the child exec'd successfully.
    *out_process_handle = (process_handle_t)child;
    return true;
}

#endif

static bool section_list_add(section_list_t* list, const char* name)
{
    for (size_t i = 0; i < list->count; ++i)
    {
        if (text_equal_ignore_case(list->names[i], name) != false) return true;
    }

    if (list->count == list->capacity)
    {
        size_t new_capacity = (list->capacity == 0) ? INITIAL_SECTION_CAPACITY : (list->capacity * 2);
        const char** names = (const char**)realloc(list->names, new_capacity * sizeof(const char*));
        if (names == NULL) return false;
        list->names = names;
        list->capacity = new_capacity;
    }

    list->names[list->count] = name;
    list->count += 1;
    return true;
}

static void section_list_destroy(section_list_t* list)
{
    free(list->names);
    list->names = NULL;
    list->count = 0;
    list->capacity = 0;
}

static bool key_is_known(const char* section, const char* key)
{
    if (text_equal_ignore_case(section, "General") != false)
    {
        return (text_equal_ignore_case(key, "console") != false) || (text_equal_ignore_case(key, "logging") != false);
    }

    return (text_equal_ignore_case(key, "binary") != false) || (text_equal_ignore_case(key, "args") != false) ||
           (text_equal_ignore_case(key, "console") != false) || (text_equal_ignore_case(key, "working_dir") != false) ||
           (text_equal_ignore_case(key, "ready") != false) || (text_equal_ignore_case(key, "ready_contains") != false) ||
           (text_equal_ignore_case(key, "ready_timeout") != false) || (text_equal_ignore_case(key, "delay") != false);
}

static bool collect_sections(const config_t* config, section_list_t* out_sections)
{
    memset(out_sections, 0, sizeof(*out_sections));

    size_t entry_count = config_entry_count(config);
    for (size_t i = 0; i < entry_count; ++i)
    {
        const char* section = config_entry_section(config, i);
        const char* key = config_entry_key(config, i);

        if (key_is_known(section, key) == false)
        {
            log_line("Warning: ignoring unknown key '%s' in section '%s'", key, section);
            continue;
        }

        if ((*section == '\0') || (text_equal_ignore_case(section, "General") != false)) continue;

        if (section_list_add(out_sections, section) == false)
        {
            log_line("ERROR: out of memory while collecting sections");
            return false;
        }
    }

    return true;
}

static bool read_int32_option(const config_t* config, const char* section, const char* key, int32_t default_value,
                              int32_t min_value, int32_t* out_value)
{
    const char* text = config_get_string(config, section, key);
    if (text == NULL)
    {
        *out_value = default_value;
        return true;
    }

    int32_t value = 0;
    if (config_get_int32(config, section, key, &value) == false)
    {
        log_line("ERROR: section '%s': key '%s' is not a valid integer: '%s'", section, key, text);
        return false;
    }
    if (value < min_value)
    {
        log_line("ERROR: section '%s': key '%s' must be >= %d, got %d", section, key, (int)min_value, (int)value);
        return false;
    }

    *out_value = value;
    return true;
}

static bool collect_programs(const config_t* config, const section_list_t* sections, bool default_console,
                             program_list_t* out_programs)
{
    memset(out_programs, 0, sizeof(*out_programs));

    for (size_t i = 0; i < sections->count; ++i)
    {
        const char* section = sections->names[i];

        const char* binary = config_get_string(config, section, "binary");
        if ((binary == NULL) || (*binary == '\0'))
        {
            log_line("ERROR: section '%s' is missing a non-empty 'binary' key", section);
            return false;
        }

        program_t program = { 0 };
        program.section = section;
        program.binary = binary;
        program.args = config_get_string_or(config, section, "args", "");
        program.working_dir = config_get_string(config, section, "working_dir");

        // [General] console is the default; a section may override it.
        program.console = default_console;
        if (config_get_string(config, section, "console") != NULL)
        {
            bool section_console = false;
            if (config_get_bool(config, section, "console", &section_console) == false)
            {
                log_line("Warning: section '%s': invalid 'console' value, using '%s'", section,
                         (default_console != false) ? "true" : "false");
            }
            else
            {
                program.console = section_console;
            }
        }

        const char* ready = config_get_string(config, section, "ready");
        if ((ready != NULL) && (*ready != '\0'))
        {
            if (parse_ready_spec(ready, &program.ready_spec) == false)
            {
                log_line("ERROR: section '%s': invalid 'ready' value: '%s'", section, ready);
                return false;
            }
            program.ready = ready;
        }

        const char* ready_contains = config_get_string(config, section, "ready_contains");
        if ((ready_contains != NULL) && (*ready_contains != '\0'))
        {
            if (program.ready == NULL)
            {
                log_line("ERROR: section '%s': 'ready_contains' needs a 'ready' key", section);
                return false;
            }
            if (program.ready_spec.is_http == false)
            {
                log_line("ERROR: section '%s': 'ready_contains' only works with an http 'ready' value", section);
                return false;
            }
            program.ready_contains = ready_contains;
        }

        if (read_int32_option(config, section, "ready_timeout", DEFAULT_READY_TIMEOUT_MS, 1, &program.ready_timeout_ms) ==
            false)
            return false;
        if (read_int32_option(config, section, "delay", 0, 0, &program.delay_ms) == false) return false;

        if (out_programs->count == out_programs->capacity)
        {
            size_t new_capacity = (out_programs->capacity == 0) ? INITIAL_PROGRAM_CAPACITY : (out_programs->capacity * 2);
            program_t* items = (program_t*)realloc(out_programs->items, new_capacity * sizeof(program_t));
            if (items == NULL)
            {
                log_line("ERROR: out of memory while collecting programs");
                return false;
            }
            out_programs->items = items;
            out_programs->capacity = new_capacity;
        }

        out_programs->items[out_programs->count] = program;
        out_programs->count += 1;
    }

    return true;
}

static void program_list_destroy(program_list_t* list)
{
    free(list->items);
    list->items = NULL;
    list->count = 0;
    list->capacity = 0;
}

// -----------------------------------------------------------------------------
// State file: launcher.state beside the executable, written by 'start' and
// consumed by 'stop' and 'status'. One line per launched program, in launch
// order:  section|pid|creation-time
// -----------------------------------------------------------------------------

static bool state_entry_list_add(state_entry_list_t* list, const char* section, uint32_t pid, uint64_t creation_time)
{
    if (list->count == list->capacity)
    {
        size_t new_capacity = (list->capacity == 0) ? INITIAL_STATE_CAPACITY : (list->capacity * 2);
        state_entry_t* items = (state_entry_t*)realloc(list->items, new_capacity * sizeof(state_entry_t));
        if (items == NULL) return false;
        list->items = items;
        list->capacity = new_capacity;
    }

    state_entry_t* entry = &list->items[list->count];
    strcpy(entry->section, section);
    entry->pid = pid;
    entry->creation_time = creation_time;
    list->count += 1;
    return true;
}

static void state_entry_list_destroy(state_entry_list_t* list)
{
    free(list->items);
    list->items = NULL;
    list->count = 0;
    list->capacity = 0;
}

// Parses one state file line. The line buffer is mutated (the two '|'
// separators become NUL terminators). Fields are located from the right, so
// section names containing '|' survive: the last two fields are always pid
// and creation time.
static bool state_parse_line(char* line, state_entry_list_t* out_list)
{
    char* last_bar = strrchr(line, '|');
    if (last_bar == NULL) return false;

    char* second_bar = NULL;
    for (char* p = line; p < last_bar; ++p)
    {
        if (*p == '|') second_bar = p;
    }
    if (second_bar == NULL) return false;

    *second_bar = '\0';
    *last_bar = '\0';

    size_t section_length = strlen(line);
    if ((section_length == 0) || (section_length > MAX_STATE_SECTION_SIZE)) return false;

    char* end = NULL;
    unsigned long pid_value = strtoul(second_bar + 1, &end, 10);
    if ((end == second_bar + 1) || (*end != '\0') || (pid_value == 0)) return false;

    unsigned long long creation_value = strtoull(last_bar + 1, &end, 10);
    if ((end == last_bar + 1) || (*end != '\0') || (creation_value == 0)) return false;

    return state_entry_list_add(out_list, line, (uint32_t)pid_value, creation_value);
}

static bool state_load(const char* state_path, state_entry_list_t* out_entries)
{
    memset(out_entries, 0, sizeof(*out_entries));

    FILE* file = fopen(state_path, "r");
    if (file == NULL) return false;

    bool result = true;
    char line[512] = { 0 };
    while (fgets(line, sizeof(line), file) != NULL)
    {
        size_t line_length = strlen(line);
        while ((line_length > 0) && ((line[line_length - 1] == '\n') || (line[line_length - 1] == '\r')))
            line[--line_length] = '\0';

        if ((line_length == 0) || (line[0] == ';')) continue;

        if (state_parse_line(line, out_entries) == false)
        {
            result = false;
            break;
        }
    }

    fclose(file);
    if (result == false) state_entry_list_destroy(out_entries);
    return result;
}

#ifdef _WIN32

// True when the pid currently belongs to a process created at creation_time.
// A dead pid, or one Windows has recycled for a newer process, returns false,
// so 'stop' never terminates something 'start' did not launch.
static bool recorded_process_is_alive(uint32_t pid, uint64_t creation_time)
{
    HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
    if (handle == NULL) return false;

    bool alive = false;
    FILETIME creation = { 0 };
    FILETIME exit_time = { 0 };
    FILETIME kernel_time = { 0 };
    FILETIME user_time = { 0 };
    if (GetProcessTimes(handle, &creation, &exit_time, &kernel_time, &user_time) != false)
        alive = (pack_filetime(&creation) == creation_time);

    CloseHandle(handle);
    return alive;
}

// Collects the direct children of a process from a system snapshot.
static bool collect_child_pids(uint32_t parent_pid, uint32_t** out_pids, size_t* out_count)
{
    *out_pids = NULL;
    *out_count = 0;

    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return false;

    size_t capacity = 0;
    PROCESSENTRY32 entry = { 0 };
    entry.dwSize = sizeof(entry);

    if (Process32First(snapshot, &entry) != false)
    {
        do
        {
            if ((entry.th32ParentProcessID == (DWORD)parent_pid) && (entry.th32ProcessID != (DWORD)parent_pid))
            {
                if (*out_count == capacity)
                {
                    size_t new_capacity = (capacity == 0) ? 16 : (capacity * 2);
                    uint32_t* resized = (uint32_t*)realloc(*out_pids, new_capacity * sizeof(uint32_t));
                    if (resized == NULL)
                    {
                        CloseHandle(snapshot);
                        free(*out_pids);
                        *out_pids = NULL;
                        return false;
                    }
                    *out_pids = resized;
                    capacity = new_capacity;
                }
                (*out_pids)[*out_count] = entry.th32ProcessID;
                *out_count += 1;
            }
        }
        while (Process32Next(snapshot, &entry) != false);
    }

    CloseHandle(snapshot);
    return true;
}

// Terminates a process together with everything below it, deepest children
// first, so no helper process is left orphaned. Returns false only when a
// live process could not be terminated (e.g. access denied); a process that
// exited on its own along the way does not count as a failure.
static bool kill_process_tree(uint32_t pid)
{
    uint32_t* child_pids = NULL;
    size_t child_count = 0;
    if (collect_child_pids(pid, &child_pids, &child_count) == false) return false;

    bool result = true;
    for (size_t i = 0; i < child_count; ++i)
    {
        if (kill_process_tree(child_pids[i]) == false) result = false;
    }
    free(child_pids);

    HANDLE handle = OpenProcess(PROCESS_TERMINATE, FALSE, (DWORD)pid);
    if (handle == NULL)
    {
        // The process may have exited between the snapshot and this call.
        if (GetLastError() != ERROR_PROCESS_ABORTED) result = false;
    }
    else if (TerminateProcess(handle, 1) == false)
    {
        result = false;
    }

    if (handle != NULL) CloseHandle(handle);
    return result;
}

#else // POSIX (Linux and macOS)

#ifdef __APPLE__

// True when the pid currently belongs to a process created at creation_time.
// A dead pid, or one the kernel has recycled for a newer process, returns
// false, so 'stop' never terminates something 'start' did not launch. (No
// zombie check is needed: the launcher's children are reparented to launchd,
// which reaps them as soon as they exit.)
static bool recorded_process_is_alive(uint32_t pid, uint64_t creation_time)
{
    struct proc_bsdinfo info = { 0 };
    if (proc_pidinfo((int)pid, PROC_PIDTBSDINFO, 0, &info, (int)sizeof(info)) < 0) return false;

    uint64_t starttime = ((uint64_t)info.pbi_start_tvsec * 1000000ULL) + (uint64_t)info.pbi_start_tvusec;
    return (starttime == creation_time);
}

#else // Linux

// True when the pid currently belongs to a process created at creation_time.
// A dead or zombie pid, or one the kernel has recycled for a newer process,
// returns false, so 'stop' never terminates something 'start' did not launch.
static bool recorded_process_is_alive(uint32_t pid, uint64_t creation_time)
{
    char state = '\0';
    uint32_t ppid = 0;
    uint64_t starttime = 0;

    if (proc_stat_read(pid, &state, &ppid, &starttime) == false) return false;
    if (state == 'Z') return false; // A zombie is finished; terminating it means nothing.

    return (starttime == creation_time);
}

#endif // __APPLE__

// Appends pid to the tree list, then every one of its children, recursively.
// A parent always lands in the list before its descendants, so walking the
// list backwards reaches the deepest processes first.
static void tree_append(uint32_t pid, const uint32_t* all_pids, const uint32_t* all_ppids, size_t pair_count,
                        uint32_t** out_pids, size_t* out_count, size_t out_capacity)
{
    if (*out_count >= out_capacity) return;

    (*out_pids)[*out_count] = pid;
    *out_count += 1;

    for (size_t i = 0; i < pair_count; ++i)
    {
        if (all_ppids[i] == pid)
        {
            tree_append(all_pids[i], all_pids, all_ppids, pair_count, out_pids, out_count, out_capacity);
        }
    }
}

#ifdef __APPLE__

// Collects the whole process tree rooted at root_pid into a flat list
// (parents before children): libproc lists every pid, each pid's parent
// comes from its BSD info, and the tree is expanded from there.
static bool collect_tree_pids(uint32_t root_pid, uint32_t** out_pids, size_t* out_count)
{
    *out_pids = NULL;
    *out_count = 0;

    // Ask libproc for every pid, growing the buffer until the whole list
    // fits; processes may appear between the calls, so keep a slack.
    int needed = proc_listpids(PROC_ALL_PIDS, 0, NULL, 0);
    if (needed <= 0) return false;

    size_t capacity = (((size_t)needed) / sizeof(pid_t)) + 32;
    pid_t* pid_values = NULL;
    int written = 0;

    for (;;)
    {
        pid_values = (pid_t*)malloc(capacity * sizeof(pid_t));
        if (pid_values == NULL) return false;

        written = proc_listpids(PROC_ALL_PIDS, 0, pid_values, (int)(capacity * sizeof(pid_t)));
        if (written < 0)
        {
            free(pid_values);
            return false;
        }
        if (((size_t)written) <= (capacity * sizeof(pid_t))) break;

        free(pid_values);
        capacity *= 2;
    }

    size_t pid_count = (((size_t)written) / sizeof(pid_t));

    uint32_t* all_pids = (uint32_t*)malloc((pid_count + 1) * sizeof(uint32_t));
    uint32_t* all_ppids = (uint32_t*)malloc((pid_count + 1) * sizeof(uint32_t));
    uint32_t* tree = (uint32_t*)malloc((pid_count + 1) * sizeof(uint32_t));
    if ((all_pids == NULL) || (all_ppids == NULL) || (tree == NULL))
    {
        free(pid_values);
        free(all_pids);
        free(all_ppids);
        free(tree);
        return false;
    }

    // Read the parent pid of every process. Entries that vanished in the
    // meantime are simply skipped.
    size_t pair_count = 0;
    for (size_t i = 0; i < pid_count; ++i)
    {
        pid_t pid_value = pid_values[i];
        if (pid_value <= 0) continue;

        struct proc_bsdinfo info = { 0 };
        if (proc_pidinfo((int)pid_value, PROC_PIDTBSDINFO, 0, &info, (int)sizeof(info)) < 0) continue;

        all_pids[pair_count] = (uint32_t)pid_value;
        all_ppids[pair_count] = (uint32_t)info.pbi_ppid;
        ++pair_count;
    }
    free(pid_values);

    size_t tree_count = 0;
    tree_append(root_pid, all_pids, all_ppids, pair_count, &tree, &tree_count, pid_count + 1);

    free(all_pids);
    free(all_ppids);

    *out_pids = tree;
    *out_count = tree_count;
    return true;
}

#else // Linux

// Collects the whole process tree rooted at root_pid into a flat list
// (parents before children), by walking /proc once for every (pid, ppid)
// pair and then expanding the tree.
static bool collect_tree_pids(uint32_t root_pid, uint32_t** out_pids, size_t* out_count)
{
    *out_pids = NULL;
    *out_count = 0;

    // First pass: count the numeric (process) directories so the arrays come
    // out exact.
    size_t capacity = 0;
    struct dirent* dir_entry = NULL;

    DIR* proc_dir = opendir("/proc");
    if (proc_dir == NULL) return false;

    while ((dir_entry = readdir(proc_dir)) != NULL)
    {
        char* end = NULL;
        strtoul(dir_entry->d_name, &end, 10);
        if (*end != '\0') continue;
        ++capacity;
    }
    closedir(proc_dir);

    uint32_t* all_pids = (uint32_t*)malloc((capacity + 1) * sizeof(uint32_t));
    uint32_t* all_ppids = (uint32_t*)malloc((capacity + 1) * sizeof(uint32_t));
    uint32_t* tree = (uint32_t*)malloc((capacity + 1) * sizeof(uint32_t));
    if ((all_pids == NULL) || (all_ppids == NULL) || (tree == NULL))
    {
        free(all_pids);
        free(all_ppids);
        free(tree);
        return false;
    }

    // Second pass: read the parent pid of every process. Entries that
    // vanished between the passes are simply skipped; a process that appeared
    // between the passes cannot fit the counted capacity and is skipped too.
    size_t pair_count = 0;

    proc_dir = opendir("/proc");
    if (proc_dir == NULL)
    {
        free(all_pids);
        free(all_ppids);
        free(tree);
        return false;
    }

    while ((dir_entry = readdir(proc_dir)) != NULL)
    {
        char* end = NULL;
        unsigned long pid_value = strtoul(dir_entry->d_name, &end, 10);
        if (*end != '\0') continue;
        if (pair_count >= capacity) continue;

        char state = '\0';
        uint32_t ppid = 0;
        uint64_t starttime = 0;
        if (proc_stat_read((uint32_t)pid_value, &state, &ppid, &starttime) == false) continue;

        all_pids[pair_count] = (uint32_t)pid_value;
        all_ppids[pair_count] = ppid;
        ++pair_count;
    }
    closedir(proc_dir);

    size_t tree_count = 0;
    tree_append(root_pid, all_pids, all_ppids, pair_count, &tree, &tree_count, capacity + 1);

    free(all_pids);
    free(all_ppids);

    *out_pids = tree;
    *out_count = tree_count;
    return true;
}

#endif // __APPLE__

// Signals one tree member. A process that is already gone is not a failure;
// a process that refuses the signal is.
static bool platform_signal_process(uint32_t pid, int signal_number)
{
    if (kill((pid_t)pid, signal_number) == 0) return true;
    if (errno == ESRCH) return true; // Gone.
    return false;                    // EPERM and friends.
}

// Terminates a process together with everything below it: SIGTERM to the
// whole tree deepest-first, a grace period, then SIGKILL for stragglers.
// Returns false only when a live process could not be signalled.
static bool kill_process_tree(uint32_t pid)
{
    uint32_t* tree_pids = NULL;
    size_t tree_count = 0;
    if (collect_tree_pids(pid, &tree_pids, &tree_count) == false) return false;

    bool result = true;

    // The list holds parents before children, so walking it backwards
    // signals children before their parents.
    for (size_t i = tree_count; i > 0; --i)
    {
        if (platform_signal_process(tree_pids[i - 1], SIGTERM) == false) result = false;
    }

    platform_sleep_ms(STOP_GRACE_PERIOD_MS);

    for (size_t i = tree_count; i > 0; --i)
    {
        if (platform_signal_process(tree_pids[i - 1], SIGKILL) == false) result = false;
    }

    free(tree_pids);
    return result;
}

#endif

// Refuses to start on top of a recorded stack that is still alive. A stale
// state file (everything recorded is gone) is deleted. Returns false when the
// state file is corrupt or a recorded program is still running.
static bool state_guard(const char* state_path)
{
    if (platform_file_exists(state_path) == false) return true;

    state_entry_list_t entries = { 0 };
    if (state_load(state_path, &entries) == false)
    {
        error_line("cannot parse state file '%s' - refusing to start; fix or delete it", state_path);
        return false;
    }

    bool any_alive = false;
    for (size_t i = 0; i < entries.count; ++i)
    {
        if (recorded_process_is_alive(entries.items[i].pid, entries.items[i].creation_time) != false)
        {
            any_alive = true;
            log_line("'%s' (pid %lu) from a previous run is still alive", entries.items[i].section,
                     (unsigned long)entries.items[i].pid);
        }
    }

    state_entry_list_destroy(&entries);

    if (any_alive != false)
    {
        error_line("a previous stack is still running - run 'launcher stop' first");
        return false;
    }

    platform_file_delete(state_path); // Stale record; the new run writes a fresh file.
    return true;
}

static void print_usage(const char* exe_path)
{
    printf("launcher %s - starts and stops a sequence of programs defined in an INI file.\n\n", LAUNCHER_VERSION);
    printf("Usage:\n");
    printf("    %s <command> [options]\n\n", exe_path);
    printf("Commands:\n");
    printf("    start            Launch the programs from the config, in order.\n");
    printf("    stop             Terminate the programs started by 'start', in reverse\n");
    printf("                     order, together with their child processes.\n");
    printf("    status           Report the recorded programs and whether they are alive.\n\n");
    printf("Options:\n");
    printf("    --config <file>  Config file for 'start' (default: %s beside the\n", DEFAULT_CONFIG_FILE_NAME);
    printf("                     executable). Accepted but ignored by 'stop'/'status'.\n");
    printf("    -h, --help       Show this help and exit.\n");
    printf("    -v, --version    Show version and exit.\n\n");
    printf("'start' records every launched program (pid + creation time) in\n");
    printf("%s beside the executable. 'stop' and 'status' read that file; a\n", STATE_FILE_NAME);
    printf("recorded pid is only terminated after its creation time is verified.\n");
}

static void print_short_usage(const char* exe_path)
{
    fprintf(stderr, "Usage: %s <command> (start | stop | status)\n", exe_path);
    fprintf(stderr, "Run '%s --help' for more information.\n", exe_path);
}

static int run_start(const char* config_argument)
{
    // Locate the config file: command line argument or beside the executable.
    char config_path[PLATFORM_MAX_PATH] = { 0 };
    if ((config_argument != NULL) && (*config_argument != '\0'))
    {
        if (strlen(config_argument) >= sizeof(config_path))
        {
            fprintf(stderr, "Error: config file path is too long.\n");
            return 1;
        }
        strcpy(config_path, config_argument);
    }
    else
    {
        char exe_directory[PLATFORM_MAX_PATH] = { 0 };
        if (get_exe_directory(exe_directory, sizeof(exe_directory)) == false)
        {
            fprintf(stderr, "Error: cannot locate the executable directory.\n");
            return 1;
        }
        if (build_path(exe_directory, DEFAULT_CONFIG_FILE_NAME, config_path, sizeof(config_path)) == false)
        {
            fprintf(stderr, "Error: config file path is too long.\n");
            return 1;
        }
    }

    if (platform_socket_startup() == false)
    {
        fprintf(stderr, "Error: cannot start the socket layer.\n");
        return 1;
    }

    // Read the config file. The buffer is read manually so a leading UTF-8
    // byte order mark can be skipped before parsing.
    buffer_t file_buffer = { 0 };
    if (buffer_read_from_file(&file_buffer, config_path) == false)
    {
        fprintf(stderr, "Error: cannot read config file '%s'.\n", config_path);
        platform_socket_cleanup();
        return 1;
    }

    size_t text_offset = 0;
    const unsigned char* file_bytes = (const unsigned char*)file_buffer.data;
    if ((file_buffer.size >= 3) && (file_bytes[0] == 0xEF) && (file_bytes[1] == 0xBB) && (file_bytes[2] == 0xBF))
    {
        text_offset = 3;
    }

    config_t config = { 0 };
    if (config_create(&config) == false)
    {
        fprintf(stderr, "Error: out of memory.\n");
        buffer_destroy(&file_buffer);
        platform_socket_cleanup();
        return 1;
    }

    if (config_parse(&config, (const char*)file_buffer.data + text_offset, file_buffer.size - text_offset) == false)
    {
        fprintf(stderr, "Error: failed to parse config file '%s'.\n", config_path);
        config_destroy(&config);
        buffer_destroy(&file_buffer);
        platform_socket_cleanup();
        return 1;
    }
    buffer_destroy(&file_buffer);

    // [General] options. Invalid values fall back to the defaults and are
    // reported once the log file is open.
    bool console = true;
    bool logging = true;
    bool console_invalid = false;
    bool logging_invalid = false;

    if (config_get_string(&config, "General", "console") != NULL)
        console_invalid = (config_get_bool(&config, "General", "console", &console) == false);

    if (config_get_string(&config, "General", "logging") != NULL)
        logging_invalid = (config_get_bool(&config, "General", "logging", &logging) == false);

    g_logging_enabled = logging;

    if (g_logging_enabled != false)
    {
        char exe_directory[PLATFORM_MAX_PATH] = { 0 };
        char log_path[PLATFORM_MAX_PATH] = { 0 };
        if ((get_exe_directory(exe_directory, sizeof(exe_directory)) != false) &&
            (build_path(exe_directory, LOG_FILE_NAME, log_path, sizeof(log_path)) != false))
        {
            log_open(log_path);
        }
    }

    log_line("launcher starting, config: %s", config_path);

    if (console_invalid != false) log_line("Warning: invalid 'console' value in [General], using default 'true'");
    if (logging_invalid != false) log_line("Warning: invalid 'logging' value in [General], using default 'true'");

    int exit_code = 1;
    FILE* state_file = NULL;

    section_list_t sections = { 0 };
    program_list_t programs = { 0 };

    if (collect_sections(&config, &sections) == false) goto done;
    if (sections.count == 0)
    {
        error_line("no program sections found in '%s'", config_path);
        goto done;
    }
    if (collect_programs(&config, &sections, console, &programs) == false) goto done;

    log_line("config ok: %u program(s) to launch", (unsigned)programs.count);

    // The config is fully validated; from here on the state file is written.
    char exe_directory[PLATFORM_MAX_PATH] = { 0 };
    char state_path[PLATFORM_MAX_PATH] = { 0 };
    if ((get_exe_directory(exe_directory, sizeof(exe_directory)) == false) ||
        (build_path(exe_directory, STATE_FILE_NAME, state_path, sizeof(state_path)) == false))
    {
        error_line("cannot locate the state file path");
        goto done;
    }

    if (state_guard(state_path) == false) goto done;

    state_file = fopen(state_path, "w");
    if (state_file == NULL)
    {
        error_line("cannot write state file '%s'", state_path);
        goto done;
    }

    fputs("; launcher.state - records programs started by 'launcher start'.\n", state_file);
    fputs("; Written and consumed by the launcher; do not edit.\n", state_file);
    fputs("; One line per program, in launch order:  section|pid|creation-time\n", state_file);

    bool all_launched = true;
    for (size_t i = 0; (i < programs.count) && (all_launched != false); ++i)
    {
        const program_t* program = &programs.items[i];

        if ((*program->args) != '\0')
            log_line("launching '%s': %s %s", program->section, program->binary, program->args);
        else
            log_line("launching '%s': %s", program->section, program->binary);

        process_handle_t process_handle = PROCESS_HANDLE_NULL;
        if (launch_program(program, &process_handle) == false)
        {
            all_launched = false;
            break;
        }

        uint32_t process_id = process_get_id(process_handle);
        log_line("'%s' started (pid %lu)", program->section, (unsigned long)process_id);

        // Record the launch immediately, so 'stop' can clean up even when a
        // later program fails to launch.
        uint64_t creation_time = 0;
        if (process_record_creation(process_handle, &creation_time) == false)
        {
            error_line("'%s' (pid %lu): cannot record its creation time", program->section, (unsigned long)process_id);
            process_release(process_handle);
            all_launched = false;
            break;
        }

        fprintf(state_file, "%s|%lu|%llu\n", program->section, (unsigned long)process_id,
                (unsigned long long)creation_time);
        fflush(state_file);

        if (program->ready != NULL)
        {
            if (program->ready_contains != NULL)
                log_line("waiting for '%s' ready: %s, response must contain '%s' (timeout %d ms)", program->section,
                         program->ready, program->ready_contains, (int)program->ready_timeout_ms);
            else
                log_line("waiting for '%s' ready: %s (timeout %d ms)", program->section, program->ready,
                         (int)program->ready_timeout_ms);

            uint64_t elapsed_ms = 0;
            unsigned long exit_code = 0;
            ready_result_t result = wait_for_ready(program, process_handle, &elapsed_ms, &exit_code);

            if (result == READY_RESULT_READY)
            {
                log_line("'%s' ready after %llums", program->section, (unsigned long long)elapsed_ms);
            }
            else if (result == READY_RESULT_PROCESS_EXITED)
            {
                error_line("'%s' exited before becoming ready (exit code %lu)", program->section, exit_code);
                process_release(process_handle);
                all_launched = false;
                break;
            }
            else if (result == READY_RESULT_TIMEOUT)
            {
                error_line("'%s' did not become ready within %d ms", program->section, (int)program->ready_timeout_ms);
                process_release(process_handle);
                all_launched = false;
                break;
            }
            else
            {
                error_line("readiness probe failed for '%s'", program->section);
                process_release(process_handle);
                all_launched = false;
                break;
            }
        }

        process_release(process_handle);

        if (program->delay_ms > 0)
        {
            log_line("delaying %d ms before the next program", (int)program->delay_ms);
            platform_sleep_ms(program->delay_ms);
        }
    }

    if (all_launched != false)
    {
        log_line("all %u program(s) launched", (unsigned)programs.count);
        exit_code = 0;
    }

done:
    if (state_file != NULL) fclose(state_file);
    program_list_destroy(&programs);
    section_list_destroy(&sections);
    config_destroy(&config);
    log_close();
    platform_socket_cleanup();

    return exit_code;
}

static int run_stop(void)
{
    char exe_directory[PLATFORM_MAX_PATH] = { 0 };
    char state_path[PLATFORM_MAX_PATH] = { 0 };
    if ((get_exe_directory(exe_directory, sizeof(exe_directory)) == false) ||
        (build_path(exe_directory, STATE_FILE_NAME, state_path, sizeof(state_path)) == false))
    {
        fprintf(stderr, "Error: cannot locate the state file path.\n");
        return 1;
    }

    if (platform_file_exists(state_path) == false)
    {
        report("nothing recorded - no state file at '%s'", state_path);
        return 0;
    }

    state_entry_list_t entries = { 0 };
    if (state_load(state_path, &entries) == false)
    {
        fprintf(stderr, "Error: cannot parse state file '%s'.\n", state_path);
        return 1;
    }

    if (entries.count == 0)
    {
        report("no recorded programs in '%s'", state_path);
        state_entry_list_destroy(&entries);
        platform_file_delete(state_path);
        return 0;
    }

    report("stopping %u program(s), in reverse order:", (unsigned)entries.count);

    bool all_stopped = true;
    for (size_t i = entries.count; i > 0; --i)
    {
        const state_entry_t* entry = &entries.items[i - 1];

        if (recorded_process_is_alive(entry->pid, entry->creation_time) == false)
        {
            report("'%s' (pid %lu): already terminated", entry->section, (unsigned long)entry->pid);
            continue;
        }

        if (kill_process_tree(entry->pid) == false)
        {
            report("'%s' (pid %lu): FAILED to terminate", entry->section, (unsigned long)entry->pid);
            all_stopped = false;
        }
        else
        {
            report("'%s' (pid %lu): terminated", entry->section, (unsigned long)entry->pid);
        }
    }

    state_entry_list_destroy(&entries);

    if (all_stopped != false)
    {
        platform_file_delete(state_path);
        return 0;
    }

    fprintf(stderr, "Error: some programs could not be terminated; '%s' was kept for a retry.\n", state_path);
    return 1;
}

static int run_status(void)
{
    char exe_directory[PLATFORM_MAX_PATH] = { 0 };
    char state_path[PLATFORM_MAX_PATH] = { 0 };
    if ((get_exe_directory(exe_directory, sizeof(exe_directory)) == false) ||
        (build_path(exe_directory, STATE_FILE_NAME, state_path, sizeof(state_path)) == false))
    {
        fprintf(stderr, "Error: cannot locate the state file path.\n");
        return 1;
    }

    if (platform_file_exists(state_path) == false)
    {
        report("nothing recorded - no state file at '%s'", state_path);
        return 0;
    }

    state_entry_list_t entries = { 0 };
    if (state_load(state_path, &entries) == false)
    {
        fprintf(stderr, "Error: cannot parse state file '%s'.\n", state_path);
        return 1;
    }

    if (entries.count == 0)
    {
        report("no recorded programs in '%s'", state_path);
        state_entry_list_destroy(&entries);
        return 0;
    }

    report("recorded programs (launch order):");

    unsigned alive_count = 0;
    for (size_t i = 0; i < entries.count; ++i)
    {
        bool alive = (recorded_process_is_alive(entries.items[i].pid, entries.items[i].creation_time) != false);
        if (alive != false) alive_count += 1;
        report("  %-40s pid %-8lu %s", entries.items[i].section, (unsigned long)entries.items[i].pid,
               (alive != false) ? "alive" : "gone");
    }

    report("%u of %u alive", alive_count, (unsigned)entries.count);

    state_entry_list_destroy(&entries);
    return 0;
}

int main(int argc, char** argv)
{
    if (argc < 2)
    {
        print_short_usage(argv[0]);
        return 1;
    }

    const char* command = argv[1];

    if ((strcmp(command, "--help") == 0) || (strcmp(command, "-h") == 0))
    {
        print_usage(argv[0]);
        return 0;
    }

    if ((strcmp(command, "--version") == 0) || (strcmp(command, "-v") == 0))
    {
        printf("launcher %s\n", LAUNCHER_VERSION);
        return 0;
    }

    bool is_start = (strcmp(command, "start") == 0) || (strcmp(command, "--start") == 0);
    bool is_stop = (strcmp(command, "stop") == 0) || (strcmp(command, "--stop") == 0);
    bool is_status = (strcmp(command, "status") == 0);

    if ((is_start == false) && (is_stop == false) && (is_status == false))
    {
        fprintf(stderr, "Error: unknown command '%s'.\n", command);
        print_short_usage(argv[0]);
        return 1;
    }

    // Options after the command. 'stop' and 'status' accept --config for
    // symmetry but ignore it: the state file is their source of truth.
    const char* config_argument = NULL;

    for (int i = 2; i < argc; ++i)
    {
        const char* option = argv[i];

        if (strcmp(option, "--config") == 0)
        {
            if ((config_argument != NULL) || ((i + 1) >= argc))
            {
                fprintf(stderr, "Error: --config needs a file path and must be given once.\n");
                return 1;
            }
            config_argument = argv[++i];
        }
        else if (option[0] == '-')
        {
            fprintf(stderr, "Error: unknown option '%s'.\n", option);
            return 1;
        }
        else if ((is_stop != false) || (is_status != false))
        {
            fprintf(stderr, "Error: '%s' takes no arguments (it reads %s beside the executable).\n", command, STATE_FILE_NAME);
            return 1;
        }
        else
        {
            if (config_argument != NULL)
            {
                fprintf(stderr, "Error: config file given twice.\n");
                return 1;
            }
            config_argument = option;
        }
    }

    if (is_stop != false) return run_stop();
    if (is_status != false) return run_status();
    return run_start(config_argument);
}
