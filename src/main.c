#include "srm.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <io.h>
#include <locale.h>
#include <process.h>
typedef HANDLE Thread;
static SRWLOCK mutex = SRWLOCK_INIT;
#define lock() AcquireSRWLockExclusive(&mutex)
#define unlock() ReleaseSRWLockExclusive(&mutex)
#else
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>
typedef pthread_t Thread;
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
#define lock() pthread_mutex_lock(&mutex)
#define unlock() pthread_mutex_unlock(&mutex)
static atomic_int requested;
static _Atomic uint64_t written;

// Save a request to show progress when the worker can safely print it
static void request_progress(int signal_number) {
    requested = signal_number;
}
#endif

// Add new blocks instead of moving old ones, so parent pointers stay valid
typedef struct Block {
    struct Block* next;
    size_t used;
    unsigned char data[];
} Block;

// Only command-line paths can occur again inside another requested directory
typedef struct {
    Item* item;
    size_t deferred;
} Root;

// A directory waits for its subdirectories and hard links before it can be removed
typedef struct {
    Item* item;
    size_t parent, pending;
} Deferred;

typedef struct {
    size_t index, depth;
} Link;

Options opt = {.passes = 1};
static struct {
    Block* head;
    Block* tail;
    Block* current;
    Root* roots;
    Deferred* deferred;
    size_t slots, scanning, links;
    size_t available, offset, count, capacity, serial, remaining, done, failed;
    int columns;
    bool terminal;
    double fraction, rate;
    uint64_t largest, last_update;
#ifdef _WIN32
    uint64_t written;
#endif
} plan;

// Return the terminal width in columns, or 80 if unknown
static int terminal_width(FILE* stream) {
#ifdef _WIN32
    HANDLE handle = GetStdHandle(stream == stderr ? STD_ERROR_HANDLE : STD_OUTPUT_HANDLE);
    CONSOLE_SCREEN_BUFFER_INFO info;
    if (GetConsoleScreenBufferInfo(handle, &info) != 0) {
        return info.srWindow.Right - info.srWindow.Left + 1;
    }
#else
    struct winsize size;
    if (ioctl(fileno(stream), TIOCGWINSZ, &size) == 0 && size.ws_col != 0) {
        return size.ws_col;
    }
#endif
    return 80;
}

// Show examples and options, adjusting the layout to fit the terminal
static void help(void) {
    static const struct {
        const char* label;
        const char* note;
    } rows[] = {
        {"Examples", NULL},
        {"srm -i notes.txt", "Ask before deleting a file"},
        {"srm -r -j 4 -p tmp/", "Show progress with four threads"},
        {"srm -rf tmp/", "Remove the tree without prompts"},
        {"srm -i -- -draft", "Treat -draft as a filename"},
        {"Options", NULL},
        {"-i, --interactive", "Ask before each removal"},
        {"-f, --force", "Skip prompts and missing paths"},
        {"-r, -R, --recursive", "Remove directory trees"},
        {"-x, --one-file-system", "Stay on the starting volume"},
        {"-j, --threads N", "1-1024 workers (default 1/CPU)"},
        {"-p, --progress", "Auto in terminal, summary in log"},
        {"-k, --stop-process", "Ask apps holding locks to quit"},
        {"", "May force quit in 2s. Save first"},
        {"-v, --verbose", "List paths (-vv adds progress)"},
        {"-s, --simple", "Write zeros once (default)"},
        {"-P, --openbsd", "Write FF, 00, then FF"},
        {"-D, --dod", "Use seven passes"},
        {"-E, --doe", "Use three passes ending in DoE"},
        {"-C, --rcmp", "Use three passes ending in RCMP"},
        {"-G, --gutmann", "Use 35 passes, then write zeros"},
        {"-d, --directory", "Ignored for rm compatibility"},
        {"-h, --help", "Show this help"},
        {"-V, --version", "Show the version"}
    };

    int width = terminal_width(stdout);
    puts("Overwrite and permanently delete files.\n"
         "Locked files are skipped by default.\n\nUsage");
    puts(width < 30 ? "    srm PATH..." : "    srm [options] [--] PATH...");
    const char* layout = width < 60 ? "    %s\n        %s\n" : "    %-24s%s\n";
    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); ++i) {
        if (rows[i].note == NULL) {
            printf("\n%s\n", rows[i].label);
        } else if (width < 60 && rows[i].label[0] == '\0') {
            printf("        %s\n", rows[i].note);
        } else {
            printf(layout, rows[i].label, rows[i].note);
        }
    }
}

