// File system imports. Guest device roots map onto host directories.
#include "kernel.h"
#include "filesystem.h"
#include "guest/host.h"
#include "xdvdfs.h"
#include "host/settings.h"
#include <algorithm>
#include <map>
#include <shared_mutex>
#ifndef _WIN32
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>
#endif

using namespace lc;

namespace {

struct Mount {
    std::filesystem::path directory;
    std::shared_ptr<DiscImage> disc;
};
std::shared_mutex mountMutex;
std::map<std::string, Mount> mounts;
std::map<std::string, std::filesystem::path> overrides;  // lowercase disc path -> host file

// Where a guest path leads: a host file or directory, or an entry of a disc image.
struct Location {
    std::filesystem::path host;
    std::shared_ptr<DiscImage> disc;
    std::string discPath;  // '/' separated, relative to the disc root
};

std::string lower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return char(tolower(c)); });
    return text;
}

struct FileObject : KernelObject {
    FileObject() : KernelObject(Kind::File) {}
    ~FileObject() override { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
    HANDLE handle = INVALID_HANDLE_VALUE;
    std::filesystem::path path;
    std::shared_ptr<DiscImage> disc;  // files on a disc image: no handle
    std::string discPath;
    DiscImage::Entry entry;
    std::string guestPath;
    bool directory = false;
    bool skippedIntro = false;  // a startup logo served as the black clip at 100x speed
    std::mutex mutex;
    uint64_t position = 0;
    // NtQueryDirectoryFile: the entries, listed at the first query (or a restart).
    struct Listed { std::string name; uint64_t size; bool directory; FILETIME time; };
    std::vector<Listed> listing;
    size_t listCursor = 0;
    bool listed = false;
};

uint64_t fileTime(const FILETIME& time) { return uint64_t(time.dwHighDateTime) << 32 | time.dwLowDateTime; }

// FILE_NETWORK_OPEN_INFORMATION (56 bytes).
void writeNetworkOpenInfo(uint32_t info, const WIN32_FILE_ATTRIBUTE_DATA& data) {
    const uint64_t size = uint64_t(data.nFileSizeHigh) << 32 | data.nFileSizeLow;
    store64(info + 0, fileTime(data.ftCreationTime));
    store64(info + 8, fileTime(data.ftLastAccessTime));
    store64(info + 16, fileTime(data.ftLastWriteTime));
    store64(info + 24, fileTime(data.ftLastWriteTime));
    store64(info + 32, (size + 0xFFF) & ~0xFFFull);
    store64(info + 40, size);
    const bool directory = data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY;
    store32(info + 48, directory ? 0x10 : 0x80);
    store32(info + 52, 0);
}

void completeIo(uint32_t ioStatus, uint32_t status, uint32_t information) {
    if (!ioStatus) return;
    store32(ioStatus, status);
    store32(ioStatus + 4, information);
}

// Attributes of a host path or disc entry, in the host's form.
bool attributeData(const Location& location, WIN32_FILE_ATTRIBUTE_DATA& data) {
    data = {};
    if (!location.disc) return GetFileAttributesExW(location.host.c_str(), GetFileExInfoStandard, &data);
    const DiscImage::Entry* entry = location.disc->find(location.discPath);
    if (!entry) return false;
    data.dwFileAttributes = entry->directory ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
    data.ftCreationTime = data.ftLastAccessTime = data.ftLastWriteTime = location.disc->fileTime();
    data.nFileSizeHigh = DWORD(entry->size >> 32);
    data.nFileSizeLow = DWORD(entry->size);
    return true;
}

bool resolveLocation(const std::string& guestPath, Location& location);

// OBJECT_ATTRIBUTES { root directory handle; ANSI_STRING* name; attributes }
bool resolveAttributes(uint32_t attributes, Location& location, std::string& guestName) {
    const uint32_t root = load32(attributes);
    guestName = loadAnsiString(load32(attributes + 4));
    if (root) {
        auto object = lookupHandleAs<FileObject>(root);
        if (object) {
            std::string relative = guestName;
            std::replace(relative.begin(), relative.end(), '\\', '/');
            while (!relative.empty() && relative.front() == '/') relative.erase(relative.begin());
            location = {};
            if (object->disc) {
                location.disc = object->disc;
                location.discPath = object->discPath.empty() ? relative : object->discPath + "/" + relative;
            } else {
                location.host = object->path / std::filesystem::u8path(relative);
            }
            return true;
        }
    }
    return resolveLocation(guestName, location);
}

// The black clip's Bink header says 30 frames at 30/1 fps: 3000/1 plays it in 10 ms.
void speedUpIntro(const FileObject& file, uint64_t position, uint8_t* data, int64_t count) {
    constexpr uint64_t kFrameRate = 0x1C;  // u32 little-endian numerator
    if (!file.skippedIntro || count <= 0 || position > kFrameRate || position + uint64_t(count) < kFrameRate + 4) return;
    const uint32_t fast = 3000;
    std::memcpy(data + (kFrameRate - position), &fast, 4);
}

bool isIntroMovie(const std::string& discPath) {
    std::string path = discPath;
    std::transform(path.begin(), path.end(), path.begin(), [](unsigned char c) { return char(tolower(c)); });
    return path.rfind("ashgame/movies/cl_", 0) == 0 && path.size() > 4 && path.compare(path.size() - 4, 4, ".bik") == 0;
}

// Disc images are read-only: files and directories open as they are, nothing is created.
uint32_t openDiscFile(PPCContext& ctx, uint32_t handleOut, uint32_t access, const Location& location,
                      const std::string& guestName, uint32_t ioStatus, uint32_t disposition, uint32_t options) {
    const DiscImage::Entry* entry = location.disc->find(location.discPath);
    const bool wantDirectory = options & 0x1, wantFile = options & 0x40;
    const bool write = access & (0x40000000 | 0x2 | 0x4 | 0x10000);
    uint32_t status = kStatusSuccess;
    // The startup logos (TITLELOGO_PL plays Movies/CL_Warner, CL_Kadokawa, CL_GhM, CL_UTech and
    // CL_Scaleform) open as the disc's 5 KB black clip, so the title screen follows within a
    // second. (A missing logo movie hangs the logo level.)
    bool skippedIntro = false;
    if (entry && host::settings().skipIntro && isIntroMovie(location.discPath))
        if (const DiscImage::Entry* black = location.disc->find("AshGame/Movies/LS_CM_Black.bik")) {
            entry = black;
            skippedIntro = true;
        }
    if (!entry) {
        const size_t slash = location.discPath.find_last_of('/');
        const DiscImage::Entry* parent =
            location.disc->find(slash == std::string::npos ? std::string() : location.discPath.substr(0, slash));
        status = disposition == 1 || disposition == 4 ? (parent ? kStatusObjectNameNotFound : kStatusObjectPathNotFound)
                                                      : kStatusAccessDenied;
    } else if (wantFile && entry->directory) {
        status = kStatusFileIsADirectory;
    } else if (wantDirectory && !entry->directory) {
        status = kStatusNotADirectory;
    } else if (disposition == 2) {
        status = kStatusObjectNameCollision;
    } else if (write || disposition == 0 || disposition == 4 || disposition == 5) {
        status = kStatusAccessDenied;
    }
    if (status != kStatusSuccess) {
        LC_TRACE("file", "[file] open %s -> %08X", guestName.c_str(), status);
        completeIo(ioStatus, status, 0);
        return status;
    }
    auto object = std::make_shared<FileObject>();
    object->disc = location.disc;
    object->discPath = location.discPath;
    object->entry = *entry;
    object->guestPath = guestName;
    object->directory = entry->directory;
    object->skippedIntro = skippedIntro;
    store32(handleOut, createHandle(object));
    completeIo(ioStatus, kStatusSuccess, 1);  // FILE_OPENED
    LC_TRACE("file", "[file] open %s ok (disc)", guestName.c_str());
    if (traceEnabled("bt")) logf("[bt] open %s from%s", guestName.c_str(), guestBacktrace(ctx).c_str());
    return kStatusSuccess;
}

uint32_t openFile(PPCContext& ctx, uint32_t handleOut, uint32_t access, uint32_t attributes, uint32_t ioStatus,
                  uint32_t disposition, uint32_t options) {
    Location location;
    std::string guestName;
    if (!resolveAttributes(attributes, location, guestName)) {
        LC_TRACE("file", "[file] unmapped path %s", guestName.c_str());
        completeIo(ioStatus, kStatusObjectPathNotFound, 0);
        return kStatusObjectPathNotFound;
    }
    if (location.disc) return openDiscFile(ctx, handleOut, access, location, guestName, ioStatus, disposition, options);
    const std::filesystem::path& path = location.host;
    const DWORD attributesOnDisk = GetFileAttributesW(path.c_str());
    const bool exists = attributesOnDisk != INVALID_FILE_ATTRIBUTES;
    const bool isDirectory = exists && (attributesOnDisk & FILE_ATTRIBUTE_DIRECTORY);
    const bool wantDirectory = options & 0x1;     // FILE_DIRECTORY_FILE
    const bool wantFile = options & 0x40;         // FILE_NON_DIRECTORY_FILE
    uint32_t status = kStatusSuccess, information = 1;  // FILE_OPENED

    if (exists && wantFile && isDirectory) status = kStatusFileIsADirectory;
    else if (exists && wantDirectory && !isDirectory) status = kStatusNotADirectory;
    else if (!exists && (disposition == 1 || disposition == 4)) {
        status = std::filesystem::exists(path.parent_path()) ? kStatusObjectNameNotFound : kStatusObjectPathNotFound;
    } else if (exists && disposition == 2) {
        status = kStatusObjectNameCollision;
    }
    if (status != kStatusSuccess) {
        LC_TRACE("file", "[file] open %s -> %08X", guestName.c_str(), status);
        completeIo(ioStatus, status, 0);
        return status;
    }

    auto object = std::make_shared<FileObject>();
    object->path = path;
    object->guestPath = guestName;
    if (isDirectory || (!exists && wantDirectory)) {
        if (!exists) {
            std::error_code error;
            std::filesystem::create_directories(path, error);
            information = 2;  // FILE_CREATED
        }
        object->directory = true;
    } else {
        const bool write = access & (0x40000000 | 0x2 | 0x4 | 0x10000);  // GENERIC_WRITE, FILE_WRITE_DATA, APPEND, DELETE
        DWORD creation = OPEN_EXISTING;
        switch (disposition) {
        case 0: creation = CREATE_ALWAYS; information = 3; break;           // supersede
        case 2: creation = CREATE_NEW; information = 2; break;              // create
        case 3: creation = OPEN_ALWAYS; information = exists ? 1 : 2; break;
        case 4: creation = TRUNCATE_EXISTING; information = 3; break;       // overwrite
        case 5: creation = CREATE_ALWAYS; information = exists ? 3 : 2; break;
        default: break;
        }
        object->handle = CreateFileW(path.c_str(), GENERIC_READ | (write ? GENERIC_WRITE : 0),
                                     FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, creation,
                                     FILE_ATTRIBUTE_NORMAL, nullptr);
        if (object->handle == INVALID_HANDLE_VALUE) {
            status = GetLastError() == ERROR_ACCESS_DENIED ? kStatusAccessDenied : kStatusObjectNameNotFound;
            completeIo(ioStatus, status, 0);
            return status;
        }
    }
    store32(handleOut, createHandle(object));
    completeIo(ioStatus, kStatusSuccess, information);
    LC_TRACE("file", "[file] open %s ok", guestName.c_str());
    if (traceEnabled("bt")) logf("[bt] open %s from%s", guestName.c_str(), guestBacktrace(ctx).c_str());
    (void)ctx;
    return kStatusSuccess;
}

void signalCompletion(uint32_t event, uint32_t apcRoutine, uint32_t apcContext, uint32_t ioStatus) {
    if (event) {
        auto object = lookupHandle(event);
        if (object && object->dispatcher) setEvent(object->dispatcher);
    }
    if (apcRoutine) queueApc(currentThread(), Apc{apcRoutine, {apcContext, ioStatus, 0}});
}

}  // namespace

