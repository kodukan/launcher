// -----------------------------------------------------------------------------
//
// Launcher - 1.0.0
// Copyright (C) 2026
//
// Launches a sequence of programs defined in an INI file.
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
//     launcher.exe [config_file]
//
// Config file defaults to launcher.ini beside the executable. The file is
// read as UTF-8 (a leading byte order mark is skipped). Binary paths and
// arguments inside the file support full Unicode; the config and log file
// paths themselves go through the ANSI file APIs.
//
// Build notes:
//   - The windowless subsystem and the winsock library are requested via
//     #pragma comment below, so a plain "clang launcher.c -o launcher.exe"
//     build works with no extra flags.
//   - /ENTRY:mainCRTStartup keeps the conventional main() entry point,
//     which the MSVC CRT would not pick for the WINDOWS subsystem by
//     default (it would look for WinMain instead).
//
// -----------------------------------------------------------------------------

// The MSVC CRT marks fopen/strcpy/sscanf as deprecated in favor of the
// non-portable *_s variants. The project targets standard C99, so the
// deprecation warnings are disabled instead.
#define _CRT_SECURE_NO_WARNINGS

#include <winsock2.h> // Must precede windows.h for the winsock declarations.
#include <ws2tcpip.h>
#include <windows.h>

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define BUFFER_IMPLEMENTATION
#define CONFIG_IMPLEMENTATION
#include "config.h"

#pragma comment(lib, "ws2_32.lib")
#pragma comment(linker, "/SUBSYSTEM:WINDOWS")
#pragma comment(linker, "/ENTRY:mainCRTStartup")

#define DEFAULT_CONFIG_FILE_NAME "launcher.ini"
#define LOG_FILE_NAME            "launcher.log"

#define READY_POLL_INTERVAL_MS   250
#define PROBE_ATTEMPT_TIMEOUT_MS 1000
#define DEFAULT_READY_TIMEOUT_MS 30000

#define MAX_HOST_SIZE            256
#define MAX_URL_PATH_SIZE        512
#define MAX_LOG_MESSAGE_SIZE     1024
#define MAX_HTTP_RESPONSE_SIZE   65536 // Read limit for the ready_contains body search.
#define INITIAL_PROGRAM_CAPACITY 8
#define INITIAL_SECTION_CAPACITY 8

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

