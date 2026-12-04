// Windows API for Lua mods that call kernel32 / user32 through LuaJIT's FFI (ffi.load("kernel32"),
// ffi.cdef with the Windows prototypes). The engine redirects ffi.load of those DLL names to this
// library (script_storage.cpp); every function keeps its Windows name, prototype and calling
// convention (x64 has only one), so the mods' cdefs bind unchanged.
//
// Paths go through xr_resolve_path (backslashes, case-insensitive lookup in the mod overlay) and
// writes through xr_detach_for_write (a write never reaches a mod's file behind an overlay symlink).
// Windows-only concepts get the answer a Windows machine without them gives: drive-letter paths do
// not exist (the engine hands out absolute Linux paths), GetSystemDirectoryA names
// C:\Windows\System32, so a DLL looked up there is missing as far as the mod can tell.
//
// This file must not include the engine's Win32 compat headers: their C++ functions share these names.
#include "path_resolve.h"

#include <SDL3/SDL.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <iconv.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

#define WINAPI_EXPORT extern "C" __attribute__((visibility("default")))

namespace
{
    using DWORD = uint32_t;
    using BOOL = int;
    using HANDLE = void *;
    HANDLE const INVALID_HANDLE = (HANDLE)(intptr_t)-1;

    enum : DWORD
    {
        ERROR_SUCCESS = 0,
        ERROR_FILE_NOT_FOUND = 2,
        ERROR_PATH_NOT_FOUND = 3,
        ERROR_ACCESS_DENIED = 5,
        ERROR_INVALID_HANDLE = 6,
        ERROR_NOT_ENOUGH_MEMORY = 8,
        ERROR_NO_MORE_FILES = 18,
        ERROR_WRITE_FAULT = 29,
        ERROR_READ_FAULT = 30,
        ERROR_FILE_EXISTS = 80,
        ERROR_INVALID_PARAMETER = 87,
        ERROR_INSUFFICIENT_BUFFER = 122,
        ERROR_DIR_NOT_EMPTY = 145,
        ERROR_ALREADY_EXISTS = 183,
        ERROR_NO_UNICODE_TRANSLATION = 1113,
    };
    enum : DWORD
    {
        FILE_ATTRIBUTE_READONLY = 0x1,
        FILE_ATTRIBUTE_HIDDEN = 0x2,
        FILE_ATTRIBUTE_DIRECTORY = 0x10,
        FILE_ATTRIBUTE_NORMAL = 0x80,
        INVALID_FILE_ATTRIBUTES = 0xFFFFFFFF,
    };
    enum : DWORD
    {
        GENERIC_READ = 0x80000000,
        GENERIC_WRITE = 0x40000000,
        CREATE_NEW = 1,
        CREATE_ALWAYS = 2,
        OPEN_EXISTING = 3,
        OPEN_ALWAYS = 4,
        TRUNCATE_EXISTING = 5,
    };

    thread_local DWORD g_last_error = ERROR_SUCCESS;

    DWORD from_errno(int e)
    {
        switch (e)
        {
        case ENOENT:
            return ERROR_FILE_NOT_FOUND;
        case ENOTDIR:
            return ERROR_PATH_NOT_FOUND;
        case EEXIST:
            return ERROR_ALREADY_EXISTS;
        case ENOTEMPTY:
            return ERROR_DIR_NOT_EMPTY;
        case ENOMEM:
            return ERROR_NOT_ENOUGH_MEMORY;
        case EBADF:
            return ERROR_INVALID_HANDLE;
        default: // EACCES, EPERM, EROFS and the rest
            return ERROR_ACCESS_DENIED;
        }
    }

    template <class T>
    T fail(DWORD error, T value)
    {
        g_last_error = error;
        return value;
    }

    bool drive_path(const char *p)
    {
        return p && ((p[0] >= 'A' && p[0] <= 'Z') || (p[0] >= 'a' && p[0] <= 'z')) && p[1] == ':';
    }

    void unix_to_filetime(time_t t, uint32_t out[2])
    {
        const uint64_t ft = (uint64_t(t) + 11644473600ull) * 10000000ull; // 100 ns since 1601-01-01
        out[0] = uint32_t(ft);
        out[1] = uint32_t(ft >> 32);
    }