namespace lc {

// LOLLIPOP_OVERRIDE_DIR: every file under it replaces the disc file at the same relative path.
void loadOverrideDirectory(const std::string& root) {
    static bool loaded = false;
    const char* dir = getenv("LOLLIPOP_OVERRIDE_DIR");
    if ((lower(root) != "game" && lower(root) != "d") || loaded || !dir || !*dir) return;
    loaded = true;
    std::error_code error;
    const std::filesystem::path base = std::filesystem::u8path(dir);
    for (auto it = std::filesystem::recursive_directory_iterator(base, error); !error && it != std::filesystem::recursive_directory_iterator(); it.increment(error)) {
        if (!it->is_regular_file(error)) continue;
        const std::string relative = std::filesystem::relative(it->path(), base, error).generic_string();
        setFileOverride(relative, it->path());
        logf("[io] override %s", relative.c_str());
    }
}

void mountDevice(const std::string& root, const std::filesystem::path& directory) {
    {
        std::unique_lock lock(mountMutex);
        mounts[lower(root)] = Mount{directory, nullptr};
    }
    loadOverrideDirectory(root);
}

void mountDevice(const std::string& root, std::shared_ptr<DiscImage> disc) {
    {
        std::unique_lock lock(mountMutex);
        mounts[lower(root)] = Mount{{}, std::move(disc)};
    }
    loadOverrideDirectory(root);
}

void unmountDevice(const std::string& root) {
    std::unique_lock lock(mountMutex);
    mounts.erase(lower(root));
}

void setFileOverride(const std::string& discPath, const std::filesystem::path& hostPath) {
    std::string key = lower(discPath);
    std::replace(key.begin(), key.end(), '\\', '/');
    std::unique_lock lock(mountMutex);
    if (hostPath.empty()) overrides.erase(key);
    else overrides[key] = hostPath;
}

bool resolveGuestPath(const std::string& guestPath, std::filesystem::path& hostPath) {
    Location location;
    if (!resolveLocation(guestPath, location) || location.disc) return false;
    hostPath = location.host;
    return true;
}

}  // namespace lc