// Move paths to the front of argv and return their count, 0 for help or version, or -1 on error
static int parse(int argc, Char** argv) {
    static const struct {
        const Char* name;
        Char flag;
    } names[] = {
        {TEXT_("threads"), 'j'}, {TEXT_("progress"), 'p'}, {TEXT_("stop-process"), 'k'},
        {TEXT_("recursive"), 'r'}, {TEXT_("one-file-system"), 'x'}, {TEXT_("directory"), 'd'},
        {TEXT_("interactive"), 'i'}, {TEXT_("force"), 'f'}, {TEXT_("simple"), 's'},
        {TEXT_("openbsd"), 'P'}, {TEXT_("dod"), 'D'}, {TEXT_("doe"), 'E'},
        {TEXT_("rcmp"), 'C'}, {TEXT_("gutmann"), 'G'}, {TEXT_("verbose"), 'v'},
        {TEXT_("help"), 'h'}, {TEXT_("version"), 'V'}
    };
    int paths = 0;
    bool literal = false, numeric = false;
    for (int i = 1; i < argc; ++i) {
        const Char* arg = argv[i];
        if (literal || arg[0] != '-' || arg[1] == '\0') {
            // A later -k also makes a numeric name look like a process ID
            if (!literal && arg[0] >= '0' && arg[0] <= '9') {
                const Char* end = arg;
                while (*end >= '0' && *end <= '9') {
                    ++end;
                }
                numeric = numeric || *end == '\0';
            }
            argv[paths] = argv[i];
            ++paths;
            continue;
        }
        Char flag = arg[1];
        arg += 2;
        const Char* value = NULL;
        // After --, even -f is a filename
        if (flag == '-') {
            if (*arg == '\0') {
                literal = true;
                continue;
            }
            flag = '\0';
            for (size_t k = 0; k < sizeof(names) / sizeof(names[0]); ++k) {
                size_t n = path_len(names[k].name);
                if (path_ncmp(arg, names[k].name, n) == 0 &&
                    (arg[n] == '\0' || arg[n] == '=')) {
                    flag = names[k].flag;
                    arg += n;
                    if (*arg == '=') {
                        value = arg + 1;
                    }
                    break;
                }
            }
            if (flag == '\0' || (value != NULL && flag != 'j')) {
                return -1;
            }
        }
        // Read grouped flags one at a time, so -rfv means -r -f -v
        while (true) {
            if (flag == 'j') {
                // Accept -j4, -j 4 and --threads=4
                if (value == NULL && *arg != '\0') {
                    value = arg;
                } else if (value == NULL && i + 1 < argc) {
                    ++i;
                    value = argv[i];
                }
                if (value == NULL) {
                    return -1;
                }
                unsigned number = 0;
                while (*value != '\0') {
                    unsigned digit = (unsigned)*value - '0';
                    // Check the limit before multiplying to avoid overflow
                    if (digit > 9 || number > (1024u - digit) / 10) {
                        return -1;
                    }
                    number = number * 10 + digit;
                    ++value;
                }
                if (number == 0) {
                    return -1;
                }
                opt.threads = number;
                break;
            }
            switch (flag) {
            case 'h': help(); return 0;
            case 'V': puts("srm 2.0"); return 0;
            case 'd': break;
            case 'i': opt.interactive = true; opt.force = false; break;
            case 'f': opt.force = true; opt.interactive = false; break;
            case 'r':
            case 'R': opt.recursive = true; break;
            case 'k': opt.stop = true; break;
            case 'x': opt.one_fs = true; break;
            case 'p': opt.progress = true; break;
            case 'v':
                opt.progress = opt.progress || opt.verbose;
                opt.verbose = true;
                break;
            case 's':
            case 'P':
            case 'D':
            case 'E':
            case 'C':
            case 'G': select_mode((char)flag); break;
            default: return -1;
            }
            if (*arg == '\0') {
                break;
            }
            flag = *arg;
            ++arg;
        }
    }
    return paths == 0 || (opt.stop && numeric) ? -1 : paths;
}

