#include "srm.h"

#include <errno.h>
#include <restartmanager.h>
#include <string.h>

#define FLAGS (FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS)
#define SHARE (FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE)
#define PATH_CAP 32768

// Translate a Windows error into the code used by the rest of srm
static int win_error(void) {
    switch (GetLastError()) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND: return ENOENT;
    case ERROR_ACCESS_DENIED: return EACCES;
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION: return EBUSY;
    case ERROR_DIR_NOT_EMPTY: return ENOTEMPTY;
    case ERROR_FILENAME_EXCED_RANGE: return ENAMETOOLONG;
    case ERROR_ALREADY_EXISTS:
    case ERROR_FILE_EXISTS: return EEXIST;
    default: return EIO;
    }
}

// Combine the high and low 32-bit halves of a file ID
static inline uint64_t index_of(const BY_HANDLE_FILE_INFORMATION* info) {
    return ((uint64_t)info->nFileIndexHigh << 32) | info->nFileIndexLow;
}

// Check that the open file matches the one found during the scan
static bool matches(HANDLE file, const Item* item, BY_HANDLE_FILE_INFORMATION* info) {
    return GetFileInformationByHandle(file, info) != 0 && index_of(info) == item->id &&
           info->dwVolumeSerialNumber == item->volume &&
           ((info->dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0 || item->kind == LINK);
}

// Read the stored spelling so aliases still work in case-sensitive Windows folders
static bool entry_name(const Item* item, WIN32_FIND_DATAW* name,
                       BY_HANDLE_FILE_INFORMATION* parent) {
    wchar_t path[PATH_CAP], *leaf = NULL;
    DWORD n = GetFullPathNameW(item->path, PATH_CAP, path, &leaf);
    if (n == 0 || n >= PATH_CAP || leaf == NULL) {
        return false;
    }
    HANDLE found = FindFirstFileW(path, name);
    if (found == INVALID_HANDLE_VALUE) {
        return false;
    }
    FindClose(found);
    // Keep the slash after the drive letter for files in the root directory
    if (leaf - path > 3) {
        --leaf;
    }
    *leaf = L'\0';
    HANDLE dir = CreateFileW(path, 0, SHARE, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (dir == INVALID_HANDLE_VALUE) {
        return false;
    }
    bool ok = GetFileInformationByHandle(dir, parent) != 0;
    CloseHandle(dir);
    return ok;
}

// Names in different folders can point to the same file and must both be processed
bool same_name(const Item* root, const Item* item) {
    WIN32_FIND_DATAW a, b;
    BY_HANDLE_FILE_INFORMATION first, second;
    return entry_name(root, &a, &first) && entry_name(item, &b, &second) &&
           wcscmp(a.cFileName, b.cFileName) == 0 && index_of(&first) == index_of(&second) &&
           first.dwVolumeSerialNumber == second.dwVolumeSerialNumber;
}

// Save the file's type, ID and size for later checks
int inspect(Item* item, const Parent* parent) {
    // Reject drive roots, network paths and special Windows names
    const wchar_t* path = item->path;
    bool drive = path[1] == ':';
    bool network = wcschr(L"\\/", path[0]) != NULL && wcschr(L"\\/", path[1]) != NULL;
    if ((parent == NULL && network) || (drive && item->len == 2) ||
        wcschr(path + (drive ? 2 : 0), ':') != NULL ||
        path[item->len - 1] == ' ' || path[item->len - 1] == '.') {
        return EINVAL;
    }
    HANDLE file = CreateFileW(path, 0, SHARE, NULL, OPEN_EXISTING, FLAGS, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        return win_error();
    }
    BY_HANDLE_FILE_INFORMATION info;
    bool valid = GetFileType(file) == FILE_TYPE_DISK &&
                 GetFileInformationByHandle(file, &info) != 0;
    CloseHandle(file);
    if (!valid) {
        return EIO;
    }
    item->id = index_of(&info);
    item->volume = info.dwVolumeSerialNumber;
    item->size = 0;
    item->readonly = (info.dwFileAttributes & FILE_ATTRIBUTE_READONLY) != 0;
    // A directory link has both flags. Check for links first to avoid entering the target
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        item->kind = LINK;
    } else if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        item->kind = DIRECTORY;
        item->readonly = false;
    } else {
        item->kind = info.nNumberOfLinks > 1 ? SHARED : REGULAR;
        item->size = ((uint64_t)info.nFileSizeHigh << 32) | info.nFileSizeLow;
    }
    return 0;
}

