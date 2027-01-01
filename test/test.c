#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <direct.h>
#include <process.h>
#include <windows.h>
#define CLIENT "..\\srm.exe"
#define getpid _getpid
#define chdir _chdir
#define rmdir _rmdir
#define make_dir(path) _mkdir(path)
#else
#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define CLIENT "../srm"
#define make_dir(path) mkdir(path, 0700)
#endif

// Stop at the first failed check and show its line number
static void check(int ok, int line) {
    if (ok == 0) {
        fprintf(stderr, "error: check failed at test/test.c line %d\n", line);
        exit(EXIT_FAILURE);
    }
}

#define CHECK(expr) check((expr), __LINE__)

// Create a test file with known contents
static void put(const char* path, const char* data) {
    FILE* file = fopen(path, "wb");
    CHECK(file != NULL);
    CHECK(fputs(data, file) >= 0);
    CHECK(fclose(file) == 0);
}

// Check whether any line in a file contains the expected text
static int contains(const char* path, const char* text) {
    FILE* file = fopen(path, "r");
    CHECK(file != NULL);
    char line[8192];
    int found = 0;
    while (fgets(line, sizeof(line), file) != NULL) {
        if (strstr(line, text) != NULL) {
            found = 1;
        }
    }
    int error = ferror(file);
    CHECK(fclose(file) == 0 && error == 0);
    return found;
}

// Confirm the path is gone, since a permission error can also prevent opening it
static int missing(const char* path) {
#ifdef _WIN32
    return GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES &&
           GetLastError() == ERROR_FILE_NOT_FOUND;
#else
    struct stat st;
    return lstat(path, &st) < 0 && errno == ENOENT;
#endif
}

// Run srm, save its output and errors separately, and return its exit code
static int run(const char* args) {
    char cmd[512];
    int n = snprintf(cmd, sizeof(cmd), CLIENT " %s >out 2>err", args);
    CHECK(n > 0 && (size_t)n < sizeof(cmd));
    int status = system(cmd);
#ifdef _WIN32
    CHECK(status >= 0);
    return status;
#else
    CHECK(status >= 0 && WIFEXITED(status));
    return WEXITSTATUS(status);
#endif
}

// Check that redirected progress contains exactly one summary line
static void check_summary(const char* fields) {
    FILE* log = fopen("err", "r");
    CHECK(log != NULL);
    char expected[128], line[128];
    snprintf(expected, sizeof(expected), "progress: 100.0%% | %s | 00:00 remaining\n", fields);
    CHECK(fgets(line, sizeof(line), log) != NULL && strcmp(line, expected) == 0);
    CHECK(fgetc(log) == EOF && ferror(log) == 0);
    CHECK(fclose(log) == 0);
}

// A child can appear on the command line before its parent or inside a recursive scan
static void overlapping_paths(void) {
    CHECK(make_dir("outer") == 0 && make_dir("outer/inner") == 0);
    put("outer/inner/file", "data");
    CHECK(run("-rpj2 outer/inner/file outer/inner outer/ outer/inner/file") == 0);
    CHECK(missing("outer") != 0);
    check_summary("3/3 | 4 B");

    CHECK(make_dir("outer") == 0 && make_dir("outer/inner") == 0);
    put("outer/inner/file", "keep");
    put("answer", "y\ny\nn\n");
    CHECK(run("-rip outer <answer") == 0);
    CHECK(contains("err", "0/0 | 0 B") && contains("outer/inner/file", "keep"));
    put("answer", "n\ny\ny\n");
    CHECK(run("-ri outer/inner/file outer <answer") == 0);
    CHECK(contains("outer/inner/file", "keep") && remove("answer") == 0);
    CHECK(run("-r outer outer") == 0 && missing("outer") != 0);

    CHECK(make_dir("outer") == 0);
    put("outer/a", "data");
#ifdef _WIN32
    CHECK(CreateHardLinkA("outer/b", "outer/a", NULL) != 0);
#else
    CHECK(link("outer/a", "outer/b") == 0);
#endif
    const char* args = missing("outer/B") ? "-rp outer/b outer outer/a"
                                          : "-rp outer/B outer outer/a";
    CHECK(run(args) == 0 && missing("outer") != 0);
    check_summary("3/3 | 4 B");
#ifndef _WIN32
    CHECK(make_dir("outer") == 0 && symlink("outer", "shortcut") == 0);
    put("outer/file", "data");
    CHECK(run("-rpj1 shortcut shortcut/file outer") == 0 && missing("outer") != 0);
    check_summary("3/3 | 4 B");
    CHECK(make_dir("outer") == 0 && symlink("outer", "shortcut") == 0);
    CHECK(symlink("missing", "outer/link") == 0);
    CHECK(run("-p shortcut/link ././././shortcut") == 0 && rmdir("outer") == 0);
    check_summary("2/2 | 0 B");
#endif
}

