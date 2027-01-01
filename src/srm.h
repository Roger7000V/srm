#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef _WIN32
#include <windows.h>
typedef wchar_t Char;
typedef HANDLE File;
#define TEXT_(s) L##s
#define path_len wcslen
#define path_ncmp wcsncmp
#define SEPARATOR L'\\'
#else
typedef char Char;
typedef int File;
#define TEXT_(s) s
#define path_len strlen
#define path_ncmp strncmp
#define SEPARATOR '/'
#endif

// Removal returns 0 on success, -1 if only the name was removed, or a positive error code
enum { UNLINKED_ONLY = -1 };
enum { REGULAR, SHARED, LINK, DIRECTORY, DECLINED };

// Each Item records what a path pointed to during the scan
typedef struct Item {
    uint64_t volume, id, size;
#ifdef _WIN32
    size_t len;
#else
    // NULL means the user supplied this path directly
    const struct Item* parent;
    uint32_t depth;
#endif
    uint16_t units;
    uint8_t kind;
    bool readonly;
    // Store the name right after the fixed fields so short names use less memory
    Char path[];
} Item;

typedef struct {
    const Item* dir;
    File handle;
} Parent;

#ifndef _WIN32
const Item** path_parts(const Item* item, const Item** local, size_t count);
#endif

typedef struct {
    unsigned threads, passes;
    bool recursive, force, interactive, one_fs, verbose, progress, stop;
} Options;

extern Options opt;

int collect(const Parent* parent, const Char* name);
int inspect(Item* item, const Parent* parent);
bool same_name(const Item* root, const Item* item);
int children(const Item* dir, Parent* cursor);
int sunlink(const Item* item, unsigned char* buffer, Parent* cursor);
void report(const char* message, const Item* item, unsigned pid);
void advance(uint64_t bytes);

// Stride is the byte distance between worker buffers. Zero means workers share the same data
unsigned char* make_buffers(uint64_t largest, size_t workers, size_t* stride);
void select_mode(char mode);
enum { RANDOM_LEN = 16 };
int random_name(Char* name);
int wipe(File file, uint64_t size, unsigned char* buffer);
