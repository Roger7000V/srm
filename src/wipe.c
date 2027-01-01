#include "srm.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <bcrypt.h>
#else
#include <fcntl.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/random.h>
#endif
#endif

// A pass writes the whole file once. A zero pattern length means random bytes
typedef struct {
    unsigned char len, data[4];
} Pass;

#define BYTE(x) {1, {x}}
#define RANDOM {0, {0}}
// ROTATE turns ABC into three passes using ABC, BCA and CAB
#define ROTATE(a, b, c) {3, {a, b, c}}, {3, {b, c, a}}, {3, {c, a, b}}

static const Pass simple[] = {BYTE(0)};
static const Pass openbsd[] = {BYTE(255), BYTE(0), BYTE(255)};
static const Pass doe[] = {RANDOM, RANDOM, {3, "DoE"}};
static const Pass rcmp[] = {BYTE(0), BYTE(255), {4, {'R', 'C', 'M', 'P'}}};
static const Pass dod[] = {
    BYTE(0xf6), BYTE(0), BYTE(255), RANDOM, BYTE(0), BYTE(255), RANDOM
};
static const Pass gutmann[] = {
    RANDOM, RANDOM, RANDOM, RANDOM, BYTE(0x55), BYTE(0xaa),
    ROTATE(0x92, 0x49, 0x24),
    BYTE(0x00), BYTE(0x11), BYTE(0x22), BYTE(0x33), BYTE(0x44), BYTE(0x55),
    BYTE(0x66), BYTE(0x77), BYTE(0x88), BYTE(0x99), BYTE(0xaa), BYTE(0xbb),
    BYTE(0xcc), BYTE(0xdd), BYTE(0xee), BYTE(0xff),
    ROTATE(0x92, 0x49, 0x24), ROTATE(0x6d, 0xb6, 0xdb),
    RANDOM, RANDOM, RANDOM, RANDOM,
    BYTE(0) // Keep srm's extra zero pass after the 35 Gutmann passes
};

static const Pass* pattern = simple;

// Choose the overwrite pattern and pass count for a command-line flag
void select_mode(char mode) {
    static const struct {
        char flag;
        const Pass* data;
        unsigned size;
    } modes[] = {
#define MODE(c, p) {c, p, sizeof(p) / sizeof(Pass)}
        MODE('s', simple), MODE('P', openbsd), MODE('E', doe),
        MODE('C', rcmp), MODE('D', dod), MODE('G', gutmann)
    };
    for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); ++i) {
        if (modes[i].flag == mode) {
            pattern = modes[i].data;
            opt.passes = modes[i].size;
            return;
        }
    }
}