#ifndef _WIN32
// Follow parent pointers to build a list of names from the top directory down
const Item** path_parts(const Item* item, const Item** local, size_t count) {
    size_t n = item->depth;
    const Item** parts = n <= count ? local : malloc(n * sizeof(*parts));
    if (parts != NULL) {
        while (n > 0) {
            --n;
            parts[n] = item;
            item = item->parent;
        }
    }
    return parts;
}
#endif

// Print a path on one line, escaping control bytes on Linux and macOS
static void print_path(FILE* stream, const Item* item) {
#ifdef _WIN32
    fprintf(stream, "%ls\n", item->path);
#else
    const Item* local[64];
    const Item** parts = path_parts(item, local, 64);
    if (parts == NULL) {
        fputs("[path unavailable]\n", stream);
        return;
    }
    for (size_t i = 0; i < item->depth; ++i) {
        if (i != 0) {
            fputc('/', stream);
        }
        const unsigned char* start = (const unsigned char*)parts[i]->path;
        const unsigned char* p = start;
        while (*p != 0) {
            if (*p < 32 || *p == 127 || *p == '\\') {
                fwrite(start, 1, (size_t)(p - start), stream);
                if (*p == '\\') {
                    fputs("\\\\", stream);
                } else {
                    fprintf(stream, "\\x%02x", (unsigned)*p);
                }
                start = p + 1;
            }
            ++p;
        }
        fwrite(start, 1, (size_t)(p - start), stream);
    }
    if (parts != local) {
        free(parts);
    }
    fputc('\n', stream);
#endif
}

// Clear the progress line before printing a message
static inline void clear_progress(void) {
    if (plan.columns > 0) {
        fprintf(stderr, "\r%*s\r", plan.columns, "");
        plan.columns = 0;
    }
}

// Print a message and path without mixing output from different workers
void report(const char* message, const Item* item, unsigned pid) {
    lock();
    clear_progress();
    fprintf(stderr, "%s ", message);
    if (pid != 0) {
        fprintf(stderr, "%u ", pid);
    }
    print_path(stderr, item);
    unlock();
}

// Check for a path separator, including either slash on Windows
static inline bool separator(Char c) {
    return c == SEPARATOR || c == '/';
}

// Find a matching argument or an empty slot, keeping separate names for hard links
static Root* find_root(const Item* item) {
    size_t i = item->id % plan.slots;
    while (plan.roots[i].item != NULL) {
        const Item* root = plan.roots[i].item;
        if (root->id == item->id && root->volume == item->volume &&
            ((item->kind != SHARED && item->kind != LINK) || same_name(root, item))) {
            break;
        }
        i = (i + 1) % plan.slots;
    }
    return &plan.roots[i];
}

// A skipped child must stay in its directory, so keep each ancestor too
static void keep_directory(size_t i) {
    while (i != SIZE_MAX && plan.deferred[i].item != NULL) {
        plan.deferred[i].item = NULL;
        --plan.count;
        i = plan.deferred[i].parent;
    }
}

// Attach a subdirectory or hard link even if it appeared before its parent in argv
static void attach(size_t child, size_t parent) {
    if (plan.deferred[child].item == NULL) {
        keep_directory(parent);
    } else if (plan.deferred[child].parent == SIZE_MAX) {
        plan.deferred[child].parent = parent;
        ++plan.deferred[parent].pending;
    }
}