#ifdef _WIN32
// A failed removal must leave a read-only file protected and its data unchanged
static void readonly_file(void) {
    put("protected", "private");
    CHECK(SetFileAttributesA("protected", FILE_ATTRIBUTE_READONLY) != 0);
    HANDLE file = CreateFileW(L"protected", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE |
                              FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    CHECK(file != INVALID_HANDLE_VALUE && LockFile(file, 0, 0, 1, 0) != 0);
    CHECK(run("-fp protected") == 1 && contains("err", "1/1 | 0 B"));
    CHECK(UnlockFile(file, 0, 0, 1, 0) != 0 && CloseHandle(file) != 0);
    DWORD flags = GetFileAttributesA("protected");
    CHECK(flags != INVALID_FILE_ATTRIBUTES && (flags & FILE_ATTRIBUTE_READONLY) != 0);
    CHECK(contains("protected", "private"));
    CHECK(run("-fp protected") == 0 && missing("protected"));
    check_summary("1/1 | 7 B");
}

// Lock the second block and check that srm never starts writing the first one
static void locked_range(void) {
    HANDLE file = CreateFileW(L"large", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE |
                              FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    CHECK(file != INVALID_HANDLE_VALUE);
    DWORD offset = 192 * 1024;
    CHECK(LockFile(file, offset, 0, 1, 0) != 0);
    CHECK(run("-Pp large") == 1 && contains("err", "1/1 | 0 B"));
    CHECK(UnlockFile(file, offset, 0, 1, 0) != 0 && CloseHandle(file) != 0);
    FILE* sample = fopen("large", "rb");
    CHECK(sample != NULL && fgetc(sample) == 'x' && fclose(sample) == 0);
}
#else
// Reading the directory still works without search permission, but each lookup fails
static void scan_errors(void) {
    CHECK(make_dir("blocked") == 0);
    put("blocked/a", "a");
    put("blocked/b", "b");
    put("blocked/c", "c");
    CHECK(chmod("blocked", 0600) == 0);
    if (access("blocked", X_OK) != 0) {
        CHECK(run("-rfp blocked") == 1 && contains("err", " | 3 failed"));
        CHECK(!contains("err", "cannot enumerate directory"));
    }
    CHECK(chmod("blocked", 0700) == 0 && run("-rf blocked") == 0);
}

// Give each output stream a read-only descriptor to simulate a failed log write
static void output_error(void) {
    put("log", "");
    put("sample", "x");
    int status = system(CLIENT " -v sample <log >&0 2>err");
    CHECK(status >= 0 && WIFEXITED(status) && WEXITSTATUS(status) == 1);
    CHECK(contains("err", "cannot write output") && missing("sample") != 0);
    put("sample", "x");
    status = system(CLIENT " -p sample <log 2>&0");
    CHECK(status >= 0 && WIFEXITED(status) && WEXITSTATUS(status) == 1);
    CHECK(missing("sample") != 0 && remove("log") == 0);
}

// A pipe with no reader must report an error without interrupting later removals
static void closed_pipe(void) {
    int output[2];
    CHECK(pipe(output) == 0 && close(output[0]) == 0);
    put("first", "1");
    put("last", "2");
    pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        if (dup2(output[1], STDERR_FILENO) < 0) {
            _exit(2);
        }
        close(output[1]);
        execl(CLIENT, CLIENT, "-pj1", "missing", "first", "last", (char*)NULL);
        _exit(2);
    }
    close(output[1]);
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 1);
    CHECK(missing("first") && missing("last"));
}