// Fill a buffer with random bytes from the operating system
static int random_bytes(void* data, size_t size) {
#ifdef _WIN32
    if (BCryptGenRandom(NULL, data, (ULONG)size, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        return EIO;
    }
#elif defined(__APPLE__)
    arc4random_buf(data, size);
#else
    unsigned char* dest = data;
    unsigned retries = 0;
    while (size > 0) {
        ssize_t n = getrandom(dest, size, 0);
        if (n < 0 && errno == EINTR && retries < 4) {
            ++retries;
            continue;
        }
        if (n <= 0) {
            return n == 0 ? EIO : errno;
        }
        dest += n;
        size -= (size_t)n;
    }
#endif
    return 0;
}

#ifdef _MSC_VER
#define THREAD_LOCAL __declspec(thread)
#else
#define THREAD_LOCAL _Thread_local
#endif

// Make a random filename from bytes kept separately for each worker
int random_name(Char* name) {
    // Fetch enough bytes for 16 names at once to reduce calls to the operating system
    static THREAD_LOCAL unsigned char bytes[16 * RANDOM_LEN];
    static THREAD_LOCAL size_t left;
    if (left == 0) {
        int error = random_bytes(bytes, sizeof(bytes));
        if (error != 0) {
            return error;
        }
        left = sizeof(bytes);
    }
    left -= RANDOM_LEN;
    for (size_t i = 0; i < RANDOM_LEN; ++i) {
        // Five bits select one of the 32 allowed characters
        name[i] = TEXT_("abcdefghijklmnopqrstuvwxyz234567")[bytes[left + i] & 31];
    }
    name[RANDOM_LEN] = '\0';
    return 0;
}

// Write the whole block, continuing where a partial write stopped
static inline int write_block(File file, const unsigned char* data, size_t size) {
#ifndef _WIN32
    unsigned retries = 0;
#endif
    while (size > 0) {
#ifdef _WIN32
        DWORD n;
        if (WriteFile(file, data, (DWORD)size, &n, NULL) == 0) {
            return GetLastError() == ERROR_DISK_FULL ? ENOSPC : EIO;
        }
#else
        ssize_t n = write(file, data, size);
        if (n < 0 && errno == EINTR && retries < 4) {
            ++retries;
            continue;
        }
        if (n < 0) {
            return errno;
        }
#endif
        if (n == 0) {
            return EIO;
        }
        advance((uint64_t)n);
        data += n;
        size -= (size_t)n;
    }
    return 0;
}

static size_t capacity;
static size_t shared;

// Fill a buffer by repeatedly doubling the pattern already copied
static void fill(unsigned char* buffer, const Pass* p, size_t size) {
    if (p->len == 1) {
        memset(buffer, p->data[0], size);
    } else {
        memcpy(buffer, p->data, p->len);
        for (size_t n = p->len; n < size; n *= 2) {
            memcpy(buffer + n, buffer, n < size - n ? n : size - n);
        }
    }
}

// Share fixed patterns when possible and give each worker its own buffer otherwise
unsigned char* make_buffers(uint64_t largest, size_t workers, size_t* stride) {
    // Blocks end on a complete pattern so the next block starts with the right byte
    size_t limit = opt.passes == 1 ? 1536u * 1024u : 192u * 1024u;
    if (workers > 1 && (pattern == dod || pattern == gutmann)) {
        limit = 96u * 1024u;
    }
    size_t bytes = largest < limit ? (size_t)largest : limit;
    capacity = (bytes + 63) & ~(size_t)63;
    if (pattern == simple) {
        shared = 1;
    } else if (pattern == openbsd && workers >= 2) {
        shared = 2;
    } else if (pattern == rcmp && workers >= 3) {
        shared = 3;
    } else {
        shared = 0;
        *stride = capacity;
        return calloc(workers > 0 ? workers : 1, capacity);
    }
    *stride = 0;
    unsigned char* data = calloc(shared, capacity);
    if (data != NULL) {
        for (size_t i = 0; i < shared; ++i) {
            if (pattern[i].data[0] != 0) {
                fill(data + i * capacity, &pattern[i], capacity);
            }
        }
    }
    return data;
}

// Write each pass across the entire file, one block at a time
int wipe(File file, uint64_t size, unsigned char* buffer) {
    size_t block = size < capacity ? (size_t)size : capacity;
    for (unsigned i = 0; i < opt.passes && size > 0; ++i) {
        const Pass* p = &pattern[i];
        unsigned char* data = buffer;
        if (shared != 0) {
            // OpenBSD repeats its first pattern on the third pass
            data += (i < shared ? i : 0) * capacity;
        } else if (p->len != 0) {
            fill(data, p, block);
        }
        for (uint64_t left = size; left > 0;) {
            size_t n = left < block ? (size_t)left : block;
            int error = p->len == 0 ? random_bytes(data, n) : 0;
            if (error == 0) {
                error = write_block(file, data, n);
            }
            if (error != 0) {
                return error;
            }
            left -= n;
        }
        // Flush each pass before the next one starts writing at byte zero
#ifdef _WIN32
        LARGE_INTEGER zero = {0};
        if (FlushFileBuffers(file) == 0 || SetFilePointerEx(file, zero, NULL, FILE_BEGIN) == 0) {
            return EIO;
        }
#else
#ifdef __APPLE__
        if (fcntl(file, F_FULLFSYNC) < 0 && fsync(file) < 0) {
#else
        if (fdatasync(file) < 0) {
#endif
            return errno;
        }
        if (i + 1 < opt.passes && lseek(file, 0, SEEK_SET) < 0) {
            return errno;
        }
#endif
    }
    return 0;
}