    DWORD attributes_of(const std::string &name, const struct stat &sb)
    {
        DWORD a = S_ISDIR(sb.st_mode) ? FILE_ATTRIBUTE_DIRECTORY : 0;
        if (!(sb.st_mode & S_IWUSR))
            a |= FILE_ATTRIBUTE_READONLY;
        const size_t slash = name.rfind('/');
        if (name[slash == std::string::npos ? 0 : slash + 1] == '.')
            a |= FILE_ATTRIBUTE_HIDDEN;
        return a ? a : FILE_ATTRIBUTE_NORMAL;
    }

    constexpr uint32_t kFileMagic = 0x46494C45, kFindMagic = 0x46494E44, kClipMagic = 0x434C4950;

    struct File
    {
        uint32_t magic = kFileMagic; // tells our handle from a stray pointer
        int fd = -1;
        std::string path;
    };

    File *file_of(HANDLE h)
    {
        auto *f = static_cast<File *>(h);
        return h && h != INVALID_HANDLE && f->magic == kFileMagic ? f : nullptr;
    }

#pragma pack(push, 4)
    struct FindData // WIN32_FIND_DATAA
    {
        DWORD attributes;
        uint32_t created[2], accessed[2], written[2];
        DWORD size_high, size_low, reserved0, reserved1;
        char name[260];
        char short_name[14];
    };
#pragma pack(pop)
    static_assert(sizeof(FindData) == 320, "WIN32_FIND_DATAA layout");

    struct Find
    {
        uint32_t magic = kFindMagic;
        DIR *dir = nullptr;
        std::string base, mask;
    };

    bool find_fill(Find *f, FindData *out)
    {
        const bool all = f->mask == "*" || f->mask == "*.*"; // "*.*" matches names without a dot too
        while (dirent *e = readdir(f->dir))
        {
            if (!all && fnmatch(f->mask.c_str(), e->d_name, FNM_CASEFOLD) != 0)
                continue;
            const std::string full = f->base + e->d_name;
            struct stat sb;
            if (stat(full.c_str(), &sb) != 0)
                continue; // dangling overlay link
            std::memset(out, 0, sizeof(*out));
            out->attributes = attributes_of(full, sb);
            unix_to_filetime(sb.st_ctime, out->created);
            unix_to_filetime(sb.st_atime, out->accessed);
            unix_to_filetime(sb.st_mtime, out->written);
            const uint64_t size = S_ISDIR(sb.st_mode) ? 0 : uint64_t(sb.st_size);
            out->size_high = DWORD(size >> 32);
            out->size_low = DWORD(size);
            std::snprintf(out->name, sizeof(out->name), "%s", e->d_name);
            return true;
        }
        return false;
    }

    const char *iconv_name(unsigned codepage)
    {
        switch (codepage)
        {
        case 0: // CP_ACP, CP_OEMCP, CP_THREAD_ACP: the game's text is Windows-1251
        case 1:
        case 3:
        case 1251:
            return "CP1251";
        case 65001:
            return "UTF-8";
        case 1252:
            return "CP1252";
        case 866:
            return "CP866";
        default:
            return nullptr;
        }
    }

    // iconv; dest null = only count. Output size in bytes, -1 on error (errno E2BIG: dest too small).
    long convert(const char *to, const char *from, const char *src, size_t src_len, char *dest, size_t dest_bytes)
    {
        iconv_t cd = iconv_open(to, from);
        if (cd == (iconv_t)-1)
            return -1;
        char scratch[4096];
        size_t total = 0;
        char *in = const_cast<char *>(src);
        size_t in_left = src_len;
        bool ok = true;
        while (in_left)
        {
            char *out = dest ? dest + total : scratch;
            size_t out_left = dest ? dest_bytes - total : sizeof(scratch);
            const size_t before = out_left;
            const size_t r = iconv(cd, &in, &in_left, &out, &out_left);
            total += before - out_left;
            if (r == size_t(-1))
            {
                if (errno == E2BIG && !dest)
                    continue; // counting: the scratch buffer is reused
                ok = false;
                break;
            }
        }
        const int e = errno;
        iconv_close(cd);
        errno = e;
        return ok ? long(total) : -1;
    }