// Hold a directory open while adding its children to the plan
int children(const Item* dir, Parent* parent) {
    wchar_t search[PATH_CAP];
    if (dir->len + 3 > PATH_CAP) {
        return ENAMETOOLONG;
    }
    HANDLE file = CreateFileW(dir->path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                              OPEN_EXISTING, FLAGS, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        return win_error();
    }
    BY_HANDLE_FILE_INFORMATION info;
    if (!matches(file, dir, &info)) {
        CloseHandle(file);
        return EBUSY;
    }
    memcpy(search, dir->path, dir->len * sizeof(wchar_t));
    memcpy(search + dir->len, L"\\*", 3 * sizeof(wchar_t));
    parent->dir = dir;
    WIN32_FIND_DATAW data;
    HANDLE cursor = FindFirstFileExW(search, FindExInfoBasic, &data, FindExSearchNameMatch,
                                     NULL, FIND_FIRST_EX_LARGE_FETCH);
    int error = 0;
    if (cursor == INVALID_HANDLE_VALUE) {
        error = GetLastError() == ERROR_FILE_NOT_FOUND ? 0 : win_error();
    } else {
        do {
            if (wcscmp(data.cFileName, L".") != 0 && wcscmp(data.cFileName, L"..") != 0) {
                int result = collect(parent, data.cFileName);
                if (result != 0) {
                    error = result;
                    if (error == ENOMEM) {
                        break;
                    }
                }
            }
        } while (FindNextFileW(cursor, &data) != 0);
        if (error == 0 && GetLastError() != ERROR_NO_MORE_FILES) {
            error = win_error();
        }
        FindClose(cursor);
    }
    CloseHandle(file);
    return error;
}