// Check one path and add it to the removal plan if accepted
static int add_path(const Parent* source, const Char* name) {
    const Item* parent = source == NULL ? NULL : source->dir;
    size_t n = path_len(name);
    size_t start = 0;
    if (parent == NULL) {
        // Ignore trailing slashes so a path like folder/../ is still rejected
        while (n > 0 && separator(name[n - 1])) {
            --n;
        }
        size_t base = n;
        while (base > 0 && !separator(name[base - 1])) {
            --base;
        }
        if (n == 0 || (n - base == 1 && name[base] == '.') ||
            (n - base == 2 && name[base] == '.' && name[base + 1] == '.')) {
            fputs("error: refusing an empty path, root, . or ..\n", stderr);
            return EINVAL;
        }
    }
#ifdef _WIN32
    if (parent != NULL) {
        start = parent->len + 1;
    }
#endif
    // Round up to a multiple of eight so the next record's 64-bit fields line up
    size_t limit = (UINT16_MAX * 8u - sizeof(Item)) / sizeof(Char);
    if (start >= limit || n >= limit - start) {
        fputs("error: path too long\n", stderr);
        return ENAMETOOLONG;
    }
    size_t bytes = offsetof(Item, path) + (start + n + 1) * sizeof(Char);
    bytes = (bytes + 7) & ~(size_t)7;
    if (bytes > plan.available) {
        // Reserve 64 KiB for many paths at once, or more if a single record needs it
        size_t capacity = bytes < 65536 ? 65536 : bytes;
        Block* block = malloc(sizeof(Block) + capacity);
        if (block == NULL) {
            return ENOMEM;
        }
        block->next = NULL;
        block->used = 0;
        if (plan.tail == NULL) {
            plan.head = block;
        } else {
            plan.tail->next = block;
        }
        plan.tail = block;
        plan.available = capacity;
    }
    // Skipped files leave their space free for the next entry
    Item* item = (Item*)(plan.tail->data + plan.tail->used);
    item->units = (uint16_t)(bytes / 8);
#ifdef _WIN32
    if (parent != NULL) {
        memcpy(item->path, parent->path, parent->len * sizeof(Char));
        item->path[parent->len] = SEPARATOR;
    }
    item->len = start + n;
#else
    item->parent = parent;
    item->depth = parent == NULL ? 1 : parent->depth + 1;
#endif
    memcpy(item->path + start, name, n * sizeof(Char));
    item->path[start + n] = '\0';

    int error = inspect(item, source);
    // A trailing slash requires a directory. Never follow a link to satisfy it
    if (error == 0 && name[n] != '\0' && item->kind != DIRECTORY) {
        error = ENOTDIR;
    }
    if (error != 0) {
        if (error == ENOENT && opt.force) {
            error = 0;
        } else {
            fprintf(stderr, "error: %s ", strerror(error));
            print_path(stderr, item);
        }
        return error;
    }
    if (parent != NULL && opt.one_fs && item->volume != parent->volume) {
        report("warn: skipping another volume", item, 0);
        keep_directory(plan.scanning);
        return 0;
    }
    if (item->kind == DIRECTORY && !opt.recursive) {
        report("error: directory requires -r", item, 0);
        return EISDIR;
    }
    Root* root = plan.roots == NULL ? NULL : find_root(item);
    if (root != NULL && root->item != NULL) {
        if (parent != NULL) {
            if (root->item->kind == DECLINED) {
                keep_directory(plan.scanning);
            } else if (root->deferred != SIZE_MAX) {
                attach(root->deferred, plan.scanning);
            }
        }
        return 0;
    }
    if (root != NULL && parent == NULL) {
        root->item = item;
        root->deferred = SIZE_MAX;
    }
    if (opt.interactive || (item->readonly && !opt.force)) {
        report(item->readonly ? "Remove write-protected file? [y/N]" : "Remove? [y/N]", item, 0);
        // Discard the rest of this line before the next prompt
        int answer = getchar();
        int c = answer;
        while (c != '\n' && c != EOF) {
            c = getchar();
        }
        if (answer != 'y' && answer != 'Y') {
            if (parent != NULL) {
                keep_directory(plan.scanning);
                return 0;
            }
            // Remember the answer if a directory scan finds this name again
            item->kind = DECLINED;
        }
    }
    plan.tail->used += bytes;
    plan.available -= bytes;
    if (item->kind == DECLINED) {
        return 0;
    }
    // With multiple arguments a path like link/file may still need link for access
    bool defer_link = item->kind == LINK && plan.slots != 0;
    if (item->kind == DIRECTORY || item->kind == SHARED || defer_link) {
        plan.links += defer_link;
        if (plan.serial == plan.capacity) {
            if (plan.capacity > SIZE_MAX / 2 / sizeof(Deferred)) {
                return ENOMEM;
            }
            size_t capacity = plan.capacity == 0 ? 32 : plan.capacity * 2;
            Deferred* items = realloc(plan.deferred, capacity * sizeof(*items));
            if (items == NULL) {
                return ENOMEM;
            }
            plan.deferred = items;
            plan.capacity = capacity;
        }
        plan.deferred[plan.serial] = (Deferred){item, SIZE_MAX, 0};
        if (parent != NULL) {
            attach(plan.serial, plan.scanning);
        } else if (root != NULL) {
            root->deferred = plan.serial;
        }
        ++plan.serial;
    } else {
        ++plan.remaining;
    }
    ++plan.count;
    if (item->size > plan.largest) {
        plan.largest = item->size;
    }
    return 0;
}