    // Windows virtual-key code -> SDL scancode
    SDL_Scancode scancode_of(int vk)
    {
        if (vk >= 'A' && vk <= 'Z')
            return SDL_Scancode(SDL_SCANCODE_A + (vk - 'A'));
        if (vk >= '1' && vk <= '9')
            return SDL_Scancode(SDL_SCANCODE_1 + (vk - '1'));
        if (vk == '0')
            return SDL_SCANCODE_0;
        if (vk >= 0x70 && vk <= 0x7B)
            return SDL_Scancode(SDL_SCANCODE_F1 + (vk - 0x70));
        if (vk >= 0x7C && vk <= 0x87)
            return SDL_Scancode(SDL_SCANCODE_F13 + (vk - 0x7C));
        if (vk == 0x60)
            return SDL_SCANCODE_KP_0;
        if (vk >= 0x61 && vk <= 0x69)
            return SDL_Scancode(SDL_SCANCODE_KP_1 + (vk - 0x61));
        switch (vk)
        {
        case 0x08:
            return SDL_SCANCODE_BACKSPACE;
        case 0x09:
            return SDL_SCANCODE_TAB;
        case 0x0D:
            return SDL_SCANCODE_RETURN;
        case 0x13:
            return SDL_SCANCODE_PAUSE;
        case 0x14:
            return SDL_SCANCODE_CAPSLOCK;
        case 0x1B:
            return SDL_SCANCODE_ESCAPE;
        case 0x20:
            return SDL_SCANCODE_SPACE;
        case 0x21:
            return SDL_SCANCODE_PAGEUP;
        case 0x22:
            return SDL_SCANCODE_PAGEDOWN;
        case 0x23:
            return SDL_SCANCODE_END;
        case 0x24:
            return SDL_SCANCODE_HOME;
        case 0x25:
            return SDL_SCANCODE_LEFT;
        case 0x26:
            return SDL_SCANCODE_UP;
        case 0x27:
            return SDL_SCANCODE_RIGHT;
        case 0x28:
            return SDL_SCANCODE_DOWN;
        case 0x2C:
            return SDL_SCANCODE_PRINTSCREEN;
        case 0x2D:
            return SDL_SCANCODE_INSERT;
        case 0x2E:
            return SDL_SCANCODE_DELETE;
        case 0x5B:
            return SDL_SCANCODE_LGUI;
        case 0x5C:
            return SDL_SCANCODE_RGUI;
        case 0x6A:
            return SDL_SCANCODE_KP_MULTIPLY;
        case 0x6B:
            return SDL_SCANCODE_KP_PLUS;
        case 0x6D:
            return SDL_SCANCODE_KP_MINUS;
        case 0x6E:
            return SDL_SCANCODE_KP_PERIOD;
        case 0x6F:
            return SDL_SCANCODE_KP_DIVIDE;
        case 0x90:
            return SDL_SCANCODE_NUMLOCKCLEAR;
        case 0x91:
            return SDL_SCANCODE_SCROLLLOCK;
        case 0xA0:
            return SDL_SCANCODE_LSHIFT;
        case 0xA1:
            return SDL_SCANCODE_RSHIFT;
        case 0xA2:
            return SDL_SCANCODE_LCTRL;
        case 0xA3:
            return SDL_SCANCODE_RCTRL;
        case 0xA4:
            return SDL_SCANCODE_LALT;
        case 0xA5:
            return SDL_SCANCODE_RALT;
        case 0xBA:
            return SDL_SCANCODE_SEMICOLON;
        case 0xBB:
            return SDL_SCANCODE_EQUALS;
        case 0xBC:
            return SDL_SCANCODE_COMMA;
        case 0xBD:
            return SDL_SCANCODE_MINUS;
        case 0xBE:
            return SDL_SCANCODE_PERIOD;
        case 0xBF:
            return SDL_SCANCODE_SLASH;
        case 0xC0:
            return SDL_SCANCODE_GRAVE;
        case 0xDB:
            return SDL_SCANCODE_LEFTBRACKET;
        case 0xDC:
            return SDL_SCANCODE_BACKSLASH;
        case 0xDD:
            return SDL_SCANCODE_RIGHTBRACKET;
        case 0xDE:
            return SDL_SCANCODE_APOSTROPHE;
        default:
            return SDL_SCANCODE_UNKNOWN;
        }
    }