static void log_line(const char* fmt, ...)
{
    if (g_logging_enabled == false) return;

    SYSTEMTIME time = { 0 };
    GetLocalTime(&time);

    char prefix[48] = { 0 };
    sprintf(prefix, "[%04u-%02u-%02u %02u:%02u:%02u.%03u] ", (unsigned)time.wYear, (unsigned)time.wMonth, (unsigned)time.wDay,
            (unsigned)time.wHour, (unsigned)time.wMinute, (unsigned)time.wSecond, (unsigned)time.wMilliseconds);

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

static bool get_exe_directory(char* out_path, size_t out_capacity)
{
    char path[MAX_PATH] = { 0 };
    DWORD length = GetModuleFileNameA(NULL, path, (DWORD)sizeof(path));
    if ((length == 0) || (length >= sizeof(path))) return false;

    char* slash = strrchr(path, '\\');
    if (slash == NULL) slash = strrchr(path, '/');
    if (slash == NULL) return false;
    *slash = '\0';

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
    out_path[directory_len] = '\\';
    memcpy(out_path + directory_len + 1, file_name, file_name_len);
    out_path[directory_len + 1 + file_name_len] = '\0';
    return true;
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

static bool set_socket_non_blocking(SOCKET socket_handle)
{
    u_long non_blocking = 1;
    return (ioctlsocket(socket_handle, FIONBIO, &non_blocking) == 0);
}

static bool set_socket_blocking(SOCKET socket_handle)
{
    u_long blocking = 0;
    return (ioctlsocket(socket_handle, FIONBIO, &blocking) == 0);
}

static bool set_socket_timeout(SOCKET socket_handle, int32_t timeout_ms)
{
    DWORD timeout = (DWORD)timeout_ms;
    if ((setsockopt(socket_handle, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeout, sizeof(timeout)) != 0) ||
        (setsockopt(socket_handle, SOL_SOCKET, SO_SNDTIMEO, (const char*)&timeout, sizeof(timeout)) != 0))
        return false;
    return true;
}

static SOCKET ready_connect(const ready_spec_t* spec, int32_t timeout_ms)
{
    struct addrinfo hints = { 0 };
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    char port_text[8] = { 0 };
    sprintf(port_text, "%u", (unsigned)spec->port);

    struct addrinfo* results = NULL;
    if (getaddrinfo(spec->host, port_text, &hints, &results) != 0) return INVALID_SOCKET;

    SOCKET connected = INVALID_SOCKET;
    for (struct addrinfo* candidate = results; candidate != NULL; candidate = candidate->ai_next)
    {
        SOCKET socket_handle = socket(candidate->ai_family, candidate->ai_socktype, candidate->ai_protocol);
        if (socket_handle == INVALID_SOCKET) continue;

        if (set_socket_non_blocking(socket_handle) == false)
        {
            closesocket(socket_handle);
            continue;
        }

        int connect_result = connect(socket_handle, candidate->ai_addr, (int)candidate->ai_addrlen);
        bool established = (connect_result == 0);

        if ((connect_result != 0) && (WSAGetLastError() == WSAEWOULDBLOCK))
        {
            fd_set write_set;
            FD_ZERO(&write_set);
            FD_SET(socket_handle, &write_set);

            struct timeval timeout = { 0 };
            timeout.tv_sec = timeout_ms / 1000;
            timeout.tv_usec = (timeout_ms % 1000) * 1000;

            int selected = select(0, NULL, &write_set, NULL, &timeout);
            if ((selected == SOCKET_ERROR) && (WSAGetLastError() != WSAEINTR)) selected = 0;
            if (selected > 0)
            {
                int socket_error = 0;
                int error_size = sizeof(socket_error);
                if ((getsockopt(socket_handle, SOL_SOCKET, SO_ERROR, (char*)&socket_error, &error_size) == 0) &&
                    (socket_error == 0))
                {
                    established = true;
                }
            }
        }

        if (established != false)
        {
            connected = socket_handle;
            break;
        }

        closesocket(socket_handle);
    }

    freeaddrinfo(results);
    return connected;
}

static bool ready_probe_http(const ready_spec_t* spec, const char* contains)
{
    SOCKET socket_handle = ready_connect(spec, PROBE_ATTEMPT_TIMEOUT_MS);
    if (socket_handle == INVALID_SOCKET) return false;

    if ((set_socket_blocking(socket_handle) == false) || (set_socket_timeout(socket_handle, PROBE_ATTEMPT_TIMEOUT_MS) == false))
    {
        closesocket(socket_handle);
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

    if (send(socket_handle, request, (int)strlen(request), 0) == SOCKET_ERROR)
    {
        closesocket(socket_handle);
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
        int received = recv(socket_handle, &c, 1, 0);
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
            int received = recv(socket_handle, response + response_size, (sizeof(response) - 1) - response_size, 0);
            if (received <= 0) break; // Closed, timed out or errored: keep what arrived.
            response_size += (size_t)received;
        }
    }

    closesocket(socket_handle);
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
    SOCKET socket_handle = ready_connect(spec, timeout_ms);
    if (socket_handle == INVALID_SOCKET) return false;

    closesocket(socket_handle);
    return true;
}

static bool process_is_alive(HANDLE process_handle)
{
    DWORD exit_code = 0;
    if (GetExitCodeProcess(process_handle, &exit_code) == false) return false;
    return (exit_code == STILL_ACTIVE);
}

static ready_result_t wait_for_ready(const program_t* program, HANDLE process_handle, ULONGLONG* out_elapsed_ms)
{
    ULONGLONG start = GetTickCount64();
    ULONGLONG deadline = start + (ULONGLONG)program->ready_timeout_ms;

    while (true)
    {
        if (process_is_alive(process_handle) == false)
        {
            *out_elapsed_ms = GetTickCount64() - start;
            return READY_RESULT_PROCESS_EXITED;
        }

        bool ready = false;
        if (program->ready_spec.is_http != false)
            ready = ready_probe_http(&program->ready_spec, program->ready_contains);
        else
            ready = ready_probe_tcp(&program->ready_spec, PROBE_ATTEMPT_TIMEOUT_MS);

        if (ready != false)
        {
            *out_elapsed_ms = GetTickCount64() - start;
            return READY_RESULT_READY;
        }

        ULONGLONG now = GetTickCount64();
        if (now >= deadline)
        {
            *out_elapsed_ms = now - start;
            return READY_RESULT_TIMEOUT;
        }

        ULONGLONG remaining = deadline - now;
        DWORD sleep_ms = (remaining < (ULONGLONG)READY_POLL_INTERVAL_MS) ? (DWORD)remaining : (DWORD)READY_POLL_INTERVAL_MS;
        Sleep(sleep_ms);
    }
}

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
static bool launch_program(const program_t* program, bool console, HANDLE* out_process_handle)
{
    *out_process_handle = NULL;

    bool is_script = (text_ends_with_ignore_case(program->binary, ".bat") != false) ||
                     (text_ends_with_ignore_case(program->binary, ".cmd") != false);
    bool has_args = ((program->args != NULL) && (*program->args != '\0'));

    wchar_t* binary_wide = utf8_to_wide(program->binary);
    if (binary_wide == NULL)
    {
        log_line("ERROR: cannot convert binary path to Unicode: '%s'", program->binary);
        return false;
    }

    wchar_t* quoted_binary = quote_if_needed(binary_wide);
    if (quoted_binary == NULL)
    {
        log_line("ERROR: out of memory while launching '%s'", program->section);
        free(binary_wide);
        return false;
    }

    wchar_t* args_wide = NULL;
    if (has_args != false)
    {
        args_wide = utf8_to_wide(program->args);
        if (args_wide == NULL)
        {
            log_line("ERROR: cannot convert arguments to Unicode for '%s'", program->section);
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
            log_line("ERROR: cannot convert working_dir to Unicode for '%s'", program->section);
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
            log_line("ERROR: section '%s': working_dir does not exist or is not a directory: '%s'", program->section,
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
            log_line("ERROR: out of memory while launching '%s'", program->section);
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
            log_line("ERROR: out of memory while launching '%s'", program->section);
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

    DWORD flags = (console != false) ? 0 : CREATE_NO_WINDOW;
    bool launched =
        CreateProcessW(app_name, command_line, NULL, NULL, FALSE, flags, NULL, working_dir_wide, &startup_info, &process_info);

    free(command_line);
    free(args_wide);
    free(working_dir_wide);
    free(quoted_binary);
    free(binary_wide);

    if (launched == false)
    {
        log_line("ERROR: failed to launch '%s' (%s), error %lu", program->section, program->binary,
                 (unsigned long)GetLastError());
        return false;
    }

    CloseHandle(process_info.hThread);
    *out_process_handle = process_info.hProcess;
    return true;
}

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
           (text_equal_ignore_case(key, "working_dir") != false) || (text_equal_ignore_case(key, "ready") != false) ||
           (text_equal_ignore_case(key, "ready_contains") != false) ||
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

static bool collect_programs(const config_t* config, const section_list_t* sections, program_list_t* out_programs)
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

static void print_usage(const char* exe_path)
{
    printf("launcher - launches a sequence of programs defined in an INI file.\n\n");
    printf("Usage:\n");
    printf("    %s [config_file]\n\n", exe_path);
    printf("Arguments:\n");
    printf("    config_file    Path to the INI config file.\n");
    printf("                   Default: launcher.ini beside the executable.\n");
}

int main(int argc, char** argv)
{
    if ((argc > 1) && ((strcmp(argv[1], "--help") == 0) || (strcmp(argv[1], "-h") == 0)))
    {
        print_usage(argv[0]);
        return 0;
    }

    if (argc > 2)
    {
        fprintf(stderr, "Error: expected at most one argument (the config file).\n");
        fprintf(stderr, "Run 'launcher.exe --help' for usage.\n");
        return 1;
    }

    // Locate the config file: command line argument or beside the executable.
    char config_path[MAX_PATH] = { 0 };
    if (argc > 1)
    {
        if (strlen(argv[1]) >= sizeof(config_path))
        {
            fprintf(stderr, "Error: config file path is too long.\n");
            return 1;
        }
        strcpy(config_path, argv[1]);
    }
    else
    {
        char exe_directory[MAX_PATH] = { 0 };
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

    WSADATA wsa_data = { 0 };
    if (WSAStartup(MAKEWORD(2, 2), &wsa_data) != 0)
    {
        fprintf(stderr, "Error: WSAStartup failed.\n");
        return 1;
    }

    // Read the config file. The buffer is read manually so a leading UTF-8
    // byte order mark can be skipped before parsing.
    buffer_t file_buffer = { 0 };
    if (buffer_read_from_file(&file_buffer, config_path) == false)
    {
        fprintf(stderr, "Error: cannot read config file '%s'.\n", config_path);
        WSACleanup();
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
        WSACleanup();
        return 1;
    }

    if (config_parse(&config, (const char*)file_buffer.data + text_offset, file_buffer.size - text_offset) == false)
    {
        fprintf(stderr, "Error: failed to parse config file '%s'.\n", config_path);
        config_destroy(&config);
        buffer_destroy(&file_buffer);
        WSACleanup();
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
        char exe_directory[MAX_PATH] = { 0 };
        char log_path[MAX_PATH] = { 0 };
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

    section_list_t sections = { 0 };
    program_list_t programs = { 0 };

    if (collect_sections(&config, &sections) == false) goto done;
    if (sections.count == 0)
    {
        log_line("ERROR: no program sections found in '%s'", config_path);
        goto done;
    }
    if (collect_programs(&config, &sections, &programs) == false) goto done;

    log_line("config ok: %u program(s) to launch", (unsigned)programs.count);

    bool all_launched = true;
    for (size_t i = 0; (i < programs.count) && (all_launched != false); ++i)
    {
        const program_t* program = &programs.items[i];

        if ((*program->args) != '\0')
            log_line("launching '%s': %s %s", program->section, program->binary, program->args);
        else
            log_line("launching '%s': %s", program->section, program->binary);

        HANDLE process_handle = NULL;
        if (launch_program(program, console, &process_handle) == false)
        {
            all_launched = false;
            break;
        }

        log_line("'%s' started (pid %lu)", program->section, (unsigned long)GetProcessId(process_handle));

        if (program->ready != NULL)
        {
            if (program->ready_contains != NULL)
                log_line("waiting for '%s' ready: %s, response must contain '%s' (timeout %d ms)", program->section,
                         program->ready, program->ready_contains, (int)program->ready_timeout_ms);
            else
                log_line("waiting for '%s' ready: %s (timeout %d ms)", program->section, program->ready,
                         (int)program->ready_timeout_ms);

            ULONGLONG elapsed_ms = 0;
            ready_result_t result = wait_for_ready(program, process_handle, &elapsed_ms);

            if (result == READY_RESULT_READY)
            {
                log_line("'%s' ready after %llums", program->section, elapsed_ms);
            }
            else if (result == READY_RESULT_PROCESS_EXITED)
            {
                DWORD exit_value = 0;
                GetExitCodeProcess(process_handle, &exit_value);
                log_line("ERROR: '%s' exited before becoming ready (exit code %lu)", program->section,
                         (unsigned long)exit_value);
                CloseHandle(process_handle);
                all_launched = false;
                break;
            }
            else if (result == READY_RESULT_TIMEOUT)
            {
                log_line("ERROR: '%s' did not become ready within %d ms", program->section, (int)program->ready_timeout_ms);
                CloseHandle(process_handle);
                all_launched = false;
                break;
            }
            else
            {
                log_line("ERROR: readiness probe failed for '%s'", program->section);
                CloseHandle(process_handle);
                all_launched = false;
                break;
            }
        }

        CloseHandle(process_handle);

        if (program->delay_ms > 0)
        {
            log_line("delaying %d ms before the next program", (int)program->delay_ms);
            Sleep((DWORD)program->delay_ms);
        }
    }

    if (all_launched != false)
    {
        log_line("all %u program(s) launched", (unsigned)programs.count);
        exit_code = 0;
    }

done:
    program_list_destroy(&programs);
    section_list_destroy(&sections);
    config_destroy(&config);
    log_close();
    WSACleanup();

    return exit_code;
}