// Count each failed path once and continue scanning its siblings unless memory ran out
int collect(const Parent* source, const Char* name) {
    int error = add_path(source, name);
    if (error != 0 && error != ENOMEM) {
        ++plan.failed;
        if (source != NULL) {
            keep_directory(plan.scanning);
        }
        return 0;
    }
    return error;
}

// Show bytes written, completed paths and estimated time left
static void draw_progress(uint64_t bytes, bool final) {
    static const char* const units[] = {"B", "KiB", "MiB", "GiB", "TiB", "PiB", "EiB"};
    double size = (double)bytes;
    unsigned unit = 0;
    while (size >= 1024) {
        size /= 1024;
        ++unit;
    }

    char eta[24] = "--:--";
    if (final || plan.rate > 0) {
        double left = final ? 0 : (1 - plan.fraction) / plan.rate;
        if (left >= 0 && left < UINT32_MAX) {
            unsigned seconds = (unsigned)left;
            if (seconds < left || (!final && seconds == 0)) {
                ++seconds;
            }
            if (seconds >= 3600) {
                snprintf(eta, sizeof(eta), "%02u:%02u:%02u",
                         seconds / 3600, seconds / 60 % 60, seconds % 60);
            } else {
                snprintf(eta, sizeof(eta), "%02u:%02u", seconds / 60, seconds % 60);
            }
        }
    }

    // Show 100% only after the final removal attempt
    double pct = plan.fraction * 100;
    if (!final && pct > 99.9) {
        pct = 99.9;
    }
    char line[128], failed[40] = "";
    int n = snprintf(line, sizeof(line), "progress: %.1f%% | %zu/%zu | %.*f %s | %s remaining",
                     pct, plan.done, plan.count, unit == 0 ? 0 : 2, size, units[unit], eta);
    if (n < 0 || n >= (int)sizeof(line)) {
        return;
    }
    int extra = 0;
    if (plan.failed != 0) {
        extra = snprintf(failed, sizeof(failed), " | %zu failed", plan.failed);
    }
    if (!plan.terminal) {
        fprintf(stderr, "%s%s\n", line, failed);
        return;
    }

    // Drop whole fields to keep the progress line from wrapping
    int width = terminal_width(stderr) - 1;
    if (width < 4) {
        return;
    }
    if (extra + 4 > width) {
        failed[0] = '\0';
        extra = 0;
    }
    if (n + extra > width) {
        n = width - extra + 1;
        while (n > 0 && line[n] != '|') {
            --n;
        }
        if (n == 0) {
            n = snprintf(line, sizeof(line), "%.0f%%", !final && pct > 99 ? 99.0 : pct);
        } else {
            --n;
            line[n] = '\0';
        }
    }
    n += extra;
    int previous = plan.columns < width ? plan.columns : width;
    fprintf(stderr, "\r%s%s%*s%s", line, failed, previous > n ? previous - n : 0, "",
            final ? "\n" : "");
    plan.columns = final ? 0 : n;
    fflush(stderr);
}

