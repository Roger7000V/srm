#include "srm.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef __APPLE__
#include <libproc.h>
#include <strings.h>
#else
#include <sys/syscall.h>
#endif

// Compare the device and its file number (inode) to detect a replacement at the same path
static inline bool matches(const Item* item, const struct stat* st) {
    return item->id == (uint64_t)st->st_ino && item->volume == (uint64_t)st->st_dev;
}

// Copy the directory part of an argument, using the current directory for a bare name
static bool containing_dir(const char* path, char dir[PATH_MAX]) {
    const char* slash = strrchr(path, '/');
    if (slash == NULL) {
        strcpy(dir, ".");
        return true;
    }
    size_t n = (size_t)(slash + 1 - path);
    if (n >= PATH_MAX) {
        return false;
    }
    memcpy(dir, path, n);
    dir[n] = '\0';
    return true;
}

// Two hard links can share an inode but have different names or directories
bool same_name(const Item* root, const Item* item) {
    const char* a = strrchr(root->path, '/');
    const char* b = strrchr(item->path, '/');
    a = a == NULL ? root->path : a + 1;
    b = b == NULL ? item->path : b + 1;
    char dir[PATH_MAX];
    if (!containing_dir(root->path, dir)) {
        return false;
    }
    if (strcmp(a, b) != 0) {
#ifdef __APPLE__
        if (strcasecmp(a, b) != 0 || pathconf(dir, _PC_CASE_SENSITIVE) != 0) {
            return false;
        }
#else
        return false;
#endif
    }
    struct stat first, second;
    if (stat(dir, &first) != 0) {
        return false;
    }
    if (item->parent != NULL) {
        return matches(item->parent, &first);
    }
    return containing_dir(item->path, dir) && stat(dir, &second) == 0 &&
           first.st_dev == second.st_dev && first.st_ino == second.st_ino;
}

// Record the file type, identity and size without following symbolic links
int inspect(Item* item, const Parent* parent) {
    struct stat st;
    int fd = parent == NULL ? AT_FDCWD : parent->handle;
    if (fstatat(fd, item->path, &st, AT_SYMLINK_NOFOLLOW) < 0) {
        return errno;
    }
    item->volume = (uint64_t)st.st_dev;
    item->id = st.st_ino;
    item->size = 0;
    item->readonly = false;
    if (S_ISDIR(st.st_mode)) {
        item->kind = DIRECTORY;
    } else if (S_ISREG(st.st_mode)) {
        item->kind = st.st_nlink > 1 ? SHARED : REGULAR;
        item->size = (uint64_t)st.st_size;
        item->readonly = (st.st_mode & S_IWUSR) == 0 && st.st_uid == geteuid();
    } else if (S_ISLNK(st.st_mode) || S_ISFIFO(st.st_mode) || S_ISSOCK(st.st_mode)) {
        item->kind = LINK;
    } else {
        return ENOTSUP;
    }
    return 0;
}

// Open the next folder and check its identity before closing the last one
static int enter(Parent* cursor, const Item* dir, int base, const char* name) {
    int fd = openat(base, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        return errno;
    }
    struct stat st;
    if (fstat(fd, &st) < 0 || !matches(dir, &st)) {
        close(fd);
        return EBUSY;
    }
    if (cursor->dir != NULL) {
        close(cursor->handle);
    }
    cursor->dir = dir;
    cursor->handle = fd;
    return 0;
}

// Reach a folder one step at a time so long paths still work
static int position(Parent* cursor, const Item* dir) {
    if (dir == NULL || dir == cursor->dir) {
        return 0;
    }
    if (cursor->dir != NULL && dir->parent != NULL && cursor->dir->parent == dir->parent) {
        int error = enter(cursor, dir->parent, cursor->handle, "..");
        if (error != 0) {
            return error;
        }
    }
    if (dir->parent == cursor->dir) {
        int base = cursor->dir == NULL ? AT_FDCWD : cursor->handle;
        return enter(cursor, dir, base, dir->path);
    }
    if (cursor->dir != NULL && cursor->dir->parent == dir) {
        return enter(cursor, dir, cursor->handle, "..");
    }

    const Item* local[64];
    const Item** parts = path_parts(dir, local, 64);
    if (parts == NULL) {
        return ENOMEM;
    }
    int error = 0;
    int base = AT_FDCWD;
    for (size_t i = 0; i < dir->depth; ++i) {
        error = enter(cursor, parts[i], base, parts[i]->path);
        if (error != 0) {
            break;
        }
        base = cursor->handle;
    }
    if (parts != local) {
        free(parts);
    }
    return error;
}