namespace {

bool resolveLocation(const std::string& guestPath, Location& location) {
    std::string path = guestPath;
    std::replace(path.begin(), path.end(), '/', '\\');
    std::string rootName, rest;
    const std::string lowered = lower(path);
    if (lowered.rfind("\\device\\cdrom0", 0) == 0) {
        rootName = "game";
        rest = path.substr(14);
    } else if (const size_t colon = path.find(':'); colon != std::string::npos) {
        rootName = lower(path.substr(0, colon));
        while (!rootName.empty() && rootName.front() == '\\') rootName.erase(rootName.begin());
        rest = path.substr(colon + 1);
    } else {
        return false;
    }
    Mount mount;
    {
        std::shared_lock lock(mountMutex);
        auto it = mounts.find(rootName);
        if (it == mounts.end()) return false;
        mount = it->second;
    }
    location = {};
    location.disc = mount.disc;
    std::filesystem::path result = mount.directory;
    std::string relative;
    size_t start = 0;
    while (start <= rest.size()) {
        const size_t end = rest.find('\\', start);
        const std::string part = rest.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (part == "..") return false;
        if (!part.empty() && part != ".") {
            relative += (relative.empty() ? "" : "/") + part;
            if (mount.disc) location.discPath = relative;
            else result /= std::filesystem::u8path(part);
        }
        if (end == std::string::npos) break;
        start = end + 1;
    }
    location.host = result;
    if (rootName == "game" || rootName == "d") {  // the title reads the disc through D:
        std::shared_lock lock(mountMutex);
        if (auto it = overrides.find(lower(relative)); it != overrides.end()) {
            location.disc = nullptr;
            location.discPath.clear();
            location.host = it->second;
        }
    }
    return true;
}

}  // namespace

