#include "prx/libkernel/include/Api.hpp"
#include "prx/libc/include/Api.hpp"
#include <algorithm>
#include "prx/libc/include/HostThread.hpp"
#include <optional>
#include <deque>
#include <condition_variable>
#include <cstdint>
#include <cstddef>
#include "SceTypes.hpp"
#include "prx/libc/include/AppArchive.hpp"
#include "prx/libc/include/General.hpp"
#include "prx/libc/include/FilesystemError.hpp"
#include "prx/libc/include/PreciseWait.hpp"
#include "prx/libc/include/GuestArena.hpp"
#include "prx/libc/include/Shutdown.hpp"
#include "prx/libc/include/WindowsVerbatimPath.hpp"
#include "prx/libkernel/Apr/include/AprCommandBuffer.hpp"
#include "prx/libkernel/Apr/include/AmmPool.hpp"
#include "prx/libkernel/DirectMemory/DirectMemory.hpp"
#include "prx/libkernel/File/include/ArchivedFile.hpp"
#include "prx/libkernel/File/include/NativeStat.hpp"
#include "prx/libkernel/Equeue/Equeue.hpp"
#include "prx/libkernel/Time/include/Time.hpp"
#include <array>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

constexpr int GUEST_ENOENT = 2;
constexpr int GUEST_EFAULT = 14;
constexpr int GUEST_ENOTSUP = 45;
constexpr int GUEST_EINVAL = 22;
constexpr int GUEST_ENAMETOOLONG = 63;

struct AprFile {
    std::filesystem::path path;
    std::uint64_t size;
    bool archived = false;
    AppArchiveNode node{};
};

std::mutex& g_filesLock = *new std::mutex();
std::vector<AprFile>& g_files = *new std::vector<AprFile>();
std::unordered_map<std::string, std::uint32_t>& g_idsByPath = *new std::unordered_map<std::string, std::uint32_t>();

// File sizes by directory, listed on first use. Titles resolve thousands of package paths at startup,
// and one size query per path took over 20 s; a listing costs one directory read. Names are compared
// case-insensitively, like the host file system.
struct ListedFile {
    std::uint64_t size;
    std::filesystem::path name;
    bool ambiguous = false;
};

std::mutex& g_directoriesLock = *new std::mutex();
std::unordered_map<std::string, std::unordered_map<std::string, ListedFile>>& g_directories = *new std::unordered_map<std::string, std::unordered_map<std::string, ListedFile>>();

std::string _foldCase(std::string text) {
    for (auto& character : text) {
        if (character >= 'A' && character <= 'Z') character = static_cast<char>(character - 'A' + 'a');
    }
    return text;
}

std::filesystem::path _hostPath(const std::filesystem::path& path) {
    std::error_code error;
    auto verbatim = NativeVerbatimPath_nid_no_patch(path, error);
    return error ? path : verbatim;
}

void _addListed(std::unordered_map<std::string, ListedFile>& files, std::filesystem::path name, std::uint64_t size) {
    auto [file, added] = files.try_emplace(_foldCase(name.string()), ListedFile{size, name});
    if (!added) file->second.ambiguous = true;
}

std::mutex& g_hostDirectoriesLock = *new std::mutex();
std::unordered_map<std::string, std::filesystem::path>& g_hostDirectories = *new std::unordered_map<std::string, std::filesystem::path>();
std::uint64_t g_hostDirectoriesGeneration = 0;