// Add a folder's contents to the plan, skipping the folder itself and its parent
int children(const Item* dir, Parent* cursor) {
    int error = position(cursor, dir);
    if (error != 0) {
        return error;
    }
    // Give the directory reader a copy so closing it leaves the original handle usable
    int fd = dup(cursor->handle);
    if (fd < 0) {
        return errno;
    }
    DIR* stream = fdopendir(fd);
    if (stream == NULL) {
        error = errno;
        close(fd);
        return error;
    }
    while (error != ENOMEM) {
        // Reset errno to tell the end of the directory from a read error
        errno = 0;
        struct dirent* entry = readdir(stream);
        if (entry == NULL) {
            if (errno != 0) {
                error = errno;
            }
            break;
        }
        const char* name = entry->d_name;
        if (strcmp(name, ".") != 0 && strcmp(name, "..") != 0) {
            int result = collect(cursor, name);
            if (result != 0) {
                error = result;
            }
        }
    }
    if (closedir(stream) < 0 && error == 0) {
        error = errno;
    }
    return error;
}

// Return the lock holder's process ID, or zero if unknown
static pid_t lock_owner(int fd) {
    struct flock query = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    if (fcntl(fd, F_GETLK, &query) < 0 || query.l_type == F_UNLCK) {
        return 0;
    }
    return query.l_pid;
}

// Remember the process itself because its ID can be reused
#ifdef __APPLE__
typedef struct proc_bsdinfo Owner;
#else
typedef int Owner;
#endif

// Signal the process only if it belongs to this user and still holds the lock
static bool signal_owner(int fd, pid_t pid, Owner* owner, int sig) {
#ifdef __APPLE__
    struct proc_bsdinfo info;
    int size = proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, sizeof(info));
    if (size != (int)sizeof(info) || info.pbi_uid != geteuid() ||
        (sig == SIGKILL && (info.pbi_start_tvsec != owner->pbi_start_tvsec ||
                            info.pbi_start_tvusec != owner->pbi_start_tvusec))) {
        return false;
    }
    *owner = info;
    return lock_owner(fd) == pid && kill(pid, sig) == 0;
#else
    char path[48];
    struct stat info;
    snprintf(path, sizeof(path), "/proc/%d", pid);
    return stat(path, &info) == 0 && info.st_uid == geteuid() && lock_owner(fd) == pid &&
           syscall(SYS_pidfd_send_signal, *owner, sig, NULL, 0) == 0;
#endif
}

// Give the lock holder two seconds to quit before trying to force it to exit
static int release_lock(int fd, int base, const Item* item, pid_t pid) {
    if (pid <= 1 || pid == getpid() || pid == getppid() || pid == getpgrp() ||
        pid == getsid(0)) {
        return EBUSY;
    }
#ifdef __APPLE__
    Owner owner = {0};
#else
    Owner owner = (int)syscall(SYS_pidfd_open, pid, 0);
    if (owner < 0) {
        return EBUSY;
    }
#endif
    int error = EBUSY;
    for (unsigned phase = 0; phase < 2; ++phase) {
        struct stat st;
        if (fstatat(base, item->path, &st, AT_SYMLINK_NOFOLLOW) < 0 || !matches(item, &st) ||
            st.st_nlink != 1 || (uint64_t)st.st_size != item->size ||
            !signal_owner(fd, pid, &owner, phase == 0 ? SIGTERM : SIGKILL)) {
            break;
        }
        report(phase == 0 ? "warn: requested exit of PID" : "warn: forced exit of PID",
               item, (unsigned)pid);
        const struct timespec delay = {.tv_nsec = 50000000};
        for (unsigned i = 0; i < (phase == 0 ? 40u : 10u); ++i) {
            if (nanosleep(&delay, NULL) < 0) {
                error = errno;
                break;
            }
            if (lock_owner(fd) != pid) {
                error = 0;
                break;
            }
        }
        if (error != EBUSY) {
            break;
        }
    }
#ifndef __APPLE__
    close(owner);
#endif
    return error;
}