LC_IMPORT(NtCreateFile) {
    // (handle*, access, attributes*, ioStatus*, allocationSize*, fileAttributes,
    //  shareAccess, disposition, options [stack])
    const uint32_t options = load32(ctx.r1.u32 + 0x54);
    ctx.r3.u64 = openFile(ctx, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r10.u32, options);
}

LC_IMPORT(NtOpenFile) {
    // (handle*, access, attributes*, ioStatus*, shareAccess, options)
    ctx.r3.u64 = openFile(ctx, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, 1, ctx.r8.u32);
}

LC_IMPORT(NtReadFile) {
    // (handle, event, apcRoutine, apcContext, ioStatus*, buffer, length, offset*)
    auto file = lookupHandleAs<FileObject>(ctx.r3.u32);
    if (!file || file->directory) { ctx.r3.u64 = kStatusInvalidHandle; return; }
    const uint32_t ioStatus = ctx.r7.u32, buffer = ctx.r8.u32, length = ctx.r9.u32;
    std::lock_guard lock(file->mutex);
    if (ctx.r10.u32) {
        const uint64_t offset = load64(ctx.r10.u32);
        if (offset != 0xFFFFFFFFFFFFFFFEull) file->position = offset;  // -2: use the file pointer
    }
    DWORD read = 0;
    BOOL ok = TRUE;
    memory->prepareHostWrite(buffer, length);  // ReadFile cannot write write-watched pages
    if (file->disc) {
        const int64_t count = file->disc->read(file->entry, file->position, memory->host(buffer), length);
        speedUpIntro(*file, file->position, memory->host(buffer), count);
        ok = count >= 0;
        read = ok ? DWORD(count) : 0;
        if (!ok) SetLastError(ERROR_READ_FAULT);
    } else {
        OVERLAPPED overlapped{};
        overlapped.Offset = uint32_t(file->position);
        overlapped.OffsetHigh = uint32_t(file->position >> 32);
        ok = ReadFile(file->handle, memory->host(buffer), length, &read, &overlapped);
    }
    file->position += read;
    const uint32_t status = !ok && GetLastError() != ERROR_HANDLE_EOF ? kStatusUnsuccessful
                          : (read == 0 && length) ? kStatusEndOfFile : kStatusSuccess;
    LC_TRACE("io", "[io] read %s @%llX len %X -> %X into %08X (lr %08X)", file->guestPath.c_str(),
             (unsigned long long)(file->position - read), length, read, buffer, uint32_t(ctx.lr));
    completeIo(ioStatus, status, read);
    signalCompletion(ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ioStatus);
    ctx.r3.u64 = status;
}