// Estimate the time left and decide when to refresh the display
static void progress(bool final) {
    bool force = final;
#ifndef _WIN32
    if (requested != 0) {
        requested = 0;
        force = true;
    }
#endif
    if (!force && !plan.terminal) {
        return;
    }
#ifdef _WIN32
    uint64_t now = GetTickCount64();
#else
    struct timespec ts;
    uint64_t now = 0;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        now = (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
    }
#endif
    // Wait 200 milliseconds between automatic updates to limit redraws to five per second
    if (!force && now < plan.last_update + 200) {
        return;
    }
#ifdef _WIN32
    uint64_t bytes = plan.written;
#else
    uint64_t bytes = atomic_load_explicit(&written, memory_order_relaxed);
#endif
    // Track a single file by bytes written and a batch by paths processed
    double fraction = (double)plan.done / (double)plan.count;
    if (!final && plan.count == 1 && plan.largest > 0) {
        fraction = (double)bytes / ((double)plan.largest * opt.passes);
    }
    // Average the rate over recent updates to smooth out short bursts
    if (!final && plan.last_update != 0 && now > plan.last_update) {
        double elapsed = (double)(now - plan.last_update) / 1000;
        double history = plan.rate > 0 ? 2 : 0;
        plan.rate = (history * plan.rate + (fraction - plan.fraction)) / (history + elapsed);
    }
    plan.fraction = fraction;
    plan.last_update = now;
    draw_progress(bytes, final);
}

// Count the bytes written so far
void advance(uint64_t bytes) {
#ifdef _WIN32
    if (!opt.progress) {
        return;
    }
    lock();
    plan.written += bytes;
#else
    // Count quiet writes too, in case the user requests a progress report later
    atomic_fetch_add_explicit(&written, bytes, memory_order_relaxed);
    if (!plan.terminal && requested == 0) {
        return;
    }
    lock();
#endif
    progress(false);
    unlock();
}

// Close the folder a worker kept open between files
static inline void close_cursor(Parent* cursor) {
#ifdef _WIN32
    (void)cursor;
#else
    if (cursor->dir != NULL) {
        close(cursor->handle);
        cursor->dir = NULL;
    }
#endif
}

// Record whether one removal attempt succeeded or failed
static void finish(const Item* item, int error) {
    ++plan.done;
    if (error != 0 && error != UNLINKED_ONLY) {
        clear_progress();
        ++plan.failed;
        fprintf(stderr, "error: %s ", strerror(error));
        print_path(stderr, item);
    } else if (opt.verbose) {
        clear_progress();
        if (error == UNLINKED_ONLY) {
            fputs("warn: unlinked without overwriting shared data ", stderr);
            print_path(stderr, item);
        }
        print_path(stdout, item);
    }
    if (item->size == 0 && plan.done < plan.count) {
        progress(false);
    }
}