// Lock the file before writing. Only -k permits asking another app to quit
static int lock_file(int fd, int base, const Item* item, bool allow_stop) {
#ifdef F_OFD_SETLK
    const int command = F_OFD_SETLK;
#else
    const int command = F_SETLK;
#endif
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    if (fcntl(fd, command, &lock) == 0) {
        return 0;
    }
    if (errno != EAGAIN && errno != EACCES) {
        return errno;
    }
    if (!allow_stop) {
        pid_t pid = lock_owner(fd);
        if (pid > 0) {
            report("warn: file locked by PID", item, (unsigned)pid);
        }
        return EBUSY;
    }
    // One app can hold several files, so only one worker should ask it to quit at a time
    static pthread_mutex_t stopping = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&stopping);
    int error = EBUSY;
    // Allow up to 16 retries in case another process takes the lock after a release
    for (unsigned retry = 0; retry <= 16; ++retry) {
        if (fcntl(fd, command, &lock) == 0) {
            error = 0;
            break;
        }
        if ((errno != EAGAIN && errno != EACCES) || retry == 16) {
            error = errno;
            break;
        }
        pid_t pid = lock_owner(fd);
        if (pid != 0) {
            error = release_lock(fd, base, item, pid);
            if (error != 0) {
                break;
            }
        }
    }
    pthread_mutex_unlock(&stopping);
    return error;
}

// Rename a file only if the new name is unused
static inline int move_exclusive(int base, const char* from, const char* to) {
#ifdef __APPLE__
    return renameatx_np(base, from, base, to, RENAME_EXCL);
#else
    return (int)syscall(SYS_renameat2, base, from, base, to, 1u);
#endif
}

// Give the file a random name, remove it and try to restore its name if removal fails
static int rename_unlink(int base, const Item* item, char* path, size_t offset) {
    for (unsigned attempt = 0; attempt < 4; ++attempt) {
        int error = random_name(path + offset);
        if (error != 0) {
            return error;
        }
        struct stat st;
        if (fstatat(base, item->path, &st, AT_SYMLINK_NOFOLLOW) < 0 || !matches(item, &st)) {
            return EBUSY;
        }
        if (move_exclusive(base, item->path, path) < 0) {
            if (errno == EEXIST) {
                continue;
            }
            return errno;
        }
        if (fstatat(base, path, &st, AT_SYMLINK_NOFOLLOW) < 0 || !matches(item, &st)) {
            return EBUSY;
        }
        if (unlinkat(base, path, 0) == 0) {
            return 0;
        }
        error = errno;
        if (move_exclusive(base, path, item->path) < 0) {
            report("warn: could not restore original name", item, 0);
        }
        return error;
    }
    return EEXIST;
}

// Remove one hard link without changing the shared data or asking its owner to quit
static int unlink_shared(int base, const Item* item, char* path, size_t offset) {
    int flags = O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC;
    int fd = openat(base, item->path, O_WRONLY | flags);
    bool readonly = fd < 0 && errno == EACCES;
    if (readonly) {
        fd = openat(base, item->path, O_RDONLY | flags);
    }
    if (fd < 0) {
        return errno;
    }

    struct stat st;
    int error = 0;
    if (fstat(fd, &st) < 0) {
        error = errno;
    } else if (!matches(item, &st) || !S_ISREG(st.st_mode) || st.st_nlink < 2) {
        error = EBUSY;
    } else if (readonly) {
        // Check for a conflicting lock without changing permissions on the other names
        struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
        if (fcntl(fd, F_GETLK, &lock) < 0) {
            error = errno;
        } else if (lock.l_type != F_UNLCK) {
            error = EBUSY;
        }
    } else {
        error = lock_file(fd, base, item, false);
    }
#ifdef __linux__
    if (error == 0 && flock(fd, LOCK_EX | LOCK_NB) < 0) {
        error = errno;
    }
#endif
    if (error == 0) {
        error = rename_unlink(base, item, path, offset);
    }
    if (close(fd) < 0 && error == 0) {
        return errno;
    }
    return error == 0 ? UNLINKED_ONLY : error;
}