    bool key_down(int vk)
    {
        const SDL_MouseButtonFlags mb = SDL_GetMouseState(nullptr, nullptr);
        switch (vk)
        {
        case 0x01:
            return mb & SDL_BUTTON_LMASK;
        case 0x02:
            return mb & SDL_BUTTON_RMASK;
        case 0x04:
            return mb & SDL_BUTTON_MMASK;
        case 0x05:
            return mb & SDL_BUTTON_X1MASK;
        case 0x06:
            return mb & SDL_BUTTON_X2MASK;
        case 0x10:
            return SDL_GetModState() & SDL_KMOD_SHIFT;
        case 0x11:
            return SDL_GetModState() & SDL_KMOD_CTRL;
        case 0x12:
            return SDL_GetModState() & SDL_KMOD_ALT;
        default:
            break;
        }
        const SDL_Scancode sc = scancode_of(vk);
        if (sc == SDL_SCANCODE_UNKNOWN)
            return false;
        int n = 0;
        const bool *state = SDL_GetKeyboardState(&n);
        return state && int(sc) < n && state[sc];
    }

    // clipboard text (CF_TEXT, Windows-1251) behind GetClipboardData / GlobalAlloc handles
    struct Clip
    {
        uint32_t magic = kClipMagic;
        std::string text;
    };
    Clip g_clip;
    bool g_clip_open = false;

    Clip *clip_of(HANDLE h)
    {
        auto *c = static_cast<Clip *>(h);
        return c && c->magic == kClipMagic ? c : nullptr;
    }
} // namespace

// ---- errors ----
WINAPI_EXPORT DWORD GetLastError(void)
{
    return g_last_error;
}
WINAPI_EXPORT void SetLastError(DWORD e)
{
    g_last_error = e;
}

// ---- files ----
WINAPI_EXPORT HANDLE CreateFileA(const char *name, DWORD access, DWORD, void *, DWORD disposition, DWORD, HANDLE)
{
    if (!name || !*name || drive_path(name))
        return fail(ERROR_PATH_NOT_FOUND, INVALID_HANDLE);
    const std::string real = xr_resolve_path(name);
    const bool write = access & GENERIC_WRITE;
    int flags = write ? ((access & GENERIC_READ) ? O_RDWR : O_WRONLY) : O_RDONLY;
    switch (disposition)
    {
    case CREATE_NEW:
        flags |= O_CREAT | O_EXCL;
        break;
    case CREATE_ALWAYS:
        flags |= O_CREAT | O_TRUNC;
        break;
    case OPEN_EXISTING:
        break;
    case OPEN_ALWAYS:
        flags |= O_CREAT;
        break;
    case TRUNCATE_EXISTING:
        flags |= O_TRUNC;
        break;
    default:
        return fail(ERROR_INVALID_PARAMETER, INVALID_HANDLE);
    }
    struct stat sb;
    const bool existed = stat(real.c_str(), &sb) == 0;
    if (write && !(existed && disposition == CREATE_NEW))
        xr_detach_for_write(real, !(flags & O_TRUNC)); // never write through an overlay link into a mod
    const int fd = open(real.c_str(), flags | O_CLOEXEC, 0644);
    if (fd < 0)
        return fail(errno == EEXIST ? ERROR_FILE_EXISTS : from_errno(errno), INVALID_HANDLE);
    if (!existed)
        xr_resolve_invalidate(real.c_str());
    auto *f = new File;
    f->fd = fd;
    f->path = real;
    // a successful CREATE_ALWAYS / OPEN_ALWAYS of an existing file reports ERROR_ALREADY_EXISTS
    g_last_error = existed && (disposition == CREATE_ALWAYS || disposition == OPEN_ALWAYS) ? ERROR_ALREADY_EXISTS : ERROR_SUCCESS;
    return f;
}

WINAPI_EXPORT BOOL CloseHandle(HANDLE h)
{
    File *f = file_of(h);
    if (!f)
        return fail(ERROR_INVALID_HANDLE, 0);
    close(f->fd);
    f->magic = 0;
    delete f;
    return 1;
}