// Take files and links from the shared plan until no work remains
#ifdef _WIN32
static unsigned __stdcall worker(void* buffer) {
#else
static void* worker(void* buffer) {
#endif
    Parent cursor = {0};
    lock();
    while (plan.remaining > 0) {
        while (plan.offset == plan.current->used) {
            plan.current = plan.current->next;
            plan.offset = 0;
        }
        const Item* item = (const Item*)(plan.current->data + plan.offset);
        plan.offset += (size_t)item->units * 8;
        if (item->kind == REGULAR || (item->kind == LINK && plan.links == 0)) {
            // Let other workers take files while this one waits for the disk
            --plan.remaining;
            unlock();
            int error = sunlink(item, buffer, &cursor);
            lock();
            finish(item, error);
        }
    }
    unlock();
    close_cursor(&cursor);
#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}

// Count directory levels without counting extra slashes or a leading ./
static size_t path_depth(const Char* path, size_t depth) {
    while (*path != '\0') {
        while (separator(*path)) {
            ++path;
        }
        const Char* start = path;
        while (*path != '\0' && !separator(*path)) {
            ++path;
        }
        if (path == start || (path - start == 1 && *start == '.')) {
            continue;
        }
        if (path - start == 2 && start[0] == '.' && start[1] == '.') {
            if (depth > 0) {
                --depth;
            }
        } else {
            ++depth;
        }
    }
    return depth;
}

// Compare absolute and relative arguments from the same starting point
static size_t link_depth(const Item* item) {
#ifdef _WIN32
    wchar_t path[32768];
    DWORD n = GetFullPathNameW(item->path, 32768, path, NULL);
    return path_depth(n > 0 && n < 32768 ? path : item->path, 0);
#else
    static size_t cwd = SIZE_MAX;
    if (cwd == SIZE_MAX) {
        char* path = getcwd(NULL, 0);
        cwd = path == NULL ? 0 : path_depth(path, 0);
        free(path);
    }
    size_t children = item->depth - 1;
    while (item->parent != NULL) {
        item = item->parent;
    }
    return children + path_depth(item->path, item->path[0] == '/' ? 0 : cwd);
#endif
}

// Remove link/child before link, even if link was given as an absolute path
static int deeper_first(const void* left, const void* right) {
    const Link* a = left;
    const Link* b = right;
    return (a->depth < b->depth) - (a->depth > b->depth);
}

// Remove an item, then walk up to any parents whose last child just finished
static void remove_chain(size_t index, unsigned char* buffer, Parent* cursor) {
    while (index != SIZE_MAX) {
        Deferred* entry = &plan.deferred[index];
        if (entry->item == NULL || entry->pending != 0) {
            break;
        }
        finish(entry->item, sunlink(entry->item, buffer, cursor));
        entry->item = NULL;
        index = entry->parent;
        if (index != SIZE_MAX) {
            --plan.deferred[index].pending;
        }
    }
}

// Run workers, wait for them, then handle directories and files with multiple names
static void execute(bool single_root) {
    plan.current = plan.head;
    size_t count = plan.remaining < opt.threads ? plan.remaining : opt.threads;
    // Extra workers mostly wait on each other when removing empty files from one folder
    if (single_root && plan.serial == 1 && plan.largest == 0 && count > 2) {
        count = 2;
    }
#ifndef _WIN32
    // A file descriptor is a number for an open file, directory or process
    struct rlimit limit;
    if (getrlimit(RLIMIT_NOFILE, &limit) == 0) {
        // Leave eight slots for other uses. Each worker needs two, plus one more with -k
        rlim_t slots = limit.rlim_cur > 8 ? (limit.rlim_cur - 8) / (opt.stop ? 3 : 2) : 1;
        if (count > slots) {
            count = slots > 0 ? (size_t)slots : 1;
            fprintf(stderr, "warn: file descriptor limit allows %zu workers\n", count);
        }
    }
#endif
    size_t stride = 0;
    unsigned char* buffers = plan.largest == 0 ? NULL : make_buffers(plan.largest, count, &stride);
    Link* links = plan.links == 0 ? NULL : calloc(plan.links, sizeof(*links));
    if ((plan.largest > 0 && buffers == NULL) || (plan.links > 0 && links == NULL)) {
        free(buffers);
        free(links);
        fputs("error: insufficient memory, no files processed\n", stderr);
        ++plan.failed;
        return;
    }
    // The main thread counts as a worker, so four workers need three new threads
    size_t started = 0;
    Thread* threads = count > 1 ? calloc(count - 1, sizeof(Thread)) : NULL;
    if (plan.terminal) {
        progress(false);
    }
    while (threads != NULL && started + 1 < count) {
        lock();
        bool drained = plan.remaining == 0;
        unlock();
        if (drained) {
            count = started + 1;
            break;
        }
        void* buffer = stride == 0 ? buffers : buffers + (started + 1) * stride;
#ifdef _WIN32
        threads[started] = (HANDLE)_beginthreadex(NULL, 0, worker, buffer, 0, NULL);
        if (threads[started] == NULL) {
#else
        if (pthread_create(&threads[started], NULL, worker, buffer) != 0) {
#endif
            break;
        }
        ++started;
    }
    if (started + 1 < count) {
        lock();
        clear_progress();
        fputs("warn: fewer workers available than requested\n", stderr);
        unlock();
    }
    if (count > 0) {
        worker(buffers);
    }
    for (size_t i = 0; i < started; ++i) {
#ifdef _WIN32
        if (WaitForSingleObject(threads[i], INFINITE) != WAIT_OBJECT_0) {
#else
        if (pthread_join(threads[i], NULL) != 0) {
#endif
            lock();
            clear_progress();
            fputs("error: worker join failed\n", stderr);
            unlock();
            exit(EXIT_FAILURE);
        }
#ifdef _WIN32
        CloseHandle(threads[i]);
#endif
    }
    free(threads);

    Parent cursor = {0};
    size_t n = 0;
    for (size_t i = plan.serial; i > 0; --i) {
        const Item* item = plan.deferred[i - 1].item;
        if (item != NULL && item->kind == LINK) {
            links[n++] = (Link){i - 1, link_depth(item)};
        } else {
            remove_chain(i - 1, buffers, &cursor);
        }
    }
    if (n > 1) {
        qsort(links, n, sizeof(*links), deeper_first);
    }
    for (size_t i = 0; i < n; ++i) {
        remove_chain(links[i].index, buffers, &cursor);
    }
    close_cursor(&cursor);
    free(links);
    free(buffers);
    if (opt.progress) {
        progress(true);
    }
}

// Run the removal plan and return 0 for success, 1 for a processing error or 2 for bad arguments
#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
    setlocale(LC_CTYPE, ".UTF8");
    plan.terminal = _isatty(_fileno(stderr)) != 0;
    opt.threads = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    if (opt.threads == 0) {
        opt.threads = 1;
    }
#else
int main(int argc, char** argv) {
    // A closed log pipe should report a write error and let the batch finish
    signal(SIGPIPE, SIG_IGN);
    signal(SIGUSR2, request_progress);
#ifdef SIGINFO
    signal(SIGINFO, request_progress);
#endif
    plan.terminal = isatty(STDERR_FILENO) != 0;
    long cores = sysconf(_SC_NPROCESSORS_ONLN);
    opt.threads = cores > 0 ? (unsigned)cores : 1;
#endif
    opt.progress = plan.terminal;
    int paths = parse(argc, argv);
    if (paths < 0) {
        fputs("error: invalid arguments, see srm --help\n", stderr);
        return 2;
    }
    int error = 0;
    if (paths > 1) {
        plan.slots = 2 * (size_t)paths + 1;
        plan.roots = calloc(plan.slots, sizeof(*plan.roots));
        if (plan.roots == NULL) {
            error = ENOMEM;
        }
    }
    for (int i = 0; i < paths && error != ENOMEM; ++i) {
        error = collect(NULL, argv[i]);
    }
    Parent cursor = {0};
    // Add new folders to the end of this list instead of calling children() recursively
    for (size_t i = 0; i < plan.serial && error != ENOMEM; ++i) {
        const Item* item = plan.deferred[i].item;
        if (item != NULL && item->kind == DIRECTORY) {
            plan.scanning = i;
            error = children(item, &cursor);
            if (error != 0 && error != ENOMEM) {
                ++plan.failed;
                keep_directory(i);
                report("error: cannot enumerate directory", item, 0);
            }
        }
    }
    close_cursor(&cursor);
    free(plan.roots);
    if (error == ENOMEM) {
        ++plan.failed;
        fputs("error: insufficient memory, no files processed\n", stderr);
    } else if (plan.count > 0) {
        execute(paths == 1);
    } else if (paths > 0 && opt.progress) {
        // No work remains when every path was skipped. Help and version have no paths
        plan.fraction = 1;
        draw_progress(0, true);
    }
    while (plan.head != NULL) {
        Block* block = plan.head;
        plan.head = block->next;
        free(block);
    }
    free(plan.deferred);
    // A buffered write may first report an error when the last line is flushed
    if ((paths == 0 || opt.verbose) && (fflush(stdout) != 0 || ferror(stdout))) {
        fputs("error: cannot write output\n", stderr);
        return 1;
    }
    if (fflush(stderr) != 0 || ferror(stderr)) {
        return 1;
    }
    return plan.failed == 0 ? 0 : 1;
}