// A lock on one name must also protect every other name for the same file
static void locked_link(void) {
    put("original", "private");
    CHECK(link("original", "alias") == 0);
    int fd = open("original", O_RDWR);
    CHECK(fd >= 0);
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    CHECK(fcntl(fd, F_SETLK, &lock) == 0);
    CHECK(run("-f alias") == 1 && missing("alias") == 0);
    lock.l_type = F_UNLCK;
    CHECK(fcntl(fd, F_SETLK, &lock) == 0);
    CHECK(flock(fd, LOCK_EX | LOCK_NB) == 0);
    CHECK(run("-f alias") == 1 && missing("alias") == 0);
    CHECK(close(fd) == 0);
    CHECK(run(missing("ALIAS") ? "-p alias ./alias" : "-p alias ALIAS") == 0);
    CHECK(missing("alias") != 0);
    check_summary("1/1 | 0 B");
    CHECK(contains("original", "private") == 1 && remove("original") == 0);
}

// Test -k when a child process releases its locks and when it ignores the request
static void locked_file(bool ignore) {
    put("locked", "unchanged");
    put("second", "data");
    int ready[2], done[2];
    CHECK(pipe(ready) == 0 && pipe(done) == 0);
    pid_t holder = fork();
    CHECK(holder >= 0);
    if (holder == 0) {
        close(ready[0]);
        alarm(15);
        close(done[1]);
        sigset_t signals;
        sigemptyset(&signals);
        sigaddset(&signals, SIGTERM);
        if (sigprocmask(SIG_BLOCK, &signals, NULL) != 0) {
            _exit(1);
        }
        int fd = open("locked", O_RDWR);
        int second = open("second", O_RDWR);
        struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
        if (fd < 0 || second < 0 || fcntl(fd, F_SETLK, &lock) < 0 ||
            fcntl(second, F_SETLK, &lock) < 0 || write(ready[1], "x", 1) != 1) {
            _exit(1);
        }
        if (ignore) {
            pause();
            _exit(2);
        }
        // Release both documents on request and stay alive until the client finishes
        int received;
        if (sigwait(&signals, &received) != 0 || received != SIGTERM) {
            _exit(3);
        }
        close(fd);
        close(second);
        char ack;
        _exit(read(done[0], &ack, 1) == 0 ? 0 : 4);
    }
    close(done[0]);
    close(ready[1]);
    char byte;
    CHECK(read(ready[0], &byte, 1) == 1);
    close(ready[0]);
    CHECK(run("-f locked") == 1 && contains("locked", "unchanged") == 1);
    CHECK(kill(holder, 0) == 0 && contains("err", "locked by PID") == 1);
    struct timespec start, end;
    CHECK(clock_gettime(CLOCK_MONOTONIC, &start) == 0);
    int result = run(ignore ? "-j2 -k locked second" : "-j2 --stop-process locked second");
    close(done[1]);
    if (result != 0) {
        kill(holder, SIGKILL);
    }
    int status = 0;
    CHECK(waitpid(holder, &status, 0) == holder);
    CHECK(clock_gettime(CLOCK_MONOTONIC, &end) == 0);
    CHECK(result == 0 && contains("err", "requested exit") == 1);
    if (ignore) {
        CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
        CHECK(contains("err", "forced exit") == 1);
        CHECK(end.tv_sec - start.tv_sec >= (end.tv_nsec < start.tv_nsec ? 3 : 2));
    } else {
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        CHECK(contains("err", "forced exit") == 0);
    }
    CHECK(missing("locked") != 0 && missing("second") != 0);
}
#endif

