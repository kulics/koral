#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32) || defined(_WIN64)
#include <winsock2.h>
#include <windows.h>

typedef struct {
    uint32_t pid;
    int32_t stdin_fd;
    int32_t stdout_fd;
    int32_t stderr_fd;
} KoralProcess;

extern int32_t __koral_spawn(
    const uint8_t* program,
    const uint8_t** argv, int32_t argc,
    const uint8_t** envp, int32_t envc,
    const uint8_t* cwd,
    int32_t stdin_mode, int32_t stdout_mode, int32_t stderr_mode,
    int32_t stdin_fd, int32_t stdout_fd, int32_t stderr_fd,
    KoralProcess* out);
extern int32_t __koral_waitpid_full(
    uint32_t pid, int32_t* exit_code, int32_t* signal_num,
    uint64_t* out_maxrss_bytes);
extern int64_t __koral_socket_create(int32_t, int32_t, int32_t);
extern int32_t __koral_socket_close(int64_t);

static int check_child(int argc, char** argv) {
    if (argc != 4 || strcmp(argv[1], "check") != 0) {
        return 2;
    }
    char* end = NULL;
    unsigned long long raw = strtoull(argv[2], &end, 10);
    if (end == argv[2] || *end != '\0') {
        return 3;
    }
    char name[4096];
    DWORD length = GetFinalPathNameByHandleA(
        (HANDLE)(uintptr_t)raw, name, (DWORD)sizeof(name), 0);
    if (length != 0 && length < sizeof(name) &&
        strstr(name, argv[3]) != NULL) {
        fprintf(stderr, "inheritable non-stdio handle leaked into child\n");
        return 4;
    }
    return 0;
}

int main(int argc, char** argv) {
    if (argc > 1) {
        return check_child(argc, argv);
    }

    int64_t socket_fd =
        __koral_socket_create(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (socket_fd < 0) {
        fprintf(stderr, "socket creation failed\n");
        return 1;
    }
    DWORD socket_flags = 0;
    if (!GetHandleInformation((HANDLE)(SOCKET)socket_fd, &socket_flags) ||
        (socket_flags & HANDLE_FLAG_INHERIT) != 0) {
        fprintf(stderr, "Koral socket remained inheritable\n");
        return 1;
    }
    (void)__koral_socket_close(socket_fd);

    char path[MAX_PATH];
    if (GetTempPathA((DWORD)sizeof(path), path) == 0) {
        return 1;
    }
    strcat_s(path, sizeof(path), "koral-inherit-pin.txt");
    SECURITY_ATTRIBUTES security = {
        sizeof(SECURITY_ATTRIBUTES), NULL, TRUE
    };
    HANDLE file = CreateFileA(
        path, GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        &security, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        return 1;
    }

    char handle_text[32];
    char file_name[32];
    (void)snprintf(
        handle_text, sizeof(handle_text), "%llu",
        (unsigned long long)(uintptr_t)file);
    (void)strcpy_s(
        file_name, sizeof(file_name), "koral-inherit-pin.txt");
    const uint8_t* child_argv[] = {
        (const uint8_t*)argv[0],
        (const uint8_t*)"check",
        (const uint8_t*)handle_text,
        (const uint8_t*)file_name,
    };
    KoralProcess child;
    int32_t spawn_result = __koral_spawn(
        (const uint8_t*)argv[0], child_argv, 4,
        NULL, -1, NULL,
        0, 0, 0, -1, -1, -1, &child);
    CloseHandle(file);
    if (spawn_result != 0) {
        fprintf(stderr, "spawn failed: %ld\n", (long)spawn_result);
        DeleteFileA(path);
        return 1;
    }
    int32_t exit_code = -1;
    int32_t signal_num = 0;
    uint64_t peak_rss = 0;
    int32_t wait_result = __koral_waitpid_full(
        child.pid, &exit_code, &signal_num, &peak_rss);
    DeleteFileA(path);
    if (wait_result != 0 || exit_code != 0 || signal_num != 0) {
        fprintf(stderr, "child saw leaked handle or wait failed\n");
        return 1;
    }
    puts("windows_handle_inheritance_ok");
    return 0;
}

#else

int main(void) {
    puts("windows_handle_inheritance_ok");
    return 0;
}

#endif