// Check whether this user owns the other process
static bool same_user(HANDLE process) {
    HANDLE token;
    if (OpenProcessToken(process, TOKEN_QUERY, &token) == 0) {
        return false;
    }
    DWORD size;
    union {
        TOKEN_USER user;
        BYTE bytes[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
    } owner;
    BOOL ok = GetTokenInformation(token, TokenUser, &owner, sizeof(owner), &size);
    CloseHandle(token);
    BOOL member = FALSE;
    return ok != 0 && CheckTokenMembership(NULL, owner.user.User.Sid, &member) != 0 && member != 0;
}

typedef struct {
    DWORD pid;
    bool sent;
} CloseRequest;

// Ask the selected app's first visible main window to close
static BOOL CALLBACK close_window(HWND window, LPARAM context) {
    CloseRequest* request = (CloseRequest*)context;
    DWORD owner = 0;
    GetWindowThreadProcessId(window, &owner);
    if (owner == request->pid && GetWindow(window, GW_OWNER) == NULL &&
        IsWindowVisible(window) != 0 && PostMessageW(window, WM_CLOSE, 0, 0) != 0) {
        request->sent = true;
        return FALSE;
    }
    return TRUE;
}

// Ask Windows which single app is using the file
static bool blocking_app(const Item* item, RM_PROCESS_INFO* info) {
    wchar_t path[PATH_CAP], key[CCH_RM_SESSION_KEY + 1];
    DWORD session;
    DWORD n = GetFullPathNameW(item->path, PATH_CAP, path, NULL);
    if (n == 0 || n >= PATH_CAP || RmStartSession(&session, 0, key) != ERROR_SUCCESS) {
        return false;
    }
    LPCWSTR name = path;
    UINT needed = 0, count = 1;
    DWORD reason = 0;
    bool found = RmRegisterResources(session, 1, &name, 0, NULL, 0, NULL) == ERROR_SUCCESS &&
                 RmGetList(session, &needed, &count, info, &reason) == ERROR_SUCCESS && count == 1;
    RmEndSession(session);
    if (!found || info->Process.dwProcessId == GetCurrentProcessId() ||
        info->Process.dwProcessId <= 4 ||
        (info->ApplicationType != RmMainWindow && info->ApplicationType != RmOtherWindow)) {
        return false;
    }
    HANDLE target = CreateFileW(path, 0, SHARE, NULL, OPEN_EXISTING, FLAGS, NULL);
    if (target == INVALID_HANDLE_VALUE) {
        return false;
    }
    BY_HANDLE_FILE_INFORMATION id;
    bool same = matches(target, item, &id) && id.nNumberOfLinks == 1 &&
                (((uint64_t)id.nFileSizeHigh << 32) | id.nFileSizeLow) == item->size;
    CloseHandle(target);
    return same;
}

// Open an item for removal while allowing other programs to read it
static inline HANDLE open_target(const Item* item, DWORD access) {
    return CreateFileW(item->path, access, FILE_SHARE_READ, NULL, OPEN_EXISTING, FLAGS, NULL);
}

// Ask the app to close and wait two seconds before considering a forced exit
static HANDLE request_exit(const Item* item, DWORD access) {
    RM_PROCESS_INFO info;
    if (!blocking_app(item, &info)) {
        return open_target(item, access);
    }
    DWORD pid = info.Process.dwProcessId;
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
    if (process == NULL) {
        return open_target(item, access);
    }
    // Check the start time because Windows can reuse a process ID
    FILETIME created, ended, kernel, user;
    CloseRequest request = {pid, false};
    if (GetProcessTimes(process, &created, &ended, &kernel, &user) != 0 &&
        CompareFileTime(&created, &info.Process.ProcessStartTime) == 0 && same_user(process)) {
        EnumWindows(close_window, (LPARAM)&request);
    }
    if (request.sent) {
        report("warn: requested window close for PID", item, pid);
        if (WaitForSingleObject(process, 2000) == WAIT_TIMEOUT && blocking_app(item, &info) &&
            info.Process.dwProcessId == pid && same_user(process) &&
            CompareFileTime(&created, &info.Process.ProcessStartTime) == 0) {
            // An app may have closed the document without exiting
            HANDLE file = open_target(item, access);
            if (file != INVALID_HANDLE_VALUE) {
                CloseHandle(process);
                return file;
            }
            if (GetLastError() == ERROR_SHARING_VIOLATION) {
                HANDLE target = OpenProcess(PROCESS_TERMINATE, FALSE, pid);
                if (target != NULL) {
                    if (WaitForSingleObject(process, 0) == WAIT_TIMEOUT &&
                        TerminateProcess(target, 1) != 0) {
                        report("warn: forced exit of PID", item, pid);
                        WaitForSingleObject(process, 500);
                    }
                    CloseHandle(target);
                }
            }
        }
    }
    CloseHandle(process);
    return open_target(item, access);
}

// Mark the file for deletion on close, renaming it first when requested
static int remove_handle(HANDLE file, const Item* item, bool rename_file) {
    union {
        FILE_RENAME_INFO info;
        BYTE storage[sizeof(FILE_RENAME_INFO) + PATH_CAP * sizeof(wchar_t)];
    } target;
    FILE_RENAME_INFO* name = &target.info;
    if (rename_file) {
        wchar_t* base = NULL;
        DWORD n = GetFullPathNameW(item->path, PATH_CAP, name->FileName, &base);
        if (n == 0 || n >= PATH_CAP || base == NULL ||
            (size_t)(base - name->FileName) + RANDOM_LEN >= PATH_CAP) {
            return ENAMETOOLONG;
        }
        int error = random_name(base);
        if (error != 0) {
            return error;
        }
        name->ReplaceIfExists = FALSE;
        name->RootDirectory = NULL;
        size_t chars = (size_t)(base - name->FileName) + RANDOM_LEN;
        // Windows expects the length in bytes, while chars counts wide characters
        name->FileNameLength = (DWORD)(chars * sizeof(wchar_t));
        if (SetFileInformationByHandle(file, FileRenameInfo, name, sizeof(target)) == 0) {
            return win_error();
        }
    }
    FILE_DISPOSITION_INFO disposition = {TRUE};
    if (SetFileInformationByHandle(file, FileDispositionInfo, &disposition,
                                   sizeof(disposition)) != 0) {
        return 0;
    }
    int error = win_error();
    if (rename_file) {
        DWORD n = GetFullPathNameW(item->path, PATH_CAP, name->FileName, NULL);
        name->FileNameLength = n * (DWORD)sizeof(wchar_t);
        if (n == 0 || n >= PATH_CAP ||
            SetFileInformationByHandle(file, FileRenameInfo, name, sizeof(target)) == 0) {
            report("warn: could not restore original name", item, 0);
        }
    }
    return error;
}

// Overwrite file data only when removing the last name that points to it
static int overwrite(HANDLE file, const Item* item, unsigned char* buffer) {
    BY_HANDLE_FILE_INFORMATION info;
    if (!matches(file, item, &info)) {
        return EBUSY;
    }
    if (item->kind == DIRECTORY || item->kind == LINK) {
        return remove_handle(file, item, false);
    }
    // Check the whole file before writing, even if only the last byte is locked
    OVERLAPPED start = {0};
    DWORD flags = LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY;
    if (LockFileEx(file, flags, 0, MAXDWORD, MAXDWORD, &start) == 0) {
        return win_error();
    }
    if (info.nNumberOfLinks > 1) {
        int error = remove_handle(file, item, false);
        return error == 0 ? UNLINKED_ONLY : error;
    }
    if ((((uint64_t)info.nFileSizeHigh << 32) | info.nFileSizeLow) != item->size) {
        return EBUSY;
    }
    int error = wipe(file, item->size, buffer);
    if (error != 0) {
        return error;
    }
    // wipe moves back to byte zero, so setting the end here empties the file
    if (item->size > 0 && SetEndOfFile(file) == 0) {
        return win_error();
    }
    return remove_handle(file, item, true);
}

// Open and remove one Windows path, handling read-only files and sharing conflicts
int sunlink(const Item* item, unsigned char* buffer, Parent* cursor) {
    (void)cursor;
    bool regular = item->kind == REGULAR || item->kind == SHARED;
    DWORD access = DELETE | FILE_READ_ATTRIBUTES | (regular ? GENERIC_WRITE : 0);
    HANDLE attributes = INVALID_HANDLE_VALUE;
    FILE_BASIC_INFO original = {0};
    if (item->readonly) {
        attributes = CreateFileW(item->path, FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES,
                                 SHARE, NULL, OPEN_EXISTING, FLAGS, NULL);
        if (attributes == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED) {
            // Wine can clear the read-only flag with FILE_READ_ATTRIBUTES alone
            attributes = CreateFileW(item->path, FILE_READ_ATTRIBUTES, SHARE, NULL,
                                     OPEN_EXISTING, FLAGS, NULL);
        }
        if (attributes == INVALID_HANDLE_VALUE) {
            return win_error();
        }
        BY_HANDLE_FILE_INFORMATION info;
        if (!matches(attributes, item, &info) ||
            GetFileInformationByHandleEx(attributes, FileBasicInfo, &original,
                                         sizeof(original)) == 0) {
            CloseHandle(attributes);
            return EBUSY;
        }
        FILE_BASIC_INFO writable = {0};
        writable.FileAttributes = original.FileAttributes & ~(DWORD)FILE_ATTRIBUTE_READONLY;
        if (writable.FileAttributes == 0) {
            writable.FileAttributes = FILE_ATTRIBUTE_NORMAL;
        }
        if (SetFileInformationByHandle(attributes, FileBasicInfo, &writable,
                                       sizeof(writable)) == 0) {
            CloseHandle(attributes);
            return EACCES;
        }
    }
    HANDLE file = open_target(item, access);
    if (file == INVALID_HANDLE_VALUE && opt.stop && item->kind == REGULAR &&
        GetLastError() == ERROR_SHARING_VIOLATION) {
        // A previous worker may already have asked the same app to close
        static SRWLOCK stopping = SRWLOCK_INIT;
        AcquireSRWLockExclusive(&stopping);
        file = open_target(item, access);
        if (file == INVALID_HANDLE_VALUE && GetLastError() == ERROR_SHARING_VIOLATION) {
            file = request_exit(item, access);
        }
        DWORD status = GetLastError();
        ReleaseSRWLockExclusive(&stopping);
        SetLastError(status);
    }
    int error = file == INVALID_HANDLE_VALUE ? win_error() : 0;
    if (error == 0) {
        error = overwrite(file, item, buffer);
    }
    if (file != INVALID_HANDLE_VALUE && CloseHandle(file) == 0 && error == 0) {
        error = win_error();
    }
    if (attributes != INVALID_HANDLE_VALUE) {
        if (error != 0 &&
            SetFileInformationByHandle(attributes, FileBasicInfo, &original,
                                       sizeof(original)) == 0) {
            report("warn: could not restore permissions", item, 0);
        }
        CloseHandle(attributes);
    }
    return error;
}