LC_IMPORT(NtWriteFile) {
    // (handle, event, apcRoutine, apcContext, ioStatus*, buffer, length, offset*)
    auto file = lookupHandleAs<FileObject>(ctx.r3.u32);
    if (!file || file->directory) { ctx.r3.u64 = kStatusInvalidHandle; return; }
    const uint32_t ioStatus = ctx.r7.u32, buffer = ctx.r8.u32, length = ctx.r9.u32;
    if (file->disc) {
        completeIo(ioStatus, kStatusAccessDenied, 0);
        ctx.r3.u64 = kStatusAccessDenied;
        return;
    }
    std::lock_guard lock(file->mutex);
    if (ctx.r10.u32) {
        const uint64_t offset = load64(ctx.r10.u32);
        if (offset != 0xFFFFFFFFFFFFFFFEull) file->position = offset;
    }
    OVERLAPPED overlapped{};
    overlapped.Offset = uint32_t(file->position);
    overlapped.OffsetHigh = uint32_t(file->position >> 32);
    DWORD written = 0;
    const BOOL ok = WriteFile(file->handle, memory->host(buffer), length, &written, &overlapped);
    file->position += written;
    const uint32_t status = ok ? kStatusSuccess : kStatusUnsuccessful;
    completeIo(ioStatus, status, written);
    signalCompletion(ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ioStatus);
    ctx.r3.u64 = status;
}

LC_IMPORT(NtFlushBuffersFile) {
    auto file = lookupHandleAs<FileObject>(ctx.r3.u32);
    if (file && !file->directory && !file->disc) FlushFileBuffers(file->handle);
    completeIo(ctx.r4.u32, kStatusSuccess, 0);
    ctx.r3.u64 = file ? kStatusSuccess : kStatusInvalidHandle;
}

LC_IMPORT(NtQueryInformationFile) {
    // (handle, ioStatus*, info, length, class)
    auto file = lookupHandleAs<FileObject>(ctx.r3.u32);
    if (!file) { ctx.r3.u64 = kStatusInvalidHandle; return; }
    const uint32_t ioStatus = ctx.r4.u32, info = ctx.r5.u32, length = ctx.r6.u32, infoClass = ctx.r7.u32;
    WIN32_FILE_ATTRIBUTE_DATA data{};
    attributeData(Location{file->path, file->disc, file->discPath}, data);
    const uint64_t size = uint64_t(data.nFileSizeHigh) << 32 | data.nFileSizeLow;
    uint32_t written = 0;
    switch (infoClass) {
    case 5:  // FileStandardInformation
        store64(info + 0, (size + 0xFFF) & ~0xFFFull);
        store64(info + 8, size);
        store32(info + 16, 1);
        *memory->host(info + 20) = 0;
        *memory->host(info + 21) = file->directory;
        written = 24;
        break;
    case 14:  // FilePositionInformation
        store64(info, file->position);
        written = 8;
        break;
    case 34:  // FileNetworkOpenInformation
        writeNetworkOpenInfo(info, data);
        written = 56;
        break;
    case 4:  // FileBasicInformation
        store64(info + 0, fileTime(data.ftCreationTime));
        store64(info + 8, fileTime(data.ftLastAccessTime));
        store64(info + 16, fileTime(data.ftLastWriteTime));
        store64(info + 24, fileTime(data.ftLastWriteTime));
        store32(info + 32, file->directory ? 0x10 : 0x80);
        written = 40;
        break;
    case 26:  // file sector information: where the file starts on the disc
        store32(info, file->disc ? uint32_t(file->entry.offset / 2048) : 0);
        written = 4;
        break;
    default:
        logf("[file] NtQueryInformationFile %s: class %u (length %u) not supported, lr %08X", file->guestPath.c_str(),
             infoClass, length, uint32_t(ctx.lr));
        completeIo(ioStatus, 0xC0000003, 0);  // STATUS_INVALID_INFO_CLASS
        ctx.r3.u64 = 0xC0000003;
        return;
    }
    completeIo(ioStatus, kStatusSuccess, written);
    ctx.r3.u64 = kStatusSuccess;
}