// Verify and lock the file, overwrite it, then shrink it to zero bytes
static int overwrite(int fd, int base, const Item* item, unsigned char* buffer) {
    struct stat st;
    if (fstat(fd, &st) < 0 || !matches(item, &st) || !S_ISREG(st.st_mode) ||
        st.st_nlink != 1 || (uint64_t)st.st_size != item->size) {
        return EBUSY;
    }
    int error = lock_file(fd, base, item, opt.stop);
    if (error != 0) {
        return error;
    }
    // An app may have saved a replacement file while closing
    if (fstatat(base, item->path, &st, AT_SYMLINK_NOFOLLOW) < 0 || !matches(item, &st) ||
        st.st_nlink != 1 || (uint64_t)st.st_size != item->size) {
        return EBUSY;
    }
#ifdef __linux__
    // On Linux, a program may use either of two independent locking methods
    if (flock(fd, LOCK_EX | LOCK_NB) < 0) {
        return errno;
    }
#endif
    if (item->size == 0) {
        return 0;
    }
    error = wipe(fd, item->size, buffer);
    if (error != 0) {
        return error;
    }
    if (fstat(fd, &st) < 0 || st.st_nlink != 1 || (uint64_t)st.st_size != item->size) {
        return EBUSY;
    }
    return ftruncate(fd, 0) == 0 ? 0 : errno;
}

// Recheck a planned path and remove it according to its type
int sunlink(const Item* item, unsigned char* buffer, Parent* cursor) {
    int error = position(cursor, item->parent);
    if (error != 0) {
        return error;
    }
    int base = item->parent == NULL ? AT_FDCWD : cursor->handle;
    struct stat st;
    if (fstatat(base, item->path, &st, AT_SYMLINK_NOFOLLOW) < 0) {
        return opt.force && errno == ENOENT ? 0 : errno;
    }
    if (!matches(item, &st)) {
        return EBUSY;
    }
    if (item->kind == DIRECTORY) {
        return unlinkat(base, item->path, AT_REMOVEDIR) == 0 ? 0 : errno;
    }

    char path[PATH_MAX];
    const char* slash = item->parent == NULL ? strrchr(item->path, '/') : NULL;
    size_t n = slash == NULL ? 0 : (size_t)(slash + 1 - item->path);
    if (n >= sizeof(path) - RANDOM_LEN) {
        return ENAMETOOLONG;
    }
    memcpy(path, item->path, n);
    if (item->kind == LINK) {
        return rename_unlink(base, item, path, n);
    }
    if (st.st_nlink > 1) {
        return unlink_shared(base, item, path, n);
    }
    path[n] = '\0';
    // Removing a file requires permission to change its directory
    if (item->size > 0 && faccessat(base, n == 0 ? "." : path, W_OK | X_OK, 0) < 0) {
        return errno;
    }

#ifndef F_OFD_SETLK
    // With F_SETLK, closing another handle to this file would release the process's lock
    typedef struct Writer {
        const Item* item;
        struct Writer* next;
    } Writer;
    static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
    static Writer* active[64];
    Writer** bucket = &active[item->id % 64];
    pthread_mutex_lock(&mutex);
    for (Writer* w = *bucket; w != NULL; w = w->next) {
        if (matches(w->item, &st)) {
            pthread_mutex_unlock(&mutex);
            return EBUSY;
        }
    }
    Writer writer = {item, *bucket};
    *bucket = &writer;
    pthread_mutex_unlock(&mutex);
#endif

    // Restore the original permissions on failure only if the path still matches
    mode_t mode = st.st_mode & 07777;
    bool change = item->readonly && (mode & S_IWUSR) == 0;
    if (change && fchmodat(base, item->path, mode | S_IWUSR, AT_SYMLINK_NOFOLLOW) < 0) {
        error = errno;
    } else {
        int fd = openat(base, item->path, O_WRONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        error = fd < 0 ? errno : overwrite(fd, base, item, buffer);
        if (error == 0) {
            error = rename_unlink(base, item, path, n);
        }
        if (change && error != 0 && fstatat(base, item->path, &st, AT_SYMLINK_NOFOLLOW) == 0 &&
            matches(item, &st) && fchmodat(base, item->path, mode, AT_SYMLINK_NOFOLLOW) < 0) {
            report("warn: could not restore permissions", item, 0);
        }
        if (fd >= 0 && close(fd) < 0 && error == 0) {
            error = errno;
        }
    }
#ifndef F_OFD_SETLK
    pthread_mutex_lock(&mutex);
    while (*bucket != &writer) {
        bucket = &(*bucket)->next;
    }
    *bucket = writer.next;
    pthread_mutex_unlock(&mutex);
#endif
    return error;
}