// Run deletion tests in a private directory next to the srm executable
#ifdef _WIN32
int wmain(void) {
#else
int main(void) {
#endif
    char dir[64];
    snprintf(dir, sizeof(dir), "test-%d", (int)getpid());
    CHECK(make_dir(dir) == 0 && chdir(dir) == 0);
    CHECK(run("-V") == 0 && contains("out", "srm 2.0\n"));
    CHECK(run("--version") == 0 && contains("out", "srm 2.0\n"));
    CHECK(run("-h") == 0 && contains("out", "srm [options] [--] PATH...") == 1);
    CHECK(contains("out", "srm -r -j 4 -p tmp/") == 1 && contains("err", "") == 0);
    CHECK(contains("out", "-k, --stop-process ") == 1 && contains("out", "\x1b") == 0);
    CHECK(run("--help") == 0 && contains("out", "--threads") == 1);
    CHECK(contains("out", "srm -rf tmp/") == 1 && contains("out", "--contents") == 0);
    CHECK(run("-f missing") == 0 && run("missing") == 1);
    CHECK(run("-fp missing") == 0);
    check_summary("0/0 | 0 B");
    put("keep", "private");
    CHECK(run("-rf keep/") == 1 && contains("keep", "private"));
    CHECK(run("-j0 keep") == 2 && run("--threads=abc keep") == 2);
    CHECK(run("-k 123 keep") == 2 && run("-K keep") == 2);
    CHECK(run("--stop-process=0 keep") == 2 && run("--bad keep") == 2);
    put("123", "numeric");
    CHECK(run("123 -k") == 2 && contains("123", "numeric"));
    CHECK(run("123 --stop-process keep") == 2 && contains("keep", "private"));
    CHECK(run("-k -- 123") == 0 && missing("123") != 0);
    overlapping_paths();
    put("answer", "n\n");
    CHECK(run("-ip keep <answer") == 0 && contains("keep", "private") == 1);
    CHECK(contains("err", "progress: 100.0% | 0/0 | 0 B | 00:00 remaining") == 1);
    CHECK(remove("answer") == 0);
    put("-f", "");
    CHECK(run("-- -f") == 0 && missing("-f") != 0);

    const char* modes[] = {"-s", "-P", "-D", "-E", "-C", "-G"};
    const int counts[] = {1, 3, 7, 3, 3, 36};
    for (size_t i = 0; i < sizeof(counts) / sizeof(counts[0]); ++i) {
        char args[64], fields[32];
        snprintf(args, sizeof(args), "%s --progress sample", modes[i]);
        snprintf(fields, sizeof(fields), "1/1 | %d B", counts[i] * 7);
        put("sample", "1234567");
        CHECK(run(args) == 0 && missing("sample") != 0);
        check_summary(fields);
        CHECK(contains("out", "") == 0);
    }

    put("a", "1");
    put("b", "22");
    CHECK(run("-Ppj2 a b") == 0);
    check_summary("2/2 | 9 B");
    put("a", "1");
    put("b", "22");
    put("c", "333");
    CHECK(run("-Cpj3 a b c") == 0);
    check_summary("3/3 | 18 B");

    FILE* large = fopen("large", "wb");
    CHECK(large != NULL);
    char block[4096] = {'x'};
    for (int i = 0; i < 49; ++i) {
        CHECK(fwrite(block, 1, sizeof(block), large) == sizeof(block));
    }
    CHECK(fclose(large) == 0);
#ifdef _WIN32
    readonly_file();
    locked_range();
#endif
    CHECK(run("-j1 -sp -E large") == 0 && missing("large") != 0);
    check_summary("1/1 | 588.00 KiB");

    CHECK(make_dir("tree") == 0 && make_dir("tree/sub") == 0);
    // Use enough names to fill several blocks, with only 96 files that need writing
    for (int i = 0; i < 1500; ++i) {
        char name[64];
        snprintf(name, sizeof(name), "tree/sub/file-%d", i);
        put(name, i < 96 ? "abc" : "");
    }
    CHECK(run("tree") == 1 && contains("tree/sub/file-0", "abc") == 1);
    CHECK(run("-r tree/sub/..") == 1 && contains("tree/sub/file-0", "abc") == 1);
#ifdef _WIN32
    HANDLE holder = CreateFileW(L"keep", GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
    CHECK(holder != INVALID_HANDLE_VALUE);
    CHECK(run("-f keep") == 1);
    CHECK(CloseHandle(holder) != 0 && contains("keep", "private") == 1);
    CHECK(CreateHardLinkA("tree/alias", "keep", NULL) != 0);
    holder = CreateFileW(L"keep", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE |
                         FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    CHECK(holder != INVALID_HANDLE_VALUE);
    CHECK(LockFile(holder, 0, 0, 1, 0) != 0);
    CHECK(run("-f tree/alias") == 1 && missing("tree/alias") == 0);
    CHECK(UnlockFile(holder, 0, 0, 1, 0) != 0 && CloseHandle(holder) != 0);
    CHECK(SetFileAttributesA("tree/sub/file-1", FILE_ATTRIBUTE_READONLY) != 0);
#else
    CHECK(link("keep", "tree/alias") == 0);
    CHECK(link("tree/sub/file-0", "tree/sub/paired") == 0);
    CHECK(symlink("..", "tree/link") == 0);
    CHECK(symlink("missing", "tree/dangling") == 0);
    CHECK(mkfifo("tree/pipe", 0600) == 0);
    CHECK(chmod("tree/sub/file-1", 0) == 0);
#endif
    CHECK(run("-rfxp --threads=4 tree") == 0 && missing("tree") != 0);
    CHECK(contains("keep", "private") == 1 && contains("err", " | 288 B | ") == 1);
    CHECK(make_dir("box") == 0 && make_dir("box/.hidden") == 0);
    put("box/.hidden/-file with spaces", "ABC");
    put("box/--", "123");
    CHECK(run("-c box") == 2 && run("--contents box") == 2);
    CHECK(contains("box/--", "123") == 1);
    CHECK(run("-rf -pj500 box") == 0 && missing("box") != 0);
    check_summary("4/4 | 6 B");
    CHECK(run("-rf box") == 0);
    CHECK(run("-j1 -v keep") == 0 && contains("out", "keep") == 1);
    CHECK(contains("err", "") == 0);
#ifndef _WIN32
    scan_errors();
    output_error();
    closed_pipe();
    put("a\nb", "a");
    put("a\\x0ab", "b");
    CHECK(run("-v 'a\nb' 'a\\x0ab'") == 0);
    CHECK(contains("out", "a\\x0ab") && contains("out", "a\\\\x0ab"));
    locked_link();
    locked_file(false);
    locked_file(true);
    CHECK(make_dir("deep") == 0 && chdir("deep") == 0);
    const char* level = "level-01234567890123456789";
    for (int i = 0; i < 170; ++i) {
        CHECK(make_dir(level) == 0 && chdir(level) == 0);
    }
    put("a\nb\tc", "data");
    for (int i = 0; i < 171; ++i) {
        CHECK(chdir("..") == 0);
    }
    CHECK(run("-rfpv deep") == 0 && missing("deep") != 0);
    CHECK(contains("out", "a\\x0ab\\x09c") == 1);
    check_summary("172/172 | 4 B");
#endif
    CHECK(remove("out") == 0 && remove("err") == 0);
    CHECK(chdir("..") == 0 && rmdir(dir) == 0);
    return 0;
}