WINAPI_EXPORT BOOL ReadFile(HANDLE h, void *buffer, DWORD size, DWORD *done, void *overlapped)
{
    File *f = file_of(h);
    if (done)
        *done = 0;
    if (!f || overlapped)
        return fail(f ? ERROR_INVALID_PARAMETER : ERROR_INVALID_HANDLE, 0);
    const ssize_t n = read(f->fd, buffer, size);
    if (n < 0)
        return fail(ERROR_READ_FAULT, 0);
    if (done)
        *done = DWORD(n);
    return 1;
}

WINAPI_EXPORT BOOL WriteFile(HANDLE h, const void *buffer, DWORD size, DWORD *done, void *overlapped)
{
    File *f = file_of(h);
    if (done)
        *done = 0;
    if (!f || overlapped)
        return fail(f ? ERROR_INVALID_PARAMETER : ERROR_INVALID_HANDLE, 0);
    const ssize_t n = write(f->fd, buffer, size);
    if (n < 0)
        return fail(ERROR_WRITE_FAULT, 0);
    if (done)
        *done = DWORD(n);
    return 1;
}

WINAPI_EXPORT DWORD GetFileSize(HANDLE h, DWORD *high)
{
    File *f = file_of(h);
    struct stat sb;
    if (!f || fstat(f->fd, &sb) != 0)
        return fail(ERROR_INVALID_HANDLE, INVALID_FILE_ATTRIBUTES);
    if (high)
        *high = DWORD(uint64_t(sb.st_size) >> 32);
    g_last_error = ERROR_SUCCESS;
    return DWORD(sb.st_size);
}

WINAPI_EXPORT DWORD SetFilePointer(HANDLE h, int32_t distance, int32_t *high, DWORD method)
{
    File *f = file_of(h);
    if (!f || method > 2)
        return fail(f ? ERROR_INVALID_PARAMETER : ERROR_INVALID_HANDLE, INVALID_FILE_ATTRIBUTES);
    const int64_t off = high ? int64_t((uint64_t(uint32_t(*high)) << 32) | uint32_t(distance)) : int64_t(distance);
    const off_t r = lseek(f->fd, off, method == 0 ? SEEK_SET : method == 1 ? SEEK_CUR
                                                                           : SEEK_END);
    if (r < 0)
        return fail(ERROR_INVALID_PARAMETER, INVALID_FILE_ATTRIBUTES);
    if (high)
        *high = int32_t(uint64_t(r) >> 32);
    g_last_error = ERROR_SUCCESS;
    return DWORD(r);
}

WINAPI_EXPORT DWORD GetFinalPathNameByHandleA(HANDLE h, char *buffer, DWORD size, DWORD)
{
    File *f = file_of(h);
    if (!f)
        return fail(ERROR_INVALID_HANDLE, 0);
    char real[4096];
    if (!realpath(f->path.c_str(), real)) // through the overlay link: the mod's own file
        return fail(from_errno(errno), 0);
    const DWORD len = DWORD(std::strlen(real));
    if (!buffer || size <= len)
        return fail(ERROR_INSUFFICIENT_BUFFER, len + 1);
    std::memcpy(buffer, real, len + 1);
    g_last_error = ERROR_SUCCESS;
    return len;
}

WINAPI_EXPORT DWORD GetFileAttributesA(const char *name)
{
    if (!name || !*name || drive_path(name))
        return fail(ERROR_FILE_NOT_FOUND, INVALID_FILE_ATTRIBUTES);
    const std::string real = xr_resolve_path(name);
    struct stat sb;
    if (stat(real.c_str(), &sb) != 0)
        return fail(from_errno(errno), INVALID_FILE_ATTRIBUTES);
    g_last_error = ERROR_SUCCESS;
    return attributes_of(real, sb);
}

WINAPI_EXPORT BOOL CreateDirectoryA(const char *name, void *)
{
    if (!name || !*name || drive_path(name))
        return fail(ERROR_PATH_NOT_FOUND, 0);
    const std::string real = xr_resolve_path(name);
    if (mkdir(real.c_str(), 0755) != 0)
        return fail(errno == ENOENT ? ERROR_PATH_NOT_FOUND : from_errno(errno), 0);
    xr_resolve_invalidate(real.c_str());
    return 1;
}