LC_IMPORT(NtSetInformationFile) {
    // (handle, ioStatus*, info, length, class)
    auto file = lookupHandleAs<FileObject>(ctx.r3.u32);
    if (!file) { ctx.r3.u64 = kStatusInvalidHandle; return; }
    const uint32_t ioStatus = ctx.r4.u32, info = ctx.r5.u32, infoClass = ctx.r7.u32;
    if (file->disc && infoClass != 14 && infoClass != 4) {  // a disc changes only the file pointer
        completeIo(ioStatus, kStatusAccessDenied, 0);
        ctx.r3.u64 = kStatusAccessDenied;
        return;
    }
    switch (infoClass) {
    case 14:  // FilePositionInformation
        file->position = load64(info);
        break;
    case 19:  // FileAllocationInformation
    case 20: {  // FileEndOfFileInformation
        FILE_END_OF_FILE_INFO end{};
        end.EndOfFile.QuadPart = int64_t(load64(info));
        if (infoClass == 20) SetFileInformationByHandle(file->handle, FileEndOfFileInfo, &end, sizeof(end));
        break;
    }
    case 13:  // FileDispositionInformation
        if (*memory->host(info)) {
            CloseHandle(file->handle);
            file->handle = INVALID_HANDLE_VALUE;
            std::error_code error;
            std::filesystem::remove(file->path, error);
        }
        break;
    case 4:  // FileBasicInformation
        break;
    default:
        fatal("NtSetInformationFile class %u", infoClass);
    }
    completeIo(ioStatus, kStatusSuccess, 0);
    ctx.r3.u64 = kStatusSuccess;
}

LC_IMPORT(NtQueryFullAttributesFile) {
    // (attributes*, FILE_NETWORK_OPEN_INFORMATION*)
    Location location;
    std::string guestName;
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!resolveAttributes(ctx.r3.u32, location, guestName) || !attributeData(location, data)) {
        LC_TRACE("file", "[file] attributes %s -> not found", guestName.c_str());
        ctx.r3.u64 = kStatusObjectNameNotFound;
        return;
    }
    writeNetworkOpenInfo(ctx.r4.u32, data);
    ctx.r3.u64 = kStatusSuccess;
}

LC_IMPORT(NtQueryVolumeInformationFile) {
    // (handle, ioStatus*, info, length, class)
    const uint32_t ioStatus = ctx.r4.u32, info = ctx.r5.u32, infoClass = ctx.r7.u32;
    uint32_t written = 0;
    switch (infoClass) {
    case 1:  // FileFsVolumeInformation
        store64(info + 0, 0);
        store32(info + 8, 0x54454E43);  // serial
        store32(info + 12, 0);
        *memory->host(info + 16) = 0;
        written = 18;
        break;
    case 3:  // FileFsSizeInformation: plenty of free space
        store64(info + 0, 0x100000);
        store64(info + 8, 0x80000);
        store32(info + 16, 32);
        store32(info + 20, 512);
        written = 24;
        break;
    case 5: {  // FileFsAttributeInformation
        store32(info + 0, 0x6);
        store32(info + 4, 255);
        const char16_t name[] = u"FATX";
        store32(info + 8, 8);
        for (int i = 0; i < 4; ++i) store16(info + 12 + i * 2, uint16_t(name[i]));
        written = 20;
        break;
    }
    default:
        fatal("NtQueryVolumeInformationFile class %u", infoClass);
    }
    completeIo(ioStatus, kStatusSuccess, written);
    ctx.r3.u64 = kStatusSuccess;
}

// ---- Imports added for Lollipop Chainsaw ----------------------------------------