bool _listedSize(const std::filesystem::path& path, std::uint64_t& bytes, std::filesystem::path* listedName = nullptr) {
    {
        std::lock_guard lock(g_directoriesLock);
        const auto directory = _foldCase(path.parent_path().string());
        auto listed = g_directories.find(directory);
        if (listed == g_directories.end()) {
            std::unordered_map<std::string, ListedFile> sizes;
#ifdef _WIN32
            // The find data carries each size; std::filesystem would query every entry again.
            WIN32_FIND_DATAW entry{};
            const HANDLE find = FindFirstFileExW((_hostPath(path.parent_path()) / L"*").c_str(), FindExInfoBasic, &entry, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
            if (find != INVALID_HANDLE_VALUE) {
                do {
                    if ((entry.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0) continue;
                    const auto size = (static_cast<std::uint64_t>(entry.nFileSizeHigh) << 32u) | entry.nFileSizeLow;
                    try {
                        _addListed(sizes, std::filesystem::path(entry.cFileName), size);
                    } catch (const std::exception&) {
                    }
                } while (FindNextFileW(find, &entry));
                FindClose(find);
            }
#else
            std::error_code error;
            for (std::filesystem::directory_iterator it(path.parent_path(), error), end; !error && it != end; it.increment(error)) {
                std::error_code entryError;
                if (!it->is_regular_file(entryError)) continue;
                const auto size = it->file_size(entryError);
                if (!entryError) _addListed(sizes, it->path().filename(), size);
            }
#endif
            listed = g_directories.emplace(directory, std::move(sizes)).first;
        }
        if (const auto file = listed->second.find(_foldCase(path.filename().string())); file != listed->second.end() && !file->second.ambiguous) {
            bytes = file->second.size;
            if (listedName) *listedName = file->second.name;
            return true;
        }
    }
    return false;
}

bool _fileSize(const std::filesystem::path& path, std::uint64_t& bytes) {
    if (_listedSize(path, bytes)) return true;
    // Not in the listing (created since, or an unusual name): ask the file system directly.
    std::error_code error;
    if (!std::filesystem::is_regular_file(_hostPath(path), error)) return false;
    FileStat stat{};
    File::FillFileStat(path, &stat);
    bytes = static_cast<std::uint64_t>(stat.st_size);
    return true;
}

int _fail(int guestErrno) {
    *__error_nid_postfix() = guestErrno;
    return -1;
}

constexpr std::size_t MAX_PATH_LENGTH = 1024;
constexpr std::size_t MAX_NAME_LENGTH = 255;

bool _listedPathIn(const std::string& directory, const std::string& name, std::filesystem::path& hostPath, std::uint64_t& bytes);

bool _listedPath(const char* guestPath, std::filesystem::path& hostPath, std::uint64_t& bytes) {
    const std::string_view text(guestPath);
    const auto separator = text.find_last_of('/');
    if (text.empty() || text.front() != '/' || separator == 0 || text.size() >= MAX_PATH_LENGTH) return false;
    const std::string name(text.substr(separator + 1));
    if (name.empty() || name == "." || name == ".." || name.size() > MAX_NAME_LENGTH || name.find_first_of("\\:") != std::string::npos) return false;
    const std::string directory(text.substr(0, separator));
    try {
        return _listedPathIn(directory, name, hostPath, bytes);
    } catch (const std::exception&) {
        return false;
    }
}

bool _listedPathIn(const std::string& directory, const std::string& name, std::filesystem::path& hostPath, std::uint64_t& bytes) {
    std::filesystem::path hostDirectory;
    std::uint64_t generation = 0;
    {
        std::lock_guard lock(g_hostDirectoriesLock);
        generation = PathAliasGeneration_nid_no_patch();
        if (generation != g_hostDirectoriesGeneration) {
            g_hostDirectories.clear();
            g_hostDirectoriesGeneration = generation;
        }
        if (const auto found = g_hostDirectories.find(directory); found != g_hostDirectories.end()) hostDirectory = found->second;
    }
    if (hostDirectory.empty()) {
        if (ResolvePathError_nid_no_patch(directory.c_str(), hostDirectory, false, true) != 0) return false;
        if (AppArchiveOnly_nid_no_patch(hostDirectory)) return false;
        std::error_code error;
        if (!std::filesystem::is_directory(hostDirectory, error)) return false;
        std::lock_guard lock(g_hostDirectoriesLock);
        if (PathAliasGeneration_nid_no_patch() == generation && g_hostDirectoriesGeneration == generation) g_hostDirectories.emplace(directory, hostDirectory);
    }
    const std::filesystem::path guestName(name);
    std::filesystem::path listedName;
    hostPath = hostDirectory / guestName;
    return _listedSize(hostPath, bytes, &listedName) && listedName == guestName;
}

bool _resolve(const char* guestPath, std::uint32_t* id, std::uint64_t* size) {
    if (!guestPath) return false;
    std::filesystem::path hostPath;
    std::uint64_t bytes = 0;
    bool archived = false;
    AppArchiveNode node{};
    if (!_listedPath(guestPath, hostPath, bytes)) {
        if (ResolvePathError_nid_no_patch(guestPath, hostPath, false, true) != 0) return false;
        if (AppArchiveOnly_nid_no_patch(hostPath)) {
            if (!AppArchiveLookup_nid_no_patch(hostPath, &node)) throw std::logic_error("APR: " + hostPath.string() + " left app0.zar while resolving it");
            if (node.Directory) return false;
            archived = true;
            bytes = node.Size;
        } else if (!_fileSize(hostPath, bytes)) {
            return false;
        }
    }
    std::lock_guard lock(g_filesLock);
    const auto key = hostPath.string();
    auto found = g_idsByPath.find(key);
    if (found == g_idsByPath.end()) {
        found = g_idsByPath.emplace(key, static_cast<std::uint32_t>(g_files.size())).first;
        g_files.push_back({std::move(hostPath), bytes, archived, node});
    }
    if (id) *id = found->second;
    if (size) *size = bytes;
    return true;
}

AprFile _file(std::uint32_t id) {
    std::lock_guard lock(g_filesLock);
    if (id >= g_files.size()) throw std::runtime_error("APR: unknown file id " + std::to_string(id));
    return g_files[id];
}

bool _known(std::uint32_t id) {
    std::lock_guard lock(g_filesLock);
    return id < g_files.size();
}

constexpr std::uint32_t INVALID_FILE_ID = 0xFFFFFFFFu;
constexpr int SCE_KERNEL_ERROR_ENOENT = static_cast<int>(0x80020002);

struct PathPrefix {
    bool fits = true;
    std::string text;
};

int _copyPrefix(const char* prefix, PathPrefix& copy) {
    if (!prefix) return 0;
    const int error = CopyGuestPath_nid_no_patch(prefix, copy.text);
    if (error != 0 && error != GUEST_ENAMETOOLONG) return error;
    copy.fits = error == 0;
    return 0;
}

int _entryPath(const PathPrefix& prefix, const char** paths, uint32_t index, std::string& path) {
    path.clear();
    const char* entry = nullptr;
    if (!GuestCopyIn_nid_no_patch(&entry, paths + index, sizeof(entry))) return GUEST_EFAULT;
    if (!entry || !prefix.fits) return 0;
    std::string tail;
    const int error = CopyGuestPath_nid_no_patch(entry, tail);
    if (error != 0 && error != GUEST_ENAMETOOLONG) return error;
    if (error == 0) path = prefix.text + tail;
    return 0;
}

template <typename T>
bool _store(T* destination, T value) {
    return GuestCopyOut_nid_no_patch(destination, &value, sizeof(value));
}

int _resolveForEach(const char* prefix, const char** paths, uint32_t count, uint32_t* ids, uint64_t* sizes, int* results) {
    if (!paths || !ids) return _fail(GUEST_EINVAL);
    PathPrefix copiedPrefix;
    if (const int error = count != 0 ? _copyPrefix(prefix, copiedPrefix) : 0) return _fail(error);
    std::uint32_t resolvedCount = 0;
    for (uint32_t index = 0; index < count; ++index) {
        std::string path;
        if (const int error = _entryPath(copiedPrefix, paths, index, path)) return _fail(error);
        std::uint32_t id = INVALID_FILE_ID;
        std::uint64_t size = 0;
        const bool resolved = !path.empty() && _resolve(path.c_str(), &id, sizes ? &size : nullptr);
        if (!resolved) {
            id = INVALID_FILE_ID;
            size = 0;
        }
        if (!_store(&ids[index], id) || (sizes && !_store(&sizes[index], size))) return _fail(GUEST_EFAULT);
        if (resolved) ++resolvedCount;
        if (results && !_store(&results[index], resolved ? 0 : SCE_KERNEL_ERROR_ENOENT)) return _fail(GUEST_EFAULT);
    }
    return static_cast<int>(resolvedCount);
}

int _resolveAll(const char* prefix, const char** paths, uint32_t count, uint32_t* ids, uint64_t* sizes, uint32_t* error_index) {
    PathPrefix copiedPrefix;
    if (const int error = count != 0 ? _copyPrefix(prefix, copiedPrefix) : 0) return _fail(error);
    for (uint32_t index = 0; index < count; ++index) {
        std::string path;
        if (const int error = _entryPath(copiedPrefix, paths, index, path)) return _fail(error);
        std::uint32_t id = INVALID_FILE_ID;
        std::uint64_t size = 0;
        const bool resolved = !path.empty() && _resolve(path.c_str(), &id, sizes ? &size : nullptr);
        if (!resolved) {
            id = INVALID_FILE_ID;
            size = 0;
        }
        if (!_store(&ids[index], id) || (sizes && !_store(&sizes[index], size))) return _fail(GUEST_EFAULT);
        if (!resolved) {
            if (error_index && !_store(error_index, index)) return _fail(GUEST_EFAULT);
            return _fail(GUEST_ENOENT);
        }
    }
    return 0;
}

std::optional<AprFile> _findFile(std::uint32_t id) {
    std::lock_guard lock(g_filesLock);
    if (id >= g_files.size()) return std::nullopt;
    return g_files[id];
}

constexpr std::size_t AprStagingBytes = 256u * 1024u;

std::atomic<std::uint32_t> g_traceActiveReads{0};
std::atomic<std::uint32_t> g_tracePeakReads{0};

struct TraceReadScope {
    bool enabled = false;
    std::uint32_t current = 0;
    std::uint32_t peak = 0;

    explicit TraceReadScope(bool on) : enabled(on) {
        if (!enabled) return;
        current = g_traceActiveReads.fetch_add(1, std::memory_order_acq_rel) + 1;
        peak = g_tracePeakReads.load(std::memory_order_relaxed);
        while (peak < current && !g_tracePeakReads.compare_exchange_weak(peak, current, std::memory_order_relaxed)) {}
        if (peak < current) peak = current;
    }

    ~TraceReadScope() {
        if (enabled) g_traceActiveReads.fetch_sub(1, std::memory_order_acq_rel);
    }

    TraceReadScope(const TraceReadScope&) = delete;
    TraceReadScope& operator=(const TraceReadScope&) = delete;
};

long long _traceElapsedMs() {
    static const auto start = std::chrono::steady_clock::now();
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
}

int _readFile(const Apr::ReadFileCommand& command, std::vector<char>& staging) {
    static const bool trace = std::getenv("APS5_TRACE_APR") != nullptr;
    const auto found = _findFile(command.fileId);
    const auto failed = [&](int status, const char* why) {
        if (trace) std::fprintf(stderr, "[apr] read of file %u failed: %s (0x%x)\n", command.fileId, why, static_cast<unsigned>(status));
        return status;
    };
    if (!found) return failed(SCE_KERNEL_ERROR_ENOENT, "unknown file id");
    const auto& file = *found;
    const TraceReadScope activeReads(trace);
    if (trace) std::fprintf(stderr, "[apr] read %s offset=0x%llx size=0x%llx -> 0x%llx inflight=%u peak=%u t=%lldms\n", file.path.string().c_str(), static_cast<unsigned long long>(command.offset), static_cast<unsigned long long>(command.size), static_cast<unsigned long long>(command.destination), activeReads.current, activeReads.peak, _traceElapsedMs());
    if (staging.size() < AprStagingBytes) staging.resize(AprStagingBytes);
    if (file.archived) {
        const GuestArena::HostWrite destination(reinterpret_cast<void*>(command.destination), command.size);
        if (!destination.Open()) return failed(SCE_KERNEL_ERROR_EFAULT, "the destination is not writable guest memory");
        std::uint64_t read = 0;
        while (read < command.size && command.offset + read < file.node.Size) {
            const auto wanted = std::min<std::uint64_t>(command.size - read, staging.size());
            const auto obtained = AppArchiveRead_nid_no_patch(file.node.Handle, command.offset + read, staging.data(), wanted);
            if (obtained != 0) std::memcpy(reinterpret_cast<char*>(command.destination) + read, staging.data(), static_cast<std::size_t>(obtained));
            read += obtained;
            if (obtained != wanted) break;
        }
        if (read != command.size) {
            if (command.offset + read < file.node.Size) return failed(SCE_KERNEL_ERROR_EIO, "the archive read came back short before the end of the entry");
            std::memset(reinterpret_cast<char*>(command.destination) + read, 0, static_cast<std::size_t>(command.size - read));
        }
        return 0;
    }
    const auto hostPath = _hostPath(file.path);
#ifdef _WIN32
    std::ifstream stream(hostPath, std::ios::binary);
    if (!stream) {
        std::error_code missing;
        return failed(std::filesystem::exists(hostPath, missing) ? SCE_KERNEL_ERROR_EIO : SCE_KERNEL_ERROR_ENOENT, "cannot open the file");
    }
    stream.seekg(static_cast<std::streamoff>(command.offset));
    const GuestArena::HostWrite destination(reinterpret_cast<void*>(command.destination), command.size);
    if (!destination.Open()) return failed(SCE_KERNEL_ERROR_EFAULT, "the destination is not writable guest memory");
    std::uint64_t read = 0;
    while (read < command.size) {
        const auto wanted = static_cast<std::streamsize>(std::min<std::uint64_t>(command.size - read, staging.size()));
        stream.read(staging.data(), wanted);
        const auto obtained = static_cast<std::uint64_t>(stream.gcount());
        if (obtained != 0) std::memcpy(reinterpret_cast<char*>(command.destination) + read, staging.data(), static_cast<std::size_t>(obtained));
        read += obtained;
        if (stream.bad()) return failed(SCE_KERNEL_ERROR_EIO, "the host read failed");
        if (obtained != static_cast<std::uint64_t>(wanted)) break;
    }
    if (read != command.size) {
        std::error_code sizeError;
        const auto fileSize = std::filesystem::file_size(hostPath, sizeError);
        if (!stream.eof() || sizeError || command.offset + read < fileSize) return failed(SCE_KERNEL_ERROR_EIO, "the read came back short before the end of the file");
        std::memset(reinterpret_cast<char*>(command.destination) + read, 0, static_cast<std::size_t>(command.size - read));
    }
    return 0;
#else
    const int fd = ::open(hostPath.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return failed(errno == ENOENT ? SCE_KERNEL_ERROR_ENOENT : SCE_KERNEL_ERROR_EIO, "cannot open the file");
    struct FdGuard {
        int handle;
        ~FdGuard() { ::close(handle); }
    } guard{fd};
    constexpr auto MaxOffset = static_cast<std::uint64_t>(std::numeric_limits<off_t>::max());
    if (command.offset > MaxOffset) return failed(SCE_KERNEL_ERROR_EIO, "the host read failed");
    const GuestArena::HostWrite destination(reinterpret_cast<void*>(command.destination), command.size);
    if (!destination.Open()) return failed(SCE_KERNEL_ERROR_EFAULT, "the destination is not writable guest memory");
    std::uint64_t read = 0;
    while (read < command.size) {
        if (command.offset > MaxOffset - read) return failed(SCE_KERNEL_ERROR_EIO, "the host read failed");
        const auto wanted = static_cast<std::size_t>(std::min<std::uint64_t>(command.size - read, staging.size()));
        ssize_t obtained = 0;
        do {
            obtained = ::pread(fd, staging.data(), wanted, static_cast<off_t>(command.offset + read));
        } while (obtained < 0 && errno == EINTR);
        if (obtained < 0) return failed(SCE_KERNEL_ERROR_EIO, "the host read failed");
        if (obtained == 0) break;
        std::memcpy(reinterpret_cast<char*>(command.destination) + read, staging.data(), static_cast<std::size_t>(obtained));
        read += static_cast<std::uint64_t>(obtained);
    }
    if (read != command.size) {
        struct stat info{};
        if (::fstat(fd, &info) != 0 || info.st_size < 0 || command.offset + read < static_cast<std::uint64_t>(info.st_size)) {
            return failed(SCE_KERNEL_ERROR_EIO, "the read came back short before the end of the file");
        }
        std::memset(reinterpret_cast<char*>(command.destination) + read, 0, static_cast<std::size_t>(command.size - read));
    }
    return 0;
#endif
}

std::string _addressText(std::uint64_t address) {
    char text[24];
    std::snprintf(text, sizeof(text), "0x%llx", static_cast<unsigned long long>(address));
    return text;
}

void _storeGuestAddress(std::uint64_t address, std::uint64_t value) {
    auto* target = reinterpret_cast<std::uint64_t*>(address);
    if (target != nullptr && address % std::atomic_ref<std::uint64_t>::required_alignment == 0) {
        const GuestArena::HostWrite writeAccess(target, sizeof(value));
        if (writeAccess.Open() && GuestWritable_nid_no_patch(target, sizeof(value))) {
            std::atomic_ref<std::uint64_t>(*target).store(value, std::memory_order_release);
            return;
        }
    }
    throw std::runtime_error("APR: the write address " + _addressText(address) + " is not writable guest memory");
}

std::uint64_t _loadGuestAddress(std::uint64_t address) {
    std::uint64_t value = 0;
    if (!GuestCopyIn_nid_no_patch(&value, reinterpret_cast<const void*>(address), sizeof(value)))
        throw std::runtime_error("APR: the wait address " + _addressText(address) + " is not readable guest memory");
    return value;
}

void _writeAddress(const Apr::WriteAddressCommand& command) {
    if (command.flags != 0) throw std::runtime_error("APR: WriteAddress flags " + std::to_string(command.flags) + " not implemented");
    _storeGuestAddress(command.address, command.value);
}

std::array<std::atomic<std::uint32_t>, 256> g_counters{};

std::mutex& g_counterWrites = *new std::mutex();
std::condition_variable& g_counterChanged = *new std::condition_variable();

std::uint32_t _counter(std::uint32_t index) {
    return g_counters[index % g_counters.size()].load(std::memory_order_acquire);
}

struct CounterField {
    std::uint32_t bits;
    std::uint32_t shift;
};

CounterField _counterField(Apr::CounterAccess access) {
    const auto value = static_cast<std::uint32_t>(access);
    if (value == 0) return {64, 0};
    if (value == 1) return {32, 0};
    if (value < 4) return {16, (value - 2) * 16};
    if (value < 8) return {8, (value - 4) * 8};
    throw std::runtime_error("APR: counter access " + std::to_string(value) + " not implemented");
}

std::uint64_t _fieldMask(std::uint32_t bits) {
    return bits == 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << bits) - 1u;
}

std::uint64_t _readCounter(std::uint32_t index, Apr::CounterAccess access) {
    const auto field = _counterField(access);
    if (field.bits == 64) return _counter(index) | static_cast<std::uint64_t>(_counter(index + 1u)) << 32u;
    return (_counter(index) >> field.shift) & _fieldMask(field.bits);
}

std::uint64_t _applyCounterOperation(Apr::CounterOperation operation, std::uint64_t current, std::uint64_t value) {
    switch (operation) {
        case Apr::CounterOperation::Store: return value;
        case Apr::CounterOperation::AtomicOr: return current | value;
        case Apr::CounterOperation::AtomicAndComplement: return current & ~value;
        case Apr::CounterOperation::AtomicXor: return current ^ value;
        case Apr::CounterOperation::AtomicAdd: return current + value;
    }
    throw std::runtime_error("APR: counter operation " + std::to_string(static_cast<std::uint32_t>(operation)) + " not implemented");
}

void _writeCounter(const Apr::WriteCounterCommand& command) {
    const auto field = _counterField(command.access);
    {
        const std::lock_guard lock(g_counterWrites);
        const std::uint64_t current = _readCounter(command.counter, command.access);
        const std::uint64_t next = _applyCounterOperation(command.operation, current, command.value) & _fieldMask(field.bits);
        auto& low = g_counters[command.counter % g_counters.size()];
        if (field.bits == 64) {
            g_counters[(command.counter + 1u) % g_counters.size()].store(static_cast<std::uint32_t>(next >> 32u), std::memory_order_release);
            low.store(static_cast<std::uint32_t>(next), std::memory_order_release);
        } else {
            const auto mask = static_cast<std::uint32_t>(_fieldMask(field.bits) << field.shift);
            const auto bits = static_cast<std::uint32_t>(next << field.shift);
            low.store((low.load(std::memory_order_relaxed) & ~mask) | bits, std::memory_order_release);
        }
    }
    g_counterChanged.notify_all();
}

bool _waitSatisfied(std::uint32_t compare, std::uint64_t value, std::uint64_t reference) {
    constexpr std::uint64_t sign = std::uint64_t{1} << 63u;
    switch (compare) {
        case 0: return value == reference;
        case 1: return value > reference;
        case 2: return value < reference;
        case 3: return value != reference;
        case 4: return value - reference < sign;
        case 5: return (value ^ sign) > (reference ^ sign);
        case 6: return (value ^ sign) < (reference ^ sign);
        default: throw std::runtime_error("APR: wait compare function " + std::to_string(compare) + " not implemented");
    }
}

template<class TCommand>
TCommand _read(const Apr::CommandBufferObject& buffer, std::uint32_t cursor) {
    Apr::CommandHeader header;
    std::memcpy(&header, buffer.base + cursor, sizeof(header));
    if (header.bytes < sizeof(TCommand)) throw std::runtime_error("APR: truncated command payload (opcode " + std::to_string(static_cast<std::uint32_t>(header.opcode)) + ", has " + std::to_string(header.bytes) + ", needs " + std::to_string(sizeof(TCommand)) + ")");
    TCommand command;
    std::memcpy(&command, buffer.base + cursor, sizeof(command));
    return command;
}

constexpr std::uint64_t AmmRangeBytes = 256ull << 30;
constexpr std::uint64_t AmmMultimapRangeBytes = 32ull << 30;
constexpr std::uint64_t AmmReservedBytes = AmmRangeBytes + AmmMultimapRangeBytes;
constexpr std::uint64_t AmmRangeAlignment = 64ull << 30;
constexpr int GuestMapFixed = 0x10;
constexpr int GuestMapNoOverwrite = 0x80;

static_assert(AmmPool::PageBytes == PS5_PAGE_SIZE);

using AmmPage = AmmPool::Page;

struct AmmState : AmmPool::Records {
    std::mutex lock;
    std::uintptr_t base = 0;
    std::set<std::uintptr_t> prt;
};

AmmState& _amm() {
    static auto& state = *new AmmState();
    return state;
}

std::uintptr_t _ammBase(AmmState& state) {
    if (state.base == 0) {
        std::uintptr_t arenaBase = 0;
        std::size_t arenaBytes = 0;
        GuestArena::GuestArenaRange_nid_postfix(&arenaBase, &arenaBytes);
        if (arenaBase == 0 || arenaBytes < AmmReservedBytes) throw std::runtime_error("AMM: the guest address space arena cannot hold the virtual address range");
        const auto top = GuestArena::GuestArenaHighestFree_nid_no_patch(AmmReservedBytes, AmmRangeAlignment);
        if (top == 0) throw std::runtime_error("AMM: the guest address space arena has no free virtual address range");
        void* address = reinterpret_cast<void*>(top);
        if (DoReserveVirtual(&address, AmmReservedBytes, GuestMapFixed | GuestMapNoOverwrite, 0) != 0) throw std::runtime_error("AMM: cannot reserve the virtual address range");
        state.base = reinterpret_cast<std::uintptr_t>(address);
    }
    return state.base;
}

void _ammCheckRange(AmmState& state, std::uint64_t address, std::uint64_t size) {
    const auto base = _ammBase(state);
    if (address < base || size > AmmReservedBytes || address - base > AmmReservedBytes - size) throw std::runtime_error("AMM: range outside the AMM virtual address range");
}

int _ammHostProtection(std::int32_t protection) {
    int host = protection & 0x33;
    if ((protection & 0x140) != 0) host |= 1;
    if ((protection & 0x280) != 0) host |= 3;
    if ((host & 2) != 0) host |= 1;
    return host;
}

void _returnPoolPages(AmmState& state, std::uint64_t offset, std::uint64_t bytes) {
    AmmPool::ReturnPages(state, offset, bytes);
}

bool _tryTakePoolPages(AmmState& state, std::uint64_t bytes, std::uint64_t& offset) {
    return AmmPool::TryTakeRun(state, bytes, offset);
}

void _addPage(AmmState& state, std::uint64_t address, const AmmPage& page) {
    AmmPool::AddPage(state, address, page);
}

void _releasePage(AmmState& state, const AmmPage& page) {
    if (!page.pooled) return;
    const auto uses = state.pooledUses.find(page.physical);
    if (--uses->second == 0) {
        state.pooledUses.erase(uses);
        _returnPoolPages(state, page.physical, PS5_PAGE_SIZE);
    }
}

class AmmPageReferences {
public:
    AmmPageReferences(AmmState& state, const std::vector<AmmPage>& pages) : state(state), pages(pages) {
        for (const auto& page : pages) {
            if (page.pooled) ++state.pooledUses.find(page.physical)->second;
        }
    }

    AmmPageReferences(const AmmPageReferences&) = delete;
    AmmPageReferences& operator=(const AmmPageReferences&) = delete;

    ~AmmPageReferences() {
        for (const auto& page : pages) _releasePage(state, page);
    }

private:
    AmmState& state;
    const std::vector<AmmPage>& pages;
};

void _forgetPages(AmmState& state, std::uint64_t address, std::uint64_t size) {
    for (auto it = state.pages.lower_bound(address); it != state.pages.end() && it->first < address + size;) {
        _releasePage(state, it->second);
        it = state.pages.erase(it);
    }
}

std::vector<AmmPage> _mappedPages(AmmState& state, std::uint64_t address, std::uint64_t size) {
    std::vector<AmmPage> pages;
    for (std::uint64_t offset = 0; offset < size; offset += PS5_PAGE_SIZE) {
        const auto found = state.pages.find(address + offset);
        if (found == state.pages.end()) throw std::runtime_error("AMM: range is not fully mapped");
        pages.push_back(found->second);
    }
    return pages;
}

void _reserve(std::uint64_t address, std::uint64_t size) {
    void* target = reinterpret_cast<void*>(address);
    if (DoReserveVirtual(&target, size, GuestMapFixed, 0) != 0) throw std::runtime_error("AMM: cannot return the range to the reservation");
}

void _mapRun(std::uint64_t address, std::uint64_t physical, std::uint64_t size, std::int32_t protection) {
    void* target = reinterpret_cast<void*>(address);
    if (DoMapDirect(&target, size, _ammHostProtection(protection), GuestMapFixed, static_cast<std::int64_t>(physical), 0) != 0) throw std::runtime_error("AMM: map failed");
}

void _mapPages(AmmState& state, std::uint64_t address, const std::vector<AmmPage>& pages) {
    for (std::size_t first = 0; first < pages.size();) {
        std::size_t last = first + 1;
        while (last < pages.size() && pages[last].physical == pages[last - 1].physical + PS5_PAGE_SIZE && pages[last].protection == pages[first].protection) ++last;
        _mapRun(address + first * PS5_PAGE_SIZE, pages[first].physical, (last - first) * PS5_PAGE_SIZE, pages[first].protection);
        for (std::size_t index = first; index < last; ++index) _addPage(state, address + index * PS5_PAGE_SIZE, pages[index]);
        first = last;
    }
}

void _clearPrt(AmmState& state, std::uint64_t address, std::uint64_t size) {
    state.prt.erase(state.prt.lower_bound(address), state.prt.lower_bound(address + size));
}

void _requirePrt(AmmState& state, std::uint64_t address, std::uint64_t size) {
    for (std::uint64_t offset = 0; offset < size; offset += PS5_PAGE_SIZE) {
        if (!state.prt.contains(address + offset)) throw std::runtime_error("AMM: range is not a PRT range");
    }
}

void _zeroPrt(std::uint64_t address, std::uint64_t size) {
    constexpr int GpuRead = 0x10;
    void* target = reinterpret_cast<void*>(address);
    if (DoMapZero(&target, size, GpuRead, GuestMapFixed) != 0) throw std::runtime_error("AMM: cannot map the unbacked PRT pages");
}

void _ammUnmap(const Apr::AmmUnmapCommand& command) {
    auto& state = _amm();
    const std::lock_guard lock(state.lock);
    _ammCheckRange(state, command.address, command.size);
    _forgetPages(state, command.address, command.size);
    _clearPrt(state, command.address, command.size);
    _reserve(command.address, command.size);
}

void _ammMapAsPrt(const Apr::AmmUnmapCommand& command) {
    auto& state = _amm();
    const std::lock_guard lock(state.lock);
    _ammCheckRange(state, command.address, command.size);
    _forgetPages(state, command.address, command.size);
    _zeroPrt(command.address, command.size);
    for (std::uint64_t offset = 0; offset < command.size; offset += PS5_PAGE_SIZE) state.prt.insert(command.address + offset);
}

void _ammUnmapToPrt(const Apr::AmmUnmapCommand& command) {
    auto& state = _amm();
    const std::lock_guard lock(state.lock);
    _ammCheckRange(state, command.address, command.size);
    _requirePrt(state, command.address, command.size);
    _forgetPages(state, command.address, command.size);
    _zeroPrt(command.address, command.size);
}

void _ammAllocatePrt(const Apr::AmmProtectCommand& command) {
    auto& state = _amm();
    const std::lock_guard lock(state.lock);
    _ammCheckRange(state, command.address, command.size);
    _requirePrt(state, command.address, command.size);
    for (std::uint64_t offset = 0; offset < command.size;) {
        const auto address = command.address + offset;
        const bool backed = state.pages.contains(address);
        std::uint64_t end = offset + PS5_PAGE_SIZE;
        while (end < command.size && state.pages.contains(command.address + end) == backed) end += PS5_PAGE_SIZE;
        const auto bytes = end - offset;
        if (backed) {
            for (std::uint64_t page = 0; page < bytes; page += PS5_PAGE_SIZE) {
                auto& entry = state.pages[address + page];
                entry.type = command.type;
                entry.protection = command.protection;
            }
            if (DoMprotect(reinterpret_cast<void*>(address), bytes, _ammHostProtection(command.protection)) != 0) throw std::runtime_error("AMM: protection change failed");
        } else {
            try {
                AmmPool::MapScattered(state, address, bytes, command.type, command.protection, [&](std::uint64_t at, std::uint64_t physical, std::uint64_t size) { _mapRun(at, physical, size, command.protection); });
            } catch (...) {
                _zeroPrt(address, bytes);
                throw;
            }
        }
        offset = end;
    }
}

void _ammMap(const Apr::AmmMapCommand& command, bool direct) {
    auto& state = _amm();
    const std::lock_guard lock(state.lock);
    _ammCheckRange(state, command.address, command.size);
    _reserve(command.address, command.size);
    _forgetPages(state, command.address, command.size);
    _clearPrt(state, command.address, command.size);
    std::uint64_t physical = direct ? command.directOffset : 0;
    if (!direct && !_tryTakePoolPages(state, command.size, physical)) {
        try {
            AmmPool::MapScattered(state, command.address, command.size, command.type, command.protection, [&](std::uint64_t address, std::uint64_t physicalRun, std::uint64_t size) { _mapRun(address, physicalRun, size, command.protection); });
        } catch (...) {
            _reserve(command.address, command.size);
            throw;
        }
        return;
    }
    try {
        _mapRun(command.address, physical, command.size, command.protection);
    } catch (...) {
        _reserve(command.address, command.size);
        if (!direct) _returnPoolPages(state, physical, command.size);
        throw;
    }
    for (std::uint64_t offset = 0; offset < command.size; offset += PS5_PAGE_SIZE) _addPage(state, command.address + offset, {physical + offset, command.type, command.protection, !direct});
}

void _ammRemap(const Apr::AmmRemapCommand& command, bool alias, bool intoPrt) {
    auto& state = _amm();
    const std::lock_guard lock(state.lock);
    _ammCheckRange(state, command.address, command.size);
    _ammCheckRange(state, command.source, command.size);
    if ((alias || intoPrt) && command.address < command.source + command.size && command.source < command.address + command.size) throw std::runtime_error("AMM: remap onto its own source range");
    if (intoPrt) _requirePrt(state, command.address, command.size);
    auto pages = _mappedPages(state, command.source, command.size);
    for (auto& page : pages) page.protection = command.protection;
    const AmmPageReferences references(state, pages);
    if (!alias) {
        _reserve(command.source, command.size);
        _forgetPages(state, command.source, command.size);
        _clearPrt(state, command.source, command.size);
    }
    _reserve(command.address, command.size);
    _forgetPages(state, command.address, command.size);
    if (!intoPrt) _clearPrt(state, command.address, command.size);
    _mapPages(state, command.address, pages);
}

void _ammProtect(const Apr::AmmProtectCommand& command, bool type) {
    auto& state = _amm();
    const std::lock_guard lock(state.lock);
    _ammCheckRange(state, command.address, command.size);
    auto pages = _mappedPages(state, command.address, command.size);
    for (std::size_t index = 0; index < pages.size(); ++index) {
        auto& page = pages[index];
        page.protection = (page.protection & ~command.mask) | (command.protection & command.mask);
        if (type) page.type = command.type;
        state.pages[command.address + index * PS5_PAGE_SIZE] = page;
    }
    for (std::size_t first = 0; first < pages.size();) {
        const int host = _ammHostProtection(pages[first].protection);
        std::size_t last = first + 1;
        while (last < pages.size() && _ammHostProtection(pages[last].protection) == host) ++last;
        if (DoMprotect(reinterpret_cast<void*>(command.address + first * PS5_PAGE_SIZE), (last - first) * PS5_PAGE_SIZE, host) != 0) throw std::runtime_error("AMM: protection change failed");
        first = last;
    }
}

struct ReadCursor {
    bool valid = false;
    std::uint32_t fileId = 0;
    std::uint64_t nextDestination = 0;
    std::uint64_t nextOffset = 0;
};

struct ParsedCommand {
    Apr::Opcode opcode = Apr::Opcode::Nop;
    union {
        Apr::ReadFileCommand readFile;
        Apr::AmmMapCommand ammMap;
        Apr::AmmUnmapCommand ammUnmap;
        Apr::AmmRemapCommand ammRemap;
        Apr::AmmProtectCommand ammProtect;
        Apr::WriteAddressCommand writeAddress;
        Apr::WriteCounterCommand writeCounter;
        Apr::WaitCommand wait;
        Apr::WriteKernelEventQueueCommand writeEqueue;
        Apr::WriteAddressFromCounterCommand writeFromCounter;
    };
    bool dispatched = false;
    bool completed = false;
    bool trackedRange = false;
    bool soloRead = false;
    int readStatus = 0;

    ParsedCommand() : readFile{} {}
};

Apr::ReadFileCommand _resolveRead(Apr::Opcode opcode, Apr::ReadFileCommand command, ReadCursor& read) {
    if (opcode != Apr::Opcode::ReadFile) {
        if (!read.valid) throw std::runtime_error("APR: gather or scatter read without a preceding read");
        command.fileId = read.fileId;
        if (opcode == Apr::Opcode::ReadFileGather) command.destination = read.nextDestination;
        if (opcode == Apr::Opcode::ReadFileScatter) command.offset = read.nextOffset;
    }
    read = {true, command.fileId, command.destination + command.size, command.offset + command.size};
    return command;
}

std::vector<ParsedCommand> _parseCommands(const std::uint8_t* base, std::uint32_t bytes) {
    const Apr::CommandBufferObject buffer{Apr::BufferType::Generic, 0, bytes, 0, bytes, const_cast<std::uint8_t*>(base)};
    std::vector<ParsedCommand> parsed;
    ReadCursor read{};
    std::uint32_t cursor = 0;
    while (cursor < buffer.offset) {
        if (buffer.offset - cursor < Apr::NopHeaderBytes) throw std::runtime_error("APR: truncated command buffer");
        std::uint32_t first;
        std::memcpy(&first, buffer.base + cursor, sizeof(first));
        if (Apr::IsNopHeader(first)) {
            const std::uint32_t nopBytes = Apr::NopDwords(first) * Apr::NopHeaderBytes;
            if (nopBytes > buffer.offset - cursor) throw std::runtime_error("APR: malformed command");
            cursor += nopBytes;
            continue;
        }
        if (cursor + sizeof(Apr::CommandHeader) > buffer.offset) throw std::runtime_error("APR: truncated command buffer");
        Apr::CommandHeader header;
        std::memcpy(&header, buffer.base + cursor, sizeof(header));
        if ((first & 0xffu) == static_cast<std::uint32_t>(Apr::Opcode::CompactReadFileGather)) {
            if (sizeof(Apr::CompactReadFileGatherCommand) > buffer.offset - cursor) throw std::runtime_error("APR: truncated compact gather command");
            Apr::CompactReadFileGatherCommand command;
            std::memcpy(&command, buffer.base + cursor, sizeof(command));
            const auto offset = static_cast<std::uint64_t>(command.opcodeAndOffsetHigh >> 8u) << 32u | command.offsetLow;
            if (offset >= 0x10000000000ull) throw std::runtime_error("APR: malformed compact gather offset");
            ParsedCommand entry;
            entry.opcode = Apr::Opcode::ReadFile;
            entry.readFile = _resolveRead(Apr::Opcode::ReadFileGather, Apr::ReadFileCommand{{}, 0, 0, 0, static_cast<std::uint64_t>(command.sizeMinusOne) + 1u, offset}, read);
            parsed.push_back(entry);
            cursor += sizeof(command);
            continue;
        }
        if (header.bytes < sizeof(header) || header.bytes > buffer.offset - cursor) throw std::runtime_error("APR: malformed command");
        switch (header.opcode) {
        case Apr::Opcode::PushMarker:
        case Apr::Opcode::PopMarker:
        case Apr::Opcode::SetMarker:
            break;
        case Apr::Opcode::ReadFile:
        case Apr::Opcode::ReadFileGather:
        case Apr::Opcode::ReadFileScatter:
        case Apr::Opcode::ReadFileGatherScatter: {
            ParsedCommand entry;
            entry.opcode = Apr::Opcode::ReadFile;
            entry.readFile = _resolveRead(header.opcode, _read<Apr::ReadFileCommand>(buffer, cursor), read);
            parsed.push_back(entry);
            break;
        }
        case Apr::Opcode::ResetGatherScatterState:
            read = {};
            break;
        case Apr::Opcode::AmmMap:
        case Apr::Opcode::AmmMapDirect: {
            ParsedCommand entry;
            entry.opcode = header.opcode;
            entry.ammMap = _read<Apr::AmmMapCommand>(buffer, cursor);
            parsed.push_back(entry);
            break;
        }
        case Apr::Opcode::AmmUnmap:
        case Apr::Opcode::AmmMapAsPrt:
        case Apr::Opcode::AmmUnmapToPrt: {
            ParsedCommand entry;
            entry.opcode = header.opcode;
            entry.ammUnmap = _read<Apr::AmmUnmapCommand>(buffer, cursor);
            parsed.push_back(entry);
            break;
        }
        case Apr::Opcode::AmmRemap:
        case Apr::Opcode::AmmMultiMap:
        case Apr::Opcode::AmmRemapIntoPrt: {
            ParsedCommand entry;
            entry.opcode = header.opcode;
            entry.ammRemap = _read<Apr::AmmRemapCommand>(buffer, cursor);
            parsed.push_back(entry);
            break;
        }
        case Apr::Opcode::AmmAllocatePaForPrt:
        case Apr::Opcode::AmmModifyProtect:
        case Apr::Opcode::AmmModifyMtypeProtect: {
            ParsedCommand entry;
            entry.opcode = header.opcode;
            entry.ammProtect = _read<Apr::AmmProtectCommand>(buffer, cursor);
            parsed.push_back(entry);
            break;
        }
        case Apr::Opcode::MapEnd: {
            ParsedCommand entry;
            entry.opcode = header.opcode;
            parsed.push_back(entry);
            break;
        }
        case Apr::Opcode::WriteAddress: {
            ParsedCommand entry;
            entry.opcode = header.opcode;
            entry.writeAddress = _read<Apr::WriteAddressCommand>(buffer, cursor);
            parsed.push_back(entry);
            break;
        }
        case Apr::Opcode::WriteCounter: {
            ParsedCommand entry;
            entry.opcode = header.opcode;
            entry.writeCounter = _read<Apr::WriteCounterCommand>(buffer, cursor);
            parsed.push_back(entry);
            break;
        }
        case Apr::Opcode::WaitOnAddress:
        case Apr::Opcode::WaitOnCounter: {
            ParsedCommand entry;
            entry.opcode = header.opcode;
            entry.wait = _read<Apr::WaitCommand>(buffer, cursor);
            parsed.push_back(entry);
            break;
        }
        case Apr::Opcode::WriteKernelEventQueue: {
            ParsedCommand entry;
            entry.opcode = header.opcode;
            entry.writeEqueue = _read<Apr::WriteKernelEventQueueCommand>(buffer, cursor);
            parsed.push_back(entry);
            break;
        }
        case Apr::Opcode::WriteAddressFromTimeCounter:
        case Apr::Opcode::WriteAddressFromCounter:
        case Apr::Opcode::WriteAddressFromCounterPair: {
            ParsedCommand entry;
            entry.opcode = header.opcode;
            entry.writeFromCounter = _read<Apr::WriteAddressFromCounterCommand>(buffer, cursor);
            parsed.push_back(entry);
            break;
        }
        default:
            throw std::runtime_error("APR: unknown opcode " + std::to_string(static_cast<std::uint32_t>(header.opcode)));
        }
        cursor += header.bytes;
    }
    return parsed;
}

bool _isWriteOpcode(Apr::Opcode opcode) {
    switch (opcode) {
    case Apr::Opcode::WriteAddress:
    case Apr::Opcode::WriteCounter:
    case Apr::Opcode::WriteKernelEventQueue:
    case Apr::Opcode::WriteAddressFromTimeCounter:
    case Apr::Opcode::WriteAddressFromCounter:
    case Apr::Opcode::WriteAddressFromCounterPair:
        return true;
    default:
        return false;
    }
}

std::optional<std::uint64_t> _writeGuestAddress(const ParsedCommand& command) {
    switch (command.opcode) {
    case Apr::Opcode::WriteAddress:
        return command.writeAddress.address;
    case Apr::Opcode::WriteAddressFromTimeCounter:
    case Apr::Opcode::WriteAddressFromCounter:
    case Apr::Opcode::WriteAddressFromCounterPair:
        return command.writeFromCounter.address;
    default:
        return std::nullopt;
    }
}

bool _waitReady(const Apr::WaitCommand& command, bool counter, std::uint32_t unused, std::uint64_t reference) {
    const std::uint64_t value = counter
        ? _readCounter(command.counter, command.access)
        : std::atomic_ref<std::uint64_t>(*reinterpret_cast<std::uint64_t*>(command.address)).load(std::memory_order_acquire);
    return _waitSatisfied(command.compare, (value & command.mask) << unused, reference);
}

bool _tryWaitCommand(const Apr::WaitCommand& command, bool counter) {
    const std::uint32_t unused = counter ? 64u - _counterField(command.access).bits : 0u;
    if (!counter) static_cast<void>(_loadGuestAddress(command.address));
    const std::uint64_t reference = (command.reference & command.mask) << unused;
    return _waitReady(command, counter, unused, reference);
}

std::atomic<bool> g_aprStopping{false};

void _waitCommand(const Apr::WaitCommand& command, bool counter) {
    const std::uint32_t unused = counter ? 64u - _counterField(command.access).bits : 0u;
    if (!counter) static_cast<void>(_loadGuestAddress(command.address));
    const std::uint64_t reference = (command.reference & command.mask) << unused;
    if (counter) {
        std::unique_lock lock(g_counterWrites);
        g_counterChanged.wait(lock, [&] { return g_aprStopping.load(std::memory_order_acquire) || _waitReady(command, true, unused, reference); });
        return;
    }
    while (!g_aprStopping.load(std::memory_order_acquire) && !_waitReady(command, false, unused, reference)) PreciseSleepUs(50);
}

void _executeNonRead(const ParsedCommand& command) {
    switch (command.opcode) {
    case Apr::Opcode::AmmMap:
    case Apr::Opcode::AmmMapDirect:
        _ammMap(command.ammMap, command.opcode == Apr::Opcode::AmmMapDirect);
        return;
    case Apr::Opcode::AmmUnmap:
        _ammUnmap(command.ammUnmap);
        return;
    case Apr::Opcode::AmmRemap:
    case Apr::Opcode::AmmMultiMap:
        _ammRemap(command.ammRemap, command.opcode == Apr::Opcode::AmmMultiMap, false);
        return;
    case Apr::Opcode::AmmRemapIntoPrt:
        _ammRemap(command.ammRemap, false, true);
        return;
    case Apr::Opcode::AmmMapAsPrt:
        _ammMapAsPrt(command.ammUnmap);
        return;
    case Apr::Opcode::AmmUnmapToPrt:
        _ammUnmapToPrt(command.ammUnmap);
        return;
    case Apr::Opcode::AmmAllocatePaForPrt:
        _ammAllocatePrt(command.ammProtect);
        return;
    case Apr::Opcode::AmmModifyProtect:
    case Apr::Opcode::AmmModifyMtypeProtect:
        _ammProtect(command.ammProtect, command.opcode == Apr::Opcode::AmmModifyMtypeProtect);
        return;
    case Apr::Opcode::MapEnd:
        return;
    case Apr::Opcode::WriteAddress:
        _writeAddress(command.writeAddress);
        return;
    case Apr::Opcode::WriteCounter:
        _writeCounter(command.writeCounter);
        return;
    case Apr::Opcode::WaitOnAddress:
    case Apr::Opcode::WaitOnCounter:
        _waitCommand(command.wait, command.opcode == Apr::Opcode::WaitOnCounter);
        return;
    case Apr::Opcode::WriteKernelEventQueue:
        EqueueTriggerEvent_nid_postfix(static_cast<KernelEqueue>(command.writeEqueue.equeue), static_cast<uintptr_t>(command.writeEqueue.ident), EVFILT_AMPR, reinterpret_cast<void*>(command.writeEqueue.data));
        return;
    case Apr::Opcode::WriteAddressFromTimeCounter:
        _storeGuestAddress(command.writeFromCounter.address, sceKernelGetProcessTimeCounter());
        return;
    case Apr::Opcode::WriteAddressFromCounter:
    case Apr::Opcode::WriteAddressFromCounterPair: {
        std::uint64_t value = _counter(command.writeFromCounter.counter0);
        if (command.opcode == Apr::Opcode::WriteAddressFromCounterPair) value |= static_cast<std::uint64_t>(_counter(command.writeFromCounter.counter1)) << 32u;
        _storeGuestAddress(command.writeFromCounter.address, value);
        return;
    }
    default:
        throw std::runtime_error("APR: unknown opcode " + std::to_string(static_cast<std::uint32_t>(command.opcode)));
    }
}

std::optional<std::size_t> _executeInline(const std::vector<ParsedCommand>& commands, int& status) {
    std::vector<char> staging;
    for (std::size_t index = 0; index < commands.size(); ++index) {
        const auto& command = commands[index];
        if (command.opcode == Apr::Opcode::ReadFile) {
            if (const int failure = _readFile(command.readFile, staging); failure != 0 && status == 0) status = failure;
            continue;
        }
        if (command.opcode == Apr::Opcode::WaitOnAddress || command.opcode == Apr::Opcode::WaitOnCounter) {
            if (!_tryWaitCommand(command.wait, command.opcode == Apr::Opcode::WaitOnCounter)) return index;
            continue;
        }
        _executeNonRead(command);
    }
    return std::nullopt;
}

bool _overlapsReadRanges(const std::map<std::uint64_t, std::uint64_t>& ranges, std::uint64_t start, std::uint64_t end) {
    const auto it = ranges.lower_bound(start);
    if (it != ranges.end() && it->first < end) return true;
    if (it != ranges.begin() && std::prev(it)->second > start) return true;
    return false;
}

bool _overlapsPendingWrites(const std::map<std::uint64_t, std::size_t>& writes, std::uint64_t start, std::uint64_t end) {
    const std::uint64_t lower = start >= 7u ? start - 7u : 0u;
    const auto it = writes.lower_bound(lower);
    return it != writes.end() && it->first < end;
}

}

extern "C" {

int AmmGiveDirectMemory_nid_no_patch(std::int64_t searchStart, std::int64_t searchEnd, std::size_t size, std::size_t alignment, int usage, std::int64_t* offset) {
    if (!offset || (usage != 0 && usage != 1)) return SCE_KERNEL_ERROR_EINVAL;
    const int result = sceKernelAllocateDirectMemory(searchStart, searchEnd, size, alignment, 0, offset);
    if (result != 0 || usage == 0) return result;
    auto& state = _amm();
    const std::lock_guard lock(state.lock);
    _returnPoolPages(state, static_cast<std::uint64_t>(*offset), size);
    return 0;
}

void AmmVirtualAddressRanges_nid_no_patch(std::uint64_t* start, std::uint64_t* end, std::uint64_t* multimapStart, std::uint64_t* multimapEnd) {
    auto& state = _amm();
    const std::lock_guard lock(state.lock);
    const auto base = _ammBase(state);
    if (start) *start = base;
    if (end) *end = base + AmmRangeBytes;
    if (multimapStart) *multimapStart = base + AmmRangeBytes;
    if (multimapEnd) *multimapEnd = base + AmmReservedBytes;
}

}

namespace {

constexpr std::size_t AprReaderThreads = 16;
constexpr std::size_t AprMaxInFlightPerQueue = 32;

struct AprBufferEntry {
    std::uint32_t id = 0;
    std::vector<ParsedCommand> commands;
    std::size_t retireIndex = 0;
    std::size_t scanIndex = 0;
    int status = 0;
};

struct AprQueue {
    std::mutex submit;
    std::mutex mutex;
    std::condition_variable wake;
    std::condition_variable drained;
    std::uint32_t priority = 0;
    bool stopping = false;
    bool executingNonRead = false;
    std::deque<std::unique_ptr<AprBufferEntry>> active;
    std::size_t scanBufferIndex = 0;
    std::size_t inFlightReads = 0;
    bool soloInFlight = false;
    std::map<std::uint64_t, std::uint64_t> inFlightReadRanges;
    std::map<std::uint64_t, std::size_t> pendingWriteCounts;
    std::uint64_t eventGen = 0;
};

struct AprReadJob {
    Apr::ReadFileCommand command;
    AprQueue* queue = nullptr;
    AprBufferEntry* entry = nullptr;
    std::size_t commandIndex = 0;
};

struct AprReaderPool {
    std::mutex mutex;
    std::condition_variable ready;
    std::map<std::uint32_t, std::deque<AprReadJob>> jobsByPriority;
    bool stopping = false;
};

struct AprRuntime {
    std::mutex mutex;
    bool stopping = false;
    AprQueue* ammQueue = nullptr;
    std::map<std::uint32_t, AprQueue*> queues;
    AprReaderPool* pool = nullptr;
};

AprRuntime& _runtime() {
    static AprRuntime* const state = new AprRuntime();
    return *state;
}

std::atomic<AprReaderPool*> g_readerPool{nullptr};

void _cancelQueueReads(AprQueue& queue, std::size_t count) {
    if (count == 0) return;
    bool notifyDrained = false;
    {
        std::lock_guard lock(queue.mutex);
        queue.inFlightReads -= count;
        ++queue.eventGen;
        notifyDrained = queue.stopping && queue.inFlightReads == 0 && !queue.executingNonRead;
    }
    if (notifyDrained) queue.drained.notify_all();
}

void _shutdownApr() {
    g_aprStopping.store(true, std::memory_order_release);
    {
        std::lock_guard lock(g_counterWrites);
    }
    g_counterChanged.notify_all();
    std::vector<AprQueue*> queues;
    AprReaderPool* pool = nullptr;
    {
        auto& runtime = _runtime();
        std::lock_guard lock(runtime.mutex);
        runtime.stopping = true;
        if (runtime.ammQueue != nullptr) queues.push_back(runtime.ammQueue);
        for (const auto& [priority, queue] : runtime.queues) {
            if (queue != nullptr) queues.push_back(queue);
        }
        pool = runtime.pool;
    }
    for (AprQueue* queue : queues) {
        {
            std::lock_guard lock(queue->mutex);
            queue->stopping = true;
            ++queue->eventGen;
        }
        queue->wake.notify_all();
    }
    if (pool != nullptr) {
        std::map<std::uint32_t, std::deque<AprReadJob>> dropped;
        {
            std::lock_guard lock(pool->mutex);
            pool->stopping = true;
            dropped.swap(pool->jobsByPriority);
        }
        std::unordered_map<AprQueue*, std::size_t> cancelled;
        for (const auto& [priority, jobs] : dropped) {
            for (const auto& job : jobs) ++cancelled[job.queue];
        }
        for (const auto& [queue, count] : cancelled) {
            _cancelQueueReads(*queue, count);
        }
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    for (AprQueue* queue : queues) {
        std::unique_lock lock(queue->mutex);
        queue->drained.wait_until(lock, deadline, [&] {
            return queue->inFlightReads == 0 && !queue->executingNonRead;
        });
    }
}

void _registerShutdown() {
    static std::once_flag registered;
    std::call_once(registered, [] {
        try {
            LibcRegisterShutdown_nid_postfix(&_shutdownApr);
        } catch (const std::exception&) {
        }
    });
}

void _finishRead(AprQueue& queue, AprBufferEntry& entry, std::size_t commandIndex, int status) {
    bool stopping = false;
    bool notifyDrained = false;
    {
        std::lock_guard lock(queue.mutex);
        auto& command = entry.commands[commandIndex];
        command.readStatus = status;
        command.completed = true;
        if (command.trackedRange) {
            queue.inFlightReadRanges.erase(command.readFile.destination);
            command.trackedRange = false;
        }
        if (command.soloRead) {
            queue.soloInFlight = false;
            command.soloRead = false;
        }
        --queue.inFlightReads;
        ++queue.eventGen;
        stopping = queue.stopping;
        notifyDrained = stopping && queue.inFlightReads == 0 && !queue.executingNonRead;
    }
    if (!stopping) queue.wake.notify_one();
    if (notifyDrained) queue.drained.notify_all();
}

AprReaderPool& _readerPool() {
    if (auto* existing = g_readerPool.load(std::memory_order_acquire)) return *existing;
    _registerShutdown();
    auto& runtime = _runtime();
    std::lock_guard lock(runtime.mutex);
    if (runtime.pool == nullptr) {
        auto* created = new AprReaderPool();
        created->stopping = runtime.stopping;
        if (!created->stopping) {
            for (std::size_t worker = 0; worker < AprReaderThreads; ++worker) {
                Libc::StartHostThread([created] {
                    std::vector<char> staging(AprStagingBytes);
                    for (;;) {
                        AprReadJob job;
                        {
                            std::unique_lock workerLock(created->mutex);
                            created->ready.wait(workerLock, [&] { return !created->stopping && !created->jobsByPriority.empty(); });
                            auto highest = created->jobsByPriority.begin();
                            job = highest->second.front();
                            highest->second.pop_front();
                            if (highest->second.empty()) created->jobsByPriority.erase(highest);
                        }
                        int status = 0;
                        try {
                            status = _readFile(job.command, staging);
                        } catch (const std::exception& error) {
                            std::fprintf(stderr, "APR: %s\n", error.what());
                            std::fflush(stderr);
                            std::abort();
                        }
                        _finishRead(*job.queue, *job.entry, job.commandIndex, status);
                    }
                }).detach();
            }
        }
        runtime.pool = created;
        g_readerPool.store(created, std::memory_order_release);
    }
    return *runtime.pool;
}

void _enqueueReads(std::uint32_t priority, const std::vector<AprReadJob>& batch) {
    if (batch.empty()) return;
    auto& pool = _readerPool();
    const auto count = batch.size();
    bool dropped = false;
    {
        std::lock_guard lock(pool.mutex);
        if (pool.stopping) {
            dropped = true;
        } else {
            auto& jobs = pool.jobsByPriority[priority];
            for (const auto& job : batch) jobs.push_back(job);
        }
    }
    if (dropped) {
        _cancelQueueReads(*batch.front().queue, count);
        return;
    }
    if (count == 1) pool.ready.notify_one();
    else pool.ready.notify_all();
}

struct AprCompletion {
    std::mutex mutex;
    std::condition_variable done;
    std::set<std::uint32_t> outstanding;
    std::map<std::uint32_t, int> failures;
    std::uint32_t issued = 0;
};

constexpr std::size_t MaxRecordedFailures = 4096;

AprCompletion& _completion(bool amm) {
    static AprCompletion* const completions[2] = {new AprCompletion(), new AprCompletion()};
    return *completions[amm ? 1 : 0];
}

void _complete(bool amm, std::uint32_t id, int status) {
    auto& completion = _completion(amm);
    {
        std::lock_guard lock(completion.mutex);
        completion.outstanding.erase(id);
        if (status != 0) {
            completion.failures[id] = status;
            while (completion.failures.size() > MaxRecordedFailures) completion.failures.erase(completion.failures.begin());
        }
    }
    completion.done.notify_all();
}

AprQueue* _startQueue(bool amm, std::uint32_t priority, bool stopping) {
    auto* created = new AprQueue();
    created->priority = priority;
    created->stopping = stopping;
    if (stopping) return created;
    Libc::StartHostThread([created, amm] {
        std::vector<AprReadJob> dispatchBatch;
        std::unique_lock lock(created->mutex);
        for (;;) {
            if (created->stopping) {
                created->wake.wait(lock, [] { return false; });
            }
            const auto generation = created->eventGen;
            bool progressed = false;
            while (!created->stopping && !created->active.empty()) {
                auto& entry = *created->active.front();
                if (entry.retireIndex == entry.commands.size()) {
                    const auto completedId = entry.id;
                    const auto completedStatus = entry.status;
                    progressed = true;
                    lock.unlock();
                    _complete(amm, completedId, completedStatus);
                    lock.lock();
                    created->active.pop_front();
                    if (created->scanBufferIndex > 0) --created->scanBufferIndex;
                    continue;
                }
                auto& command = entry.commands[entry.retireIndex];
                if (command.opcode == Apr::Opcode::ReadFile) {
                    if (!command.completed) break;
                    if (command.readStatus != 0 && entry.status == 0) entry.status = command.readStatus;
                    ++entry.retireIndex;
                    progressed = true;
                    continue;
                }
                const bool scannedWrite = _isWriteOpcode(command.opcode) && entry.scanIndex > entry.retireIndex;
                const auto writeAddress = scannedWrite ? _writeGuestAddress(command) : std::nullopt;
                if (entry.scanIndex == entry.retireIndex) ++entry.scanIndex;
                const ParsedCommand copy = command;
                created->executingNonRead = true;
                lock.unlock();
                try {
                    _executeNonRead(copy);
                } catch (const std::exception& error) {
                    std::fprintf(stderr, "APR: %s\n", error.what());
                    std::fflush(stderr);
                    std::abort();
                }
                lock.lock();
                created->executingNonRead = false;
                if (writeAddress) {
                    const auto it = created->pendingWriteCounts.find(*writeAddress);
                    if (it != created->pendingWriteCounts.end() && --it->second == 0) created->pendingWriteCounts.erase(it);
                }
                ++entry.retireIndex;
                progressed = true;
                if (created->stopping && created->inFlightReads == 0) {
                    lock.unlock();
                    created->drained.notify_all();
                    lock.lock();
                }
            }
            if (created->stopping) continue;
            dispatchBatch.clear();
            while (created->scanBufferIndex < created->active.size() && !created->soloInFlight && created->inFlightReads < AprMaxInFlightPerQueue) {
                auto& entry = *created->active[created->scanBufferIndex];
                bool blocked = false;
                while (entry.scanIndex < entry.commands.size()) {
                    auto& command = entry.commands[entry.scanIndex];
                    if (command.opcode == Apr::Opcode::ReadFile) {
                        if (created->soloInFlight || created->inFlightReads >= AprMaxInFlightPerQueue) {
                            blocked = true;
                            break;
                        }
                        const std::uint64_t dst = command.readFile.destination;
                        const std::uint64_t size = command.readFile.size;
                        const bool overflows = size > 0 && size > std::numeric_limits<std::uint64_t>::max() - dst;
                        if (overflows) {
                            if (created->inFlightReads > 0 || !created->pendingWriteCounts.empty()) {
                                blocked = true;
                                break;
                            }
                            command.soloRead = true;
                            created->soloInFlight = true;
                        } else if (size > 0) {
                            const std::uint64_t end = dst + size;
                            if (_overlapsReadRanges(created->inFlightReadRanges, dst, end) || _overlapsPendingWrites(created->pendingWriteCounts, dst, end)) {
                                blocked = true;
                                break;
                            }
                            created->inFlightReadRanges.emplace(dst, end);
                            command.trackedRange = true;
                        }
                        command.dispatched = true;
                        ++created->inFlightReads;
                        dispatchBatch.push_back({command.readFile, created, &entry, entry.scanIndex});
                        ++entry.scanIndex;
                        if (created->soloInFlight) {
                            blocked = true;
                            break;
                        }
                        continue;
                    }
                    if (_isWriteOpcode(command.opcode)) {
                        if (const auto address = _writeGuestAddress(command)) ++created->pendingWriteCounts[*address];
                        ++entry.scanIndex;
                        continue;
                    }
                    blocked = true;
                    break;
                }
                if (blocked) break;
                ++created->scanBufferIndex;
            }
            if (!dispatchBatch.empty()) {
                progressed = true;
                lock.unlock();
                _enqueueReads(created->priority, dispatchBatch);
                lock.lock();
            }
            if (!progressed && created->eventGen == generation && !created->stopping) {
                created->wake.wait(lock, [&] { return created->stopping || created->eventGen != generation; });
            }
        }
    }).detach();
    return created;
}

AprQueue& _queue(bool amm, std::uint32_t priority) {
    _registerShutdown();
    auto& runtime = _runtime();
    std::lock_guard lock(runtime.mutex);
    if (amm) {
        if (runtime.ammQueue == nullptr) runtime.ammQueue = _startQueue(true, 0, runtime.stopping);
        return *runtime.ammQueue;
    }
    auto& queue = runtime.queues[priority];
    if (queue == nullptr) queue = _startQueue(false, priority, runtime.stopping);
    return *queue;
}

std::optional<std::uint32_t> _submit(const std::uint8_t* base, std::uint32_t bytes, bool amm, std::uint32_t priority = 0, std::uint32_t* guestId = nullptr, std::uint32_t* guestResult = nullptr) {
    auto commands = _parseCommands(base, bytes);
    auto& queue = _queue(amm, priority);
    auto& completion = _completion(amm);
    std::lock_guard submitLock(queue.submit);
    std::uint32_t id;
    {
        std::lock_guard lock(completion.mutex);
        id = ++completion.issued;
        completion.outstanding.insert(id);
    }
    const std::uint32_t succeeded = 0;
    if ((guestId && !GuestCopyOut_nid_no_patch(guestId, &id, sizeof(id))) || (guestResult && !GuestCopyOut_nid_no_patch(guestResult, &succeeded, sizeof(succeeded)))) {
        _complete(amm, id, 0);
        return std::nullopt;
    }
    const auto enqueue = [&](std::size_t startIndex, int status) {
        auto entry = std::make_unique<AprBufferEntry>();
        entry->id = id;
        entry->commands = std::move(commands);
        entry->retireIndex = startIndex;
        entry->scanIndex = startIndex;
        entry->status = status;
        {
            std::lock_guard lock(queue.mutex);
            queue.active.push_back(std::move(entry));
            ++queue.eventGen;
        }
        queue.wake.notify_one();
    };
    if (!amm) {
        enqueue(0, 0);
        return id;
    }
    bool queued;
    {
        std::lock_guard lock(queue.mutex);
        queued = !queue.active.empty();
    }
    if (queued) {
        enqueue(0, 0);
        return id;
    }
    int status = 0;
    try {
        if (const auto deferred = _executeInline(commands, status)) {
            enqueue(*deferred, status);
            return id;
        }
    } catch (...) {
        _complete(amm, id, status);
        throw;
    }
    _complete(amm, id, status);
    return id;
}

int _submissionStatus(std::uint32_t id, bool amm, bool wait) {
    auto& completion = _completion(amm);
    std::unique_lock lock(completion.mutex);
    if (wait) completion.done.wait(lock, [&] { return id > completion.issued || !completion.outstanding.contains(id); });
    const auto failure = completion.failures.find(id);
    return failure == completion.failures.end() ? 0 : failure->second;
}

void _waitSubmitted(std::uint32_t id, bool amm) {
    _submissionStatus(id, amm, true);
}

}

extern "C" {

std::uint32_t AmmSubmit_nid_no_patch(void* base, std::uint32_t bytes) {
    return *_submit(static_cast<const std::uint8_t*>(base), bytes, true);
}

bool AmmSubmitted_nid_no_patch(std::uint32_t id) {
    if (id == 0) return false;
    {
        auto& completion = _completion(true);
        std::lock_guard lock(completion.mutex);
        if (id > completion.issued) return false;
    }
    _waitSubmitted(id, true);
    return true;
}

int APS5_VABI sceKernelAprResolveFilepathsToIds(const char** paths, uint32_t count, uint32_t* ids, uint32_t* error_index) {
    if (!paths || !ids) return _fail(GUEST_EINVAL);
    return _resolveAll(nullptr, paths, count, ids, nullptr, error_index);
}

int APS5_VABI sceKernelAprResolveFilepathsToIdsAndFileSizes(const char** paths, uint32_t count, uint32_t* ids, uint64_t* sizes, uint32_t* error_index) {
    if (!paths || !ids || !sizes) return _fail(GUEST_EINVAL);
    return _resolveAll(nullptr, paths, count, ids, sizes, error_index);
}

int APS5_VABI sceKernelAprResolveFilepathsWithPrefixToIdsAndFileSizes(const char* prefix, const char** paths, uint32_t count, uint32_t* ids, uint64_t* sizes, uint32_t* error_index) {
    if (!prefix || !paths || !ids) return _fail(GUEST_EINVAL);
    return _resolveAll(prefix, paths, count, ids, sizes, error_index);
}

int APS5_VABI sceKernelAprResolveFilepathsWithPrefixToIds(const char* prefix, const char** paths, uint32_t count, uint32_t* ids, uint32_t* error_index) {
    return sceKernelAprResolveFilepathsWithPrefixToIdsAndFileSizes(prefix, paths, count, ids, nullptr, error_index);
}

int APS5_VABI sceKernelAprGetFileSize(uint32_t id, uint64_t* size) {
    if (!_known(id)) return _fail(GUEST_ENOTSUP);
    if (!size) return _fail(GUEST_EINVAL);
    const std::uint64_t bytes = _file(id).size;
    if (!GuestCopyOut_nid_no_patch(size, &bytes, sizeof(bytes))) return _fail(GUEST_EFAULT);
    return 0;
}

int APS5_VABI sceKernelAprGetFileStat(uint32_t id, FileStat* stat) {
    if (!_known(id)) return _fail(GUEST_ENOTSUP);
    if (!stat) return _fail(GUEST_EINVAL);
    FileStat result{};
    const auto file = _file(id);
    if (!file.archived || !File::FillArchivedStat(file.path, &result)) File::FillFileStat(file.path, &result);
    if (!GuestCopyOut_nid_no_patch(stat, &result, sizeof(result))) return _fail(GUEST_EFAULT);
    return 0;
}

std::optional<std::vector<std::uint8_t>> _guestCommands(const Apr::CommandBufferObject& object) {
    if (object.offset > object.size) return std::nullopt;
    std::vector<std::uint8_t> commands;
    try {
        commands.resize(object.offset);
    } catch (const std::bad_alloc&) {
        return std::nullopt;
    }
    if (object.offset != 0 && !GuestCopyIn_nid_no_patch(commands.data(), object.base, object.offset)) return std::nullopt;
    return commands;
}

int _submitGuest(const Apr::CommandBufferObject* buffer, uint32_t priority, uint32_t* id, uint32_t* result) {
    if (!buffer) return _fail(GUEST_EINVAL);
    Apr::CommandBufferObject object{};
    if (!GuestCopyIn_nid_no_patch(&object, buffer, sizeof(object))) return _fail(GUEST_EFAULT);
    const auto commands = _guestCommands(object);
    if (!commands) return _fail(GUEST_EFAULT);
    if (!_submit(commands->data(), static_cast<std::uint32_t>(commands->size()), false, priority, id, result)) return _fail(GUEST_EFAULT);
    return 0;
}

int APS5_VABI sceKernelAprSubmitCommandBuffer(const Apr::CommandBufferObject* buffer, uint32_t priority) {
    return _submitGuest(buffer, priority, nullptr, nullptr);
}

int APS5_VABI sceKernelAprSubmitCommandBufferAndGetId(const Apr::CommandBufferObject* buffer, uint32_t priority, uint32_t* id) {
    if (!id) return _fail(GUEST_EINVAL);
    return _submitGuest(buffer, priority, id, nullptr);
}

int APS5_VABI sceKernelAprSubmitCommandBufferAndGetResult(const Apr::CommandBufferObject* buffer, uint32_t priority, uint32_t* result, uint32_t* id) {
    if (!result) return _fail(GUEST_EINVAL);
    if (!id) return _fail(GUEST_EINVAL);
    return _submitGuest(buffer, priority, id, result);
}

int APS5_VABI sceKernelAprWaitCommandBuffer(uint32_t id) {
    return _submissionStatus(id, false, true);
}

int APS5_VABI sceKernelAprResolveFilepathsToIdsForEach(const char** paths, uint32_t count, uint32_t* ids, int* results) {
    return _resolveForEach(nullptr, paths, count, ids, nullptr, results);
}

int APS5_VABI sceKernelAprResolveFilepathsToIdsAndFileSizesForEach(const char** paths, uint32_t count, uint32_t* ids, uint64_t* sizes, int* results) {
    if (!sizes) return _fail(GUEST_EINVAL);
    return _resolveForEach(nullptr, paths, count, ids, sizes, results);
}

int APS5_VABI sceKernelAprResolveFilepathsWithPrefixToIdsForEach(const char* prefix, const char** paths, uint32_t count, uint32_t* ids, int* results) {
    if (!prefix) return _fail(GUEST_EINVAL);
    return _resolveForEach(prefix, paths, count, ids, nullptr, results);
}

int APS5_VABI sceKernelAprResolveFilepathsWithPrefixToIdsAndFileSizesForEach(const char* prefix, const char** paths, uint32_t count, uint32_t* ids, uint64_t* sizes, int* results) {
    if (!prefix || !sizes) return _fail(GUEST_EINVAL);
    return _resolveForEach(prefix, paths, count, ids, sizes, results);
}

bool _validWriteRange(std::uint64_t address, std::uint64_t size) {
    constexpr std::uint64_t pageMask = 0x3FFFu;
    return address != 0u && size != 0u && ((address | size) & pageMask) == 0u && address + size > address;
}

bool _validWriteProtection(std::uint64_t protection) {
    return (protection & ~0x3F3ULL) == 0u;
}

int APS5_VABI sceKernelWriteModifyMtypeProtectCommand(void* dst, std::uint64_t address, std::uint64_t size, std::uint64_t type, std::uint64_t protection, std::uint64_t mask, std::uint64_t* outSize) {
    if (!_validWriteRange(address, size) || !_validWriteProtection(protection) || !_validWriteProtection(mask)) return SCE_KERNEL_ERROR_EINVAL;
    const Apr::AmmProtectCommand command{{Apr::Opcode::AmmModifyMtypeProtect, sizeof(command)}, address, size, static_cast<std::int32_t>(type), static_cast<std::int32_t>(protection), static_cast<std::int32_t>(mask), 0};
    if (dst && !GuestCopyOut_nid_no_patch(dst, &command, sizeof(command))) return SCE_KERNEL_ERROR_EFAULT;
    const std::uint64_t commandSize = sizeof(command);
    if (outSize && !GuestCopyOut_nid_no_patch(outSize, &commandSize, sizeof(commandSize))) return SCE_KERNEL_ERROR_EFAULT;
    return 0;
}

int APS5_VABI sceKernelWriteRemapIntoPrtCommand(std::uint32_t* dst, std::uint64_t address, std::uint64_t source, std::uint64_t size, int protection, int opcode, std::uint64_t* outSize) {
    if (!_validWriteRange(address, size) || !_validWriteRange(source, size) || !_validWriteProtection(static_cast<std::uint32_t>(protection))) return SCE_KERNEL_ERROR_EINVAL;
    const Apr::AmmRemapCommand command{{Apr::Opcode::AmmRemapIntoPrt, sizeof(command)}, address, source, size, protection, opcode ? opcode : 1011};
    if (dst && !GuestCopyOut_nid_no_patch(dst, &command, sizeof(command))) return SCE_KERNEL_ERROR_EFAULT;
    const std::uint64_t commandSize = sizeof(command);
    if (outSize && !GuestCopyOut_nid_no_patch(outSize, &commandSize, sizeof(commandSize))) return SCE_KERNEL_ERROR_EFAULT;
    return 0;
}

}