WINAPI_EXPORT BOOL RemoveDirectoryA(const char *name)
{
    if (!name || !*name || drive_path(name))
        return fail(ERROR_PATH_NOT_FOUND, 0);
    const std::string real = xr_resolve_path(name);
    if (rmdir(real.c_str()) != 0)
        return fail(from_errno(errno), 0);
    xr_resolve_invalidate(real.c_str());
    return 1;
}

WINAPI_EXPORT BOOL DeleteFileA(const char *name)
{
    if (!name || !*name || drive_path(name))
        return fail(ERROR_FILE_NOT_FOUND, 0);
    const std::string real = xr_resolve_path(name);
    struct stat sb;
    if (lstat(real.c_str(), &sb) != 0)
        return fail(from_errno(errno), 0);
    if (S_ISDIR(sb.st_mode))
        return fail(ERROR_ACCESS_DENIED, 0);
    // an overlay link goes, the mod's file behind it stays (as MO2 hides a deleted file)
    if (unlink(real.c_str()) != 0)
        return fail(from_errno(errno), 0);
    xr_resolve_invalidate(real.c_str());
    return 1;
}

WINAPI_EXPORT BOOL CopyFileA(const char *src, const char *dest, BOOL fail_if_exists)
{
    if (!src || !dest || drive_path(src) || drive_path(dest))
        return fail(ERROR_PATH_NOT_FOUND, 0);
    const std::string from = xr_resolve_path(src), to = xr_resolve_path(dest);
    const int in = open(from.c_str(), O_RDONLY | O_CLOEXEC);
    if (in < 0)
        return fail(from_errno(errno), 0);
    struct stat sb;
    if (fail_if_exists && lstat(to.c_str(), &sb) == 0)
    {
        close(in);
        return fail(ERROR_FILE_EXISTS, 0);
    }
    xr_detach_for_write(to, false);
    const int out = open(to.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (out < 0)
    {
        const DWORD e = from_errno(errno);
        close(in);
        return fail(e, 0);
    }
    char buf[65536];
    bool ok = true;
    for (ssize_t n; (n = read(in, buf, sizeof(buf))) != 0;)
        if (n < 0 || write(out, buf, size_t(n)) != n)
        {
            ok = false;
            break;
        }
    close(in);
    ok = close(out) == 0 && ok;
    xr_resolve_invalidate(to.c_str());
    return ok ? 1 : fail(ERROR_WRITE_FAULT, 0);
}

WINAPI_EXPORT BOOL MoveFileA(const char *src, const char *dest)
{
    if (!src || !dest || drive_path(src) || drive_path(dest))
        return fail(ERROR_PATH_NOT_FOUND, 0);
    const std::string from = xr_resolve_path(src), to = xr_resolve_path(dest);
    struct stat sb;
    if (lstat(to.c_str(), &sb) == 0)
        return fail(ERROR_ALREADY_EXISTS, 0); // MoveFile does not replace
    if (rename(from.c_str(), to.c_str()) != 0)
        return fail(from_errno(errno), 0);
    xr_resolve_invalidate(from.c_str());
    xr_resolve_invalidate(to.c_str());
    return 1;
}

WINAPI_EXPORT HANDLE FindFirstFileA(const char *pattern, FindData *out)
{
    if (!pattern || !out || drive_path(pattern))
        return fail(ERROR_PATH_NOT_FOUND, INVALID_HANDLE);
    std::string p(pattern);
    for (char &c : p)
        if (c == '\\')
            c = '/';
    const size_t cut = p.rfind('/');
    auto *f = new Find;
    f->base = cut == std::string::npos ? "./" : xr_resolve_path(p.substr(0, cut + 1).c_str());
    if (f->base.empty() || f->base.back() != '/')
        f->base += '/';
    f->mask = cut == std::string::npos ? p : p.substr(cut + 1);
    f->dir = opendir(f->base.c_str());
    if (!f->dir)
    {
        const DWORD e = errno == ENOENT ? ERROR_PATH_NOT_FOUND : from_errno(errno);
        delete f;
        return fail(e, INVALID_HANDLE);
    }
    if (!find_fill(f, out))
    {
        closedir(f->dir);
        delete f;
        return fail(ERROR_FILE_NOT_FOUND, INVALID_HANDLE);
    }
    g_last_error = ERROR_SUCCESS;
    return f;
}

WINAPI_EXPORT BOOL FindNextFileA(HANDLE h, FindData *out)
{
    auto *f = static_cast<Find *>(h);
    if (!h || h == INVALID_HANDLE || f->magic != kFindMagic || !out)
        return fail(ERROR_INVALID_HANDLE, 0);
    return find_fill(f, out) ? 1 : fail(ERROR_NO_MORE_FILES, 0);
}

WINAPI_EXPORT BOOL FindClose(HANDLE h)
{
    auto *f = static_cast<Find *>(h);
    if (!h || h == INVALID_HANDLE || f->magic != kFindMagic)
        return fail(ERROR_INVALID_HANDLE, 0);
    closedir(f->dir);
    f->magic = 0;
    delete f;
    return 1;
}

WINAPI_EXPORT DWORD GetLogicalDrives(void)
{
    return 0; // no drive letters
}

WINAPI_EXPORT DWORD GetSystemDirectoryA(char *buffer, DWORD size)
{
    static const char dir[] = "C:\\Windows\\System32";
    if (!buffer || size < sizeof(dir))
        return sizeof(dir);
    std::memcpy(buffer, dir, sizeof(dir));
    return sizeof(dir) - 1;
}

// ---- text ----
WINAPI_EXPORT int MultiByteToWideChar(unsigned codepage, DWORD, const char *src, int src_len, uint16_t *dest, int dest_len)
{
    const char *from = iconv_name(codepage);
    if (!src || !from || dest_len < 0)
        return fail(ERROR_INVALID_PARAMETER, 0);
    const size_t n = src_len < 0 ? std::strlen(src) + 1 : size_t(src_len); // -1: with the terminator
    const long bytes = convert("UTF-16LE", from, src, n, dest_len ? reinterpret_cast<char *>(dest) : nullptr, size_t(dest_len) * 2);
    if (bytes < 0)
        return fail(dest_len && errno == E2BIG ? ERROR_INSUFFICIENT_BUFFER : ERROR_NO_UNICODE_TRANSLATION, 0);
    return int(bytes / 2);
}

WINAPI_EXPORT int WideCharToMultiByte(unsigned codepage, DWORD, const uint16_t *src, int src_len, char *dest, int dest_len, const char *,
                                      int *)
{
    const char *to = iconv_name(codepage);
    if (!src || !to || dest_len < 0)
        return fail(ERROR_INVALID_PARAMETER, 0);
    size_t n = 0;
    if (src_len < 0)
        while (src[n++])
            ;
    else
        n = size_t(src_len);
    const long bytes = convert(to, "UTF-16LE", reinterpret_cast<const char *>(src), n * 2, dest_len ? dest : nullptr, size_t(dest_len));
    if (bytes < 0)
        return fail(dest_len && errno == E2BIG ? ERROR_INSUFFICIENT_BUFFER : ERROR_NO_UNICODE_TRANSLATION, 0);
    return int(bytes);
}

// ---- time, process ----
WINAPI_EXPORT DWORD GetTickCount(void)
{
    return DWORD(SDL_GetTicks());
}
WINAPI_EXPORT uint64_t GetTickCount64(void)
{
    return SDL_GetTicks();
}
WINAPI_EXPORT BOOL QueryPerformanceCounter(int64_t *v)
{
    if (!v)
        return 0;
    *v = int64_t(SDL_GetPerformanceCounter());
    return 1;
}
WINAPI_EXPORT BOOL QueryPerformanceFrequency(int64_t *v)
{
    if (!v)
        return 0;
    *v = int64_t(SDL_GetPerformanceFrequency());
    return 1;
}
WINAPI_EXPORT void Sleep(DWORD ms)
{
    SDL_Delay(ms);
}
WINAPI_EXPORT DWORD GetCurrentProcessId(void)
{
    return DWORD(getpid());
}
WINAPI_EXPORT void OutputDebugStringA(const char *s)
{
    std::fprintf(stderr, "%s", s ? s : "");
}

// ---- input (user32) ----
WINAPI_EXPORT int16_t GetAsyncKeyState(int vk)
{
    return key_down(vk) ? int16_t(0x8000) : 0;
}
WINAPI_EXPORT int16_t GetKeyState(int vk)
{
    int16_t r = key_down(vk) ? int16_t(0x8000) : 0;
    const SDL_Keymod mod = SDL_GetModState();
    if ((vk == 0x14 && (mod & SDL_KMOD_CAPS)) || (vk == 0x90 && (mod & SDL_KMOD_NUM)) || (vk == 0x91 && (mod & SDL_KMOD_SCROLL)))
        r |= 1; // toggled
    return r;
}

struct WinPoint
{
    int32_t x, y;
};
WINAPI_EXPORT BOOL GetCursorPos(WinPoint *p)
{
    if (!p)
        return 0;
    float x = 0, y = 0;
    SDL_GetGlobalMouseState(&x, &y);
    p->x = int32_t(x);
    p->y = int32_t(y);
    return 1;
}
WINAPI_EXPORT BOOL SetCursorPos(int x, int y)
{
    return SDL_WarpMouseGlobal(float(x), float(y)) ? 1 : 0;
}

WINAPI_EXPORT int GetSystemMetrics(int index)
{
    const SDL_DisplayMode *m = SDL_GetCurrentDisplayMode(SDL_GetPrimaryDisplay());
    if (index == 0) // SM_CXSCREEN
        return m ? m->w : 0;
    if (index == 1) // SM_CYSCREEN
        return m ? m->h : 0;
    return 0;
}

WINAPI_EXPORT int MessageBoxA(void *, const char *text, const char *caption, unsigned)
{
    // a modal box would stop the game loop; the log keeps the message
    std::fprintf(stderr, "! MessageBox [%s]: %s\n", caption ? caption : "", text ? text : "");
    return 1; // IDOK
}

// ---- clipboard (CF_TEXT only) ----
WINAPI_EXPORT BOOL OpenClipboard(void *)
{
    if (g_clip_open)
        return fail(ERROR_ACCESS_DENIED, 0);
    g_clip_open = true;
    return 1;
}
WINAPI_EXPORT BOOL CloseClipboard(void)
{
    g_clip_open = false;
    return 1;
}
WINAPI_EXPORT BOOL EmptyClipboard(void)
{
    return g_clip_open && SDL_SetClipboardText("") ? 1 : 0;
}
WINAPI_EXPORT HANDLE GetClipboardData(unsigned format)
{
    if (!g_clip_open || format != 1) // CF_TEXT
        return nullptr;
    char *t = SDL_GetClipboardText(); // UTF-8
    const std::string utf8 = t ? t : "";
    SDL_free(t);
    std::string ansi(utf8.size() + 1, '\0');
    const long n = convert("CP1251//TRANSLIT", "UTF-8", utf8.c_str(), utf8.size() + 1, ansi.data(), ansi.size());
    g_clip.text = n > 0 ? std::string(ansi.c_str()) : utf8;
    return &g_clip;
}
WINAPI_EXPORT HANDLE SetClipboardData(unsigned format, HANDLE data)
{
    Clip *c = clip_of(data);
    if (!g_clip_open || format != 1 || !c)
        return nullptr;
    std::string utf8(c->text.size() * 2 + 1, '\0');
    const long n = convert("UTF-8", "CP1251", c->text.c_str(), c->text.size() + 1, utf8.data(), utf8.size());
    SDL_SetClipboardText(n > 0 ? utf8.c_str() : c->text.c_str());
    return data;
}
// memory a mod fills with clipboard text: GlobalAlloc -> GlobalLock -> write -> GlobalUnlock -> SetClipboardData
WINAPI_EXPORT HANDLE GlobalAlloc(unsigned, size_t bytes)
{
    auto *c = new Clip;
    c->text.assign(bytes, '\0');
    return c;
}
WINAPI_EXPORT void *GlobalLock(HANDLE h)
{
    Clip *c = clip_of(h);
    return c ? c->text.data() : nullptr;
}
WINAPI_EXPORT BOOL GlobalUnlock(HANDLE h)
{
    Clip *c = clip_of(h);
    if (c && c != &g_clip)
        c->text.resize(std::strlen(c->text.c_str())); // the mod wrote a C string into it
    return 0;                                         // the lock count reached zero
}
WINAPI_EXPORT HANDLE GlobalFree(HANDLE h)
{
    Clip *c = clip_of(h);
    if (c && c != &g_clip)
    {
        c->magic = 0;
        delete c;
    }
    return nullptr;
}