namespace {
// Case-insensitive match of a name against a pattern with * and ?.
bool matchPattern(const char* pattern, const char* name) {
    if (!*pattern) return !*name;
    if (*pattern == '*') return matchPattern(pattern + 1, name) || (*name && matchPattern(pattern, name + 1));
    if (!*name) return false;
    if (*pattern != '?' && tolower((unsigned char)*pattern) != tolower((unsigned char)*name)) return false;
    return matchPattern(pattern + 1, name + 1);
}

void listDirectory(FileObject& file) {
    file.listed = true;
    file.listing.clear();
    if (file.disc) {
        for (const DiscImage::Entry* entry : file.disc->list(file.discPath))
            file.listing.push_back({entry->name, entry->size, entry->directory, file.disc->fileTime()});
        return;
    }
#ifndef _WIN32
    if (DIR* directory = opendir(file.path.c_str())) {
        while (const dirent* entry = readdir(directory)) {
            if (!std::strcmp(entry->d_name, ".") || !std::strcmp(entry->d_name, "..")) continue;
            struct stat info{};
            if (stat((file.path / entry->d_name).c_str(), &info) != 0) continue;
            file.listing.push_back({std::string(entry->d_name), uint64_t(info.st_size), S_ISDIR(info.st_mode) != 0,
                                    lc::compat::fileTime(info.st_mtim)});
        }
        closedir(directory);
    }
#else
    WIN32_FIND_DATAW data;
    HANDLE find = FindFirstFileW((file.path / L"*").c_str(), &data);
    if (find == INVALID_HANDLE_VALUE) return;
    do {
        if (!wcscmp(data.cFileName, L".") || !wcscmp(data.cFileName, L"..")) continue;
        const auto u8 = std::filesystem::path(data.cFileName).u8string();
        file.listing.push_back({std::string(u8.begin(), u8.end()),
                                uint64_t(data.nFileSizeHigh) << 32 | data.nFileSizeLow,
                                (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0, data.ftLastWriteTime});
    } while (FindNextFileW(find, &data));
    FindClose(find);
#endif
}
}  // namespace

LC_IMPORT(NtQueryDirectoryFile) {
    // (handle, event, apcRoutine, apcContext, ioStatus*, info, length, fileMask ANSI_STRING*,
    //  restartScan [stack]). Returns one FILE_DIRECTORY_INFORMATION (ANSI name) per call.
    auto file = lookupHandleAs<FileObject>(ctx.r3.u32);
    if (!file || !file->directory) { ctx.r3.u64 = kStatusInvalidHandle; return; }
    const uint32_t ioStatus = ctx.r7.u32, info = ctx.r8.u32, length = ctx.r9.u32;
    const std::string mask = ctx.r10.u32 ? loadAnsiString(ctx.r10.u32) : std::string("*");
    const bool restart = load32(ctx.r1.u32 + 0x54) & 0xFF;
    std::lock_guard lock(file->mutex);
    if (!file->listed || restart) {
        listDirectory(*file);
        file->listCursor = 0;
    }
    while (file->listCursor < file->listing.size() &&
           !matchPattern(mask.empty() ? "*" : mask.c_str(), file->listing[file->listCursor].name.c_str()))
        ++file->listCursor;
    if (file->listCursor >= file->listing.size()) {
        completeIo(ioStatus, kStatusNoMoreFiles, 0);
        ctx.r3.u64 = kStatusNoMoreFiles;
        return;
    }
    const auto& item = file->listing[file->listCursor];
    const uint32_t needed = 0x40 + uint32_t(item.name.size());
    if (length < needed) {
        completeIo(ioStatus, kStatusBufferTooSmall, 0);
        ctx.r3.u64 = kStatusBufferTooSmall;
        return;
    }
    ++file->listCursor;
    const uint64_t time = fileTime(item.time);
    store32(info + 0, 0);
    store32(info + 4, 0);
    store64(info + 8, time);
    store64(info + 16, time);
    store64(info + 24, time);
    store64(info + 32, time);
    store64(info + 40, item.size);
    store64(info + 48, (item.size + 0xFFF) & ~0xFFFull);
    store32(info + 56, item.directory ? 0x10 : 0x80);
    store32(info + 60, uint32_t(item.name.size()));
    std::memcpy(memory->host(info + 64), item.name.data(), item.name.size());
    LC_TRACE("file", "[file] list %s: %s", file->guestPath.c_str(), item.name.c_str());
    completeIo(ioStatus, kStatusSuccess, needed);
    signalCompletion(ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ioStatus);
    ctx.r3.u64 = kStatusSuccess;
}

namespace {
// Scatter/gather I/O: an array of 8-byte FILE_SEGMENT_ELEMENTs, one 4 KiB page each
// (the page address in the low word).
uint32_t segmentIo(PPCContext& ctx, bool write) {
    auto file = lookupHandleAs<FileObject>(ctx.r3.u32);
    if (!file || file->directory) return kStatusInvalidHandle;
    const uint32_t ioStatus = ctx.r7.u32, segments = ctx.r8.u32, length = ctx.r9.u32;
    if (write && file->disc) {
        completeIo(ioStatus, kStatusAccessDenied, 0);
        return kStatusAccessDenied;
    }
    std::lock_guard lock(file->mutex);
    if (ctx.r10.u32) {
        const uint64_t offset = load64(ctx.r10.u32);
        if (offset != 0xFFFFFFFFFFFFFFFEull) file->position = offset;
    }
    uint32_t done = 0;
    bool ok = true;
    for (uint32_t index = 0; done < length && ok; ++index) {
        const uint32_t page = uint32_t(load64(segments + index * 8));
        const uint32_t count = (std::min)(length - done, 0x1000u);
        DWORD moved = 0;
        if (file->disc) {
            memory->prepareHostWrite(page, count);
            const int64_t got = file->disc->read(file->entry, file->position, memory->host(page), count);
            speedUpIntro(*file, file->position, memory->host(page), got);
            ok = got >= 0;
            moved = ok ? DWORD(got) : 0;
        } else {
            OVERLAPPED overlapped{};
            overlapped.Offset = uint32_t(file->position);
            overlapped.OffsetHigh = uint32_t(file->position >> 32);
            if (write) {
                ok = WriteFile(file->handle, memory->host(page), count, &moved, &overlapped);
            } else {
                memory->prepareHostWrite(page, count);
                ok = ReadFile(file->handle, memory->host(page), count, &moved, &overlapped) ||
                     GetLastError() == ERROR_HANDLE_EOF;
            }
        }
        file->position += moved;
        done += moved;
        if (moved < count) break;
    }
    const uint32_t status = !ok ? kStatusUnsuccessful
                          : (!write && done == 0 && length) ? kStatusEndOfFile
                                                            : kStatusSuccess;
    LC_TRACE("io", "[io] %s %s len %X -> %X", write ? "gather" : "scatter", file->guestPath.c_str(), length, done);
    completeIo(ioStatus, status, done);
    signalCompletion(ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ioStatus);
    return status;
}

// "\??\name:" -> "name"
std::string linkName(std::string link) {
    if (lower(link).rfind("\\??\\", 0) == 0) link = link.substr(4);
    while (!link.empty() && (link.back() == ':' || link.back() == '\\')) link.pop_back();
    return link;
}
}  // namespace

LC_IMPORT(NtReadFileScatter) { ctx.r3.u64 = segmentIo(ctx, false); }
LC_IMPORT(NtWriteFileGather) { ctx.r3.u64 = segmentIo(ctx, true); }

LC_IMPORT(NtDeviceIoControlFile) {
    // (handle, event, apcRoutine, apcContext, ioStatus*, code, input, inputLength, output, outputLength)
    LC_TRACE("io", "[io] NtDeviceIoControlFile code %08X (unsupported) lr %08X", ctx.r8.u32, uint32_t(ctx.lr));
    completeIo(ctx.r7.u32, kStatusNotSupported, 0);
    ctx.r3.u64 = kStatusNotSupported;
}

// Symbolic links: the link becomes a mount of whatever its target resolves to. Device
// paths without a drive letter (\Device\Harddisk0\Partition1) match an existing mount
// whose name appears in them.
LC_IMPORT(ObCreateSymbolicLink) {
    // (link ANSI_STRING*, target ANSI_STRING*)
    const std::string link = linkName(loadAnsiString(ctx.r3.u32));
    const std::string target = loadAnsiString(ctx.r4.u32);
    std::string path = target;
    if (path.find(':') == std::string::npos && lower(path).rfind("\\device\\cdrom0", 0) != 0) {
        std::shared_lock lock(mountMutex);
        for (const auto& entry : mounts) {
            if (lower(target).find(entry.first) != std::string::npos) {
                path = entry.first + ":";
                break;
            }
        }
    }
    Location location;
    if (!link.empty() && resolveLocation(path, location)) {
        if (!location.disc) mountDevice(link, location.host);
        else if (location.discPath.empty()) mountDevice(link, location.disc);
        LC_TRACE("file", "[file] symbolic link %s -> %s", link.c_str(), target.c_str());
        ctx.r3.u64 = kStatusSuccess;
        return;
    }
    LC_TRACE("file", "[file] symbolic link %s -> %s (unresolved)", link.c_str(), target.c_str());
    ctx.r3.u64 = kStatusObjectNameNotFound;
}

LC_IMPORT(ObDeleteSymbolicLink) {
    unmountDevice(linkName(loadAnsiString(ctx.r3.u32)));
    ctx.r3.u64 = kStatusSuccess;
}
