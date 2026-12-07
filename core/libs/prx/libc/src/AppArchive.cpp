#include "prx/libc/include/AppArchive.hpp"
#include "prx/libc/include/General.hpp"

#include <zarchive/zarchivereader.h>
#include <cstdlib>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

namespace {

using PkgListCb = void (*)(void*, const char*, int, std::uint32_t, std::uint64_t);

#ifdef _WIN32
using SharedLibrary = HMODULE;
SharedLibrary OpenSharedLibrary(const char* name) { return LoadLibraryA(name); }
void* LookupSharedSymbol(SharedLibrary library, const char* name) {
    return reinterpret_cast<void*>(GetProcAddress(library, name));
}
constexpr const char* DefaultPkgStreamLibrary = "libpkgstream.dll";
#else
using SharedLibrary = void*;
SharedLibrary OpenSharedLibrary(const char* name) { return dlopen(name, RTLD_NOW); }
void* LookupSharedSymbol(SharedLibrary library, const char* name) { return dlsym(library, name); }
constexpr const char* DefaultPkgStreamLibrary = "libpkgstream.so";
#endif

struct PkgApi {
    SharedLibrary handle = nullptr;
    int (*open)(const char*) = nullptr;
    int (*lookup)(const char*, std::uint32_t*, int*, std::uint64_t*) = nullptr;
    std::uint64_t (*read)(std::uint32_t, std::uint64_t, void*, std::uint64_t) = nullptr;
    int (*list)(std::uint32_t, PkgListCb, void*) = nullptr;
};

struct Archive {
    std::mutex mutex;
    bool opened = false;
    bool pkg = false;
    PkgApi pkg_api;
    std::unique_ptr<ZArchiveReader> reader;
    std::filesystem::path path;
    std::filesystem::path app0;
};

Archive& State() {
    static auto* archive = new Archive;
    return *archive;
}

bool SameComponent(std::string_view left, std::string_view right) {
    if (left.size() != right.size()) return false;
    const auto fold = [](unsigned char value) { return value >= 'A' && value <= 'Z' ? value + ('a' - 'A') : value; };
    for (std::size_t i = 0; i < left.size(); ++i) if (fold(left[i]) != fold(right[i])) return false;
    return true;
}

namespace {

std::filesystem::path App0ArchiveOverride() {
#ifdef _WIN32
    wchar_t buffer[32768];
    const DWORD length = GetEnvironmentVariableW(L"ANYPS5_APP0_ZAR", buffer, static_cast<DWORD>(std::size(buffer)));
    if (length == 0 || length >= std::size(buffer)) return {};
    return std::filesystem::path(std::wstring(buffer, length));
#else
    const char* value = std::getenv("ANYPS5_APP0_ZAR");
    if (value == nullptr || value[0] == '\0') return {};
    return std::filesystem::path(value);
#endif
}

bool NonEmptyEnvironment(const char* name) {
    const char* value = std::getenv(name);
    return value != nullptr && value[0] != '\0';
}

}

Archive& Opened() {
    auto& archive = State();
    {
        std::lock_guard lock(archive.mutex);
        if (archive.opened) return archive;
    }
    const auto app0 = ResolveDiskPath_nid_no_patch("/app0").lexically_normal();
    const auto archive_override = App0ArchiveOverride();
    const bool has_package = NonEmptyEnvironment("ANYPS5_PKG");
    if (has_package && !archive_override.empty()) {
        throw std::runtime_error("ANYPS5_PKG and ANYPS5_APP0_ZAR are both set; choose exactly one archive source");
    }
    if (const char* pkg_path = std::getenv("ANYPS5_PKG"); has_package) {
        std::lock_guard lock(archive.mutex);
        if (archive.opened) return archive;
        const char* lib_path = std::getenv("ANYPS5_PKGSTREAM");
        archive.pkg_api.handle = OpenSharedLibrary(lib_path != nullptr ? lib_path : DefaultPkgStreamLibrary);
        if (archive.pkg_api.handle != nullptr) {
            archive.pkg_api.open = reinterpret_cast<decltype(archive.pkg_api.open)>(LookupSharedSymbol(archive.pkg_api.handle, "pkg_stream_open"));
            archive.pkg_api.lookup = reinterpret_cast<decltype(archive.pkg_api.lookup)>(LookupSharedSymbol(archive.pkg_api.handle, "pkg_stream_lookup"));
            archive.pkg_api.read = reinterpret_cast<decltype(archive.pkg_api.read)>(LookupSharedSymbol(archive.pkg_api.handle, "pkg_stream_read"));
            archive.pkg_api.list = reinterpret_cast<decltype(archive.pkg_api.list)>(LookupSharedSymbol(archive.pkg_api.handle, "pkg_stream_list"));
            if (archive.pkg_api.open != nullptr && archive.pkg_api.lookup != nullptr &&
                archive.pkg_api.read != nullptr && archive.pkg_api.list != nullptr &&
                archive.pkg_api.open(pkg_path) != 0) {
                archive.pkg = true;
                archive.path = pkg_path;
                archive.app0 = app0;
                archive.opened = true;
                return archive;
            }
        }
        throw std::runtime_error("ANYPS5_PKG is set but libpkgstream could not open it: " + std::string(pkg_path));
    }
    std::lock_guard lock(archive.mutex);
    if (archive.opened) return archive;
    const char* no_archive = std::getenv("ANYPS5_APP0_ZAR_NONE");
    if (no_archive != nullptr && no_archive[0] != '\0') {
        if (!archive_override.empty()) {
            throw std::runtime_error("ANYPS5_APP0_ZAR and ANYPS5_APP0_ZAR_NONE are both set; choose one");
        }
        archive.app0 = app0;
        archive.opened = true;
        return archive;
    }
    auto candidate = app0;
    candidate += ".zar";
    if (!archive_override.empty()) {
        candidate = std::filesystem::absolute(archive_override).lexically_normal();
    }
    std::error_code error;
    if (std::filesystem::is_regular_file(candidate, error)) {
        archive.reader.reset(ZArchiveReader::OpenFromFile(candidate));
        if (!archive.reader) throw std::runtime_error("the selected app0 archive is not a readable ZArchive: " + candidate.string());
        archive.path = candidate;
    } else if (!archive_override.empty()) {
        throw std::runtime_error("ANYPS5_APP0_ZAR is not a readable file: " + candidate.string());
    }
    archive.app0 = app0;
    archive.opened = true;
    return archive;
}

bool ArchiveRelative(const Archive& archive, const std::filesystem::path& hostPath, std::string& relative) {
    const auto normal = hostPath.lexically_normal();
    auto part = normal.begin();
    for (const auto& component : archive.app0) {
        if (part == normal.end() || !SameComponent(part->generic_string(), component.generic_string())) return false;
        ++part;
    }
    relative.clear();
    for (; part != normal.end(); ++part) {
        const auto name = part->generic_string();
        if (name.empty() || name == ".") continue;
        if (name == "..") return false;
        if (!relative.empty()) relative += '/';
        relative += name;
    }
    return true;
}

// Bounded, asynchronous read-ahead for the FPKG backend.
//
// The guest thread must not pay for the next block decode while it is still
// using the bytes it just read. A single worker performs a small forward read
// through the existing libpkgstream ABI; that read populates the package's
// decoded-block cache, so the guest's next read hits it without a second raw
// data copy living in libc. Random or non-PKG reads never schedule work.
struct ReadAheadToken {
    std::atomic<bool> cancelled {false};
    std::atomic<bool> finished {false};
};

class PkgReadAhead {
public:
    static PkgReadAhead& Get() {
        static auto* service = new PkgReadAhead;
        return *service;
    }

    static constexpr std::uint64_t MaxChunk = 128 * 1024;
    static constexpr std::size_t MaxQueued = 16;

    void Schedule(const std::shared_ptr<ReadAheadToken>& token, std::uint32_t handle,
                  std::uint64_t offset, std::uint64_t length) {
        if (!token) return;
        if (!Enabled() || length == 0) {
            token->finished.store(true, std::memory_order_release);
            return;
        }
        {
            std::lock_guard lock(m_mutex);
            if (m_jobs.size() >= MaxQueued) {
                token->finished.store(true, std::memory_order_release);
                return;
            }
            m_jobs.push_back({token, handle, offset, std::min(length, MaxChunk)});
        }
        m_cv.notify_one();
    }

private:
    struct Job {
        std::shared_ptr<ReadAheadToken> token;
        std::uint32_t handle = 0;
        std::uint64_t offset = 0;
        std::uint64_t length = 0;
    };

    PkgReadAhead() {
        m_worker = std::thread([this] { Run(); });
    }

    static bool Enabled() {
        static const bool enabled = [] {
            const char* value = std::getenv("ANYPS5_PKG_PREFETCH");
            return value == nullptr || value[0] == '\0' || value[0] != '0';
        }();
        return enabled;
    }

    void Run() noexcept {
        std::vector<unsigned char> scratch;
        for (;;) {
            Job job;
            {
                std::unique_lock lock(m_mutex);
                m_cv.wait(lock, [this] { return m_stop || !m_jobs.empty(); });
                if (m_stop) return;
                job = std::move(m_jobs.front());
                m_jobs.pop_front();
            }
            if (job.token && !job.token->cancelled.load(std::memory_order_acquire)) {
                try {
                    scratch.resize(static_cast<std::size_t>(job.length));
                    // A short or failed speculative read is harmless: the guest
                    // read still owns the authoritative path.
                    (void)AppArchiveRead_nid_no_patch(job.handle, job.offset, scratch.data(), job.length);
                } catch (...) {
                }
            }
            if (job.token) job.token->finished.store(true, std::memory_order_release);
        }
    }

    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<Job> m_jobs;
    bool m_stop = false;
    std::thread m_worker;
};

struct DescriptorFile {
    AppArchiveNode node;
    std::uint64_t position = 0;
    std::shared_ptr<ReadAheadToken> prefetch;
    std::mutex mutex;

    ~DescriptorFile() {
        if (prefetch) prefetch->cancelled.store(true, std::memory_order_release);
    }
};

std::mutex g_descriptorMutex;
std::map<int, std::shared_ptr<DescriptorFile>> g_descriptors;
std::map<int, AppArchiveNode> g_materializedDescriptors;

std::shared_ptr<DescriptorFile> Attached(int descriptor) {
    std::lock_guard lock(g_descriptorMutex);
    const auto found = g_descriptors.find(descriptor);
    return found == g_descriptors.end() ? nullptr : found->second;
}

ZArchiveReader& Reader(std::uint32_t handle) {
    auto& archive = Opened();
    if (!archive.reader) throw std::logic_error("app0.zar handle " + std::to_string(handle) + " used without an archive");
    return *archive.reader;
}

}

extern "C" {

bool AppArchiveLookup_nid_no_patch(const std::filesystem::path& hostPath, AppArchiveNode* node) {
    if (node == nullptr) throw std::invalid_argument("AppArchiveLookup: null node");
    auto& archive = Opened();
    std::string relative;
    if (!ArchiveRelative(archive, hostPath, relative)) return false;
    if (archive.pkg) {
        std::uint32_t handle = 0;
        int directory = 0;
        std::uint64_t size = 0;
        if (!archive.pkg_api.lookup(relative.empty() ? "" : relative.c_str(), &handle, &directory, &size)) return false;
        node->Handle = handle;
        node->Directory = directory != 0;
        node->Size = node->Directory ? 0 : size;
        return true;
    }
    if (!archive.reader) return false;
    const auto handle = archive.reader->LookUp(relative);
    if (handle == ZARCHIVE_INVALID_NODE) return false;
    node->Handle = handle;
    node->Directory = archive.reader->IsDirectory(handle);
    node->Size = node->Directory ? 0 : archive.reader->GetFileSize(handle);
    return true;
}

std::uint64_t AppArchiveRead_nid_no_patch(std::uint32_t handle, std::uint64_t offset, void* buffer, std::uint64_t length) {
    auto& archive = Opened();
    if (archive.pkg) {
        if (buffer == nullptr) throw std::invalid_argument("AppArchiveRead: null buffer");
        return archive.pkg_api.read(handle, offset, buffer, length);
    }
    auto& reader = Reader(handle);
    if (!reader.IsFile(handle)) throw std::invalid_argument("AppArchiveRead: handle " + std::to_string(handle) + " is not a file");
    const auto size = reader.GetFileSize(handle);
    if (length == 0 || offset >= size) return 0;
    if (buffer == nullptr) throw std::invalid_argument("AppArchiveRead: null buffer");
    const auto expected = std::min(length, size - offset);
    const auto read = reader.ReadFromFile(handle, offset, length, buffer);
    if (read != expected) throw std::runtime_error("app0.zar is damaged: a compressed block of handle " + std::to_string(handle) + " cannot be read");
    return read;
}

namespace {
struct PkgListContext {
    std::vector<AppArchiveDirectoryEntry>* entries;
};
void PkgListCallback(void* user, const char* name, int is_dir, std::uint32_t child, std::uint64_t size) {
    auto* context = static_cast<PkgListContext*>(user);
    context->entries->push_back({std::string(name), is_dir != 0, child, size});
}
}

std::vector<AppArchiveDirectoryEntry> AppArchiveList_nid_no_patch(std::uint32_t handle) {
    auto& archive = Opened();
    if (archive.pkg) {
        std::vector<AppArchiveDirectoryEntry> entries;
        PkgListContext context{&entries};
        if (!archive.pkg_api.list(handle, PkgListCallback, &context))
            throw std::invalid_argument("AppArchiveList: handle " + std::to_string(handle) + " is not a directory");
        return entries;
    }
    auto& reader = Reader(handle);
    if (!reader.IsDirectory(handle)) throw std::invalid_argument("AppArchiveList: handle " + std::to_string(handle) + " is not a directory");
    std::vector<AppArchiveDirectoryEntry> entries;
    const auto count = reader.GetDirEntryCount(handle);
    entries.reserve(count);
    for (std::uint32_t index = 0; index < count; ++index) {
        ZArchiveReader::DirEntry entry{};
        if (!reader.GetDirEntry(handle, index, entry)) throw std::runtime_error("app0.zar is damaged: directory entry " + std::to_string(index) + " cannot be read");
        entries.push_back({std::string(entry.name), entry.isDirectory, 0, entry.size});
    }
    return entries;
}

std::vector<AppArchiveDirectoryEntry> AppArchiveListDirectory_nid_no_patch(const std::filesystem::path& hostPath) {
    AppArchiveNode directory{};
    if (!AppArchiveLookup_nid_no_patch(hostPath, &directory) || !directory.Directory)
        throw std::invalid_argument("AppArchiveListDirectory: path is not an app0.zar directory");
    auto entries = AppArchiveList_nid_no_patch(directory.Handle);
    for (auto& entry : entries) {
        AppArchiveNode node{};
        std::u8string name;
        name.reserve(entry.Name.size());
        for (const unsigned char value : entry.Name) name.push_back(static_cast<char8_t>(value));
        if (!AppArchiveLookup_nid_no_patch(hostPath / std::filesystem::path(name), &node))
            throw std::runtime_error("app0.zar is damaged: directory child " + entry.Name + " cannot be looked up");
        entry.Handle = node.Handle;
        entry.Size = node.Size;
    }
    return entries;
}

std::vector<AppArchiveDirectoryEntry> AppArchiveListUnshadowedDirectory_nid_no_patch(const std::filesystem::path& hostPath, const std::vector<std::string>& hostNames) {
    auto entries = AppArchiveListDirectory_nid_no_patch(hostPath);
    entries.erase(std::remove_if(entries.begin(), entries.end(), [&hostNames](const AppArchiveDirectoryEntry& entry) {
        return std::any_of(hostNames.begin(), hostNames.end(), [&entry](const std::string& name) {
            return SameComponent(name, entry.Name);
        });
    }), entries.end());
    return entries;
}

bool AppArchiveNameMatches_nid_no_patch(const std::string& left, const std::string& right) {
    return SameComponent(left, right);
}

void AppArchiveReady_nid_no_patch() {
    (void)Opened();
}

void AppArchiveRefuseOnly_nid_no_patch(const std::filesystem::path& hostPath, const char* guestPath, const char* operation) {
    if (!AppArchiveOnly_nid_no_patch(hostPath)) return;
    NotImplemented_nid_no_patch((std::string(operation) + " " + guestPath + " in app0.zar").c_str());
}

void AppArchiveRefuseMergedListing_nid_no_patch(const std::filesystem::path& hostPath, const char* guestPath) {
    if (AppArchiveHasDirectory_nid_no_patch(hostPath)) NotImplemented_nid_no_patch((std::string("listing ") + guestPath + " merged with app0.zar").c_str());
}

void AppArchiveRefuseDescriptor_nid_no_patch(int descriptor, const char* operation) {
    if (AppArchiveDescriptor_nid_no_patch(descriptor, nullptr, nullptr)) NotImplemented_nid_no_patch((std::string(operation) + " of a file read from app0.zar").c_str());
}

std::filesystem::path AppArchivePath_nid_no_patch() {
    return Opened().path;
}

bool AppArchiveOnly_nid_no_patch(const std::filesystem::path& hostPath) {
    auto& archive = Opened();
    if (!archive.reader && !archive.pkg) return false;
    std::error_code error;
    const auto status = std::filesystem::symlink_status(hostPath, error);
    if (std::filesystem::exists(status) || (error && error != std::errc::no_such_file_or_directory)) return false;
    AppArchiveNode node{};
    return AppArchiveLookup_nid_no_patch(hostPath, &node);
}

bool AppArchiveHasDirectory_nid_no_patch(const std::filesystem::path& hostPath) {
    AppArchiveNode node{};
    return AppArchiveLookup_nid_no_patch(hostPath, &node) && node.Directory;
}

void AppArchiveAttach_nid_no_patch(int descriptor, const AppArchiveNode& node) {
    if (node.Directory) throw std::invalid_argument("AppArchiveAttach: descriptor " + std::to_string(descriptor) + " cannot hold an app0.zar directory");
    auto file = std::make_shared<DescriptorFile>();
    file->node = node;
    std::lock_guard lock(g_descriptorMutex);
    g_descriptors[descriptor] = std::move(file);
    g_materializedDescriptors.erase(descriptor);
}

void AppArchiveAttachMaterialized_nid_no_patch(int descriptor, const AppArchiveNode& node) {
    if (node.Directory) throw std::invalid_argument("AppArchiveAttachMaterialized: descriptor " + std::to_string(descriptor) + " cannot hold an app0.zar directory");
    std::lock_guard lock(g_descriptorMutex);
    g_descriptors.erase(descriptor);
    g_materializedDescriptors[descriptor] = node;
}

bool AppArchiveMaterializedDescriptor_nid_no_patch(int descriptor, AppArchiveNode* node) {
    std::lock_guard lock(g_descriptorMutex);
    const auto found = g_materializedDescriptors.find(descriptor);
    if (found == g_materializedDescriptors.end()) return false;
    if (node != nullptr) *node = found->second;
    return true;
}

void AppArchiveShare_nid_no_patch(int from, int to) {
    std::lock_guard lock(g_descriptorMutex);
    const auto found = g_descriptors.find(from);
    if (found == g_descriptors.end()) g_descriptors.erase(to);
    else g_descriptors[to] = found->second;
    const auto materialized = g_materializedDescriptors.find(from);
    if (materialized == g_materializedDescriptors.end()) g_materializedDescriptors.erase(to);
    else g_materializedDescriptors[to] = materialized->second;
}

void AppArchiveDetach_nid_no_patch(int descriptor) {
    std::lock_guard lock(g_descriptorMutex);
    g_descriptors.erase(descriptor);
    g_materializedDescriptors.erase(descriptor);
}

bool AppArchiveDescriptor_nid_no_patch(int descriptor, AppArchiveNode* node, std::uint64_t* position) {
    const auto file = Attached(descriptor);
    if (!file) return false;
    std::lock_guard lock(file->mutex);
    if (node != nullptr) *node = file->node;
    if (position != nullptr) *position = file->position;
    return true;
}

bool AppArchiveMappingDescriptor_nid_no_patch(int descriptor, std::uint64_t offset, std::uint64_t length, int* backing) {
    const auto file = Attached(descriptor);
    if (!file) return false;
    if (backing == nullptr) throw std::invalid_argument("AppArchiveMappingDescriptor: null output");
    std::lock_guard lock(file->mutex);
    *backing = AppArchiveMaterialize_nid_no_patch(file->node, offset, length);
    return true;
}

bool AppArchiveDescriptorRead_nid_no_patch(int descriptor, const AppArchiveBuffer* buffers, int count, const std::int64_t* offset, std::uint64_t* read) {
    const auto file = Attached(descriptor);
    if (!file) return false;
    if (read == nullptr || count < 0 || (buffers == nullptr && count != 0)) throw std::invalid_argument("AppArchiveDescriptorRead: invalid arguments for descriptor " + std::to_string(descriptor));
    if (offset != nullptr && *offset < 0) throw std::invalid_argument("AppArchiveDescriptorRead: negative offset for descriptor " + std::to_string(descriptor));
    std::lock_guard lock(file->mutex);
    const bool pkg_backend = Opened().pkg;
    auto cursor = offset != nullptr ? static_cast<std::uint64_t>(*offset) : file->position;
    if (offset != nullptr) {
        // A positioned read is usually a seek. Cancel speculative work that no
        // longer describes where the stream is going.
        if (file->prefetch) file->prefetch->cancelled.store(true, std::memory_order_release);
        file->prefetch.reset();
    } else if (file->prefetch && file->prefetch->finished.load(std::memory_order_acquire)) {
        file->prefetch.reset();
    }
    std::uint64_t total = 0;
    // One bounded staging buffer replaces sixteen 4 KiB round trips per 64 KiB
    // and keeps the FILE payload from being copied into a short-lived stack
    // buffer for every guest page.
    constexpr std::size_t StagingBytes = 64 * 1024;
    constexpr std::size_t GuestPage = 4096;
    thread_local std::array<unsigned char, StagingBytes> storage {};
    const auto finish = [&] {
        if (offset == nullptr) {
            file->position = cursor;
            if (file->prefetch && file->prefetch->finished.load(std::memory_order_acquire)) {
                file->prefetch.reset();
            }
            if (pkg_backend && cursor < file->node.Size && !file->prefetch) {
                auto token = std::make_shared<ReadAheadToken>();
                file->prefetch = token;
                PkgReadAhead::Get().Schedule(token, file->node.Handle, cursor, file->node.Size - cursor);
            }
        }
        *read = total;
        return true;
    };
    for (int i = 0; i < count; ++i) {
        std::size_t done = 0;
        const auto base = reinterpret_cast<std::uintptr_t>(buffers[i].Base);
        while (done < buffers[i].Length && cursor < file->node.Size) {
            if (done > UINTPTR_MAX - base) {
                if (total != 0) return finish();
                throw std::system_error(EFAULT, std::generic_category(), "read app0.zar: destination overflow");
            }
            const auto address = base + done;
            const auto amount = static_cast<std::size_t>(std::min<std::uint64_t>(
                std::min<std::uint64_t>(buffers[i].Length - done, StagingBytes), file->node.Size - cursor));
            const auto copied = AppArchiveRead_nid_no_patch(file->node.Handle, cursor, storage.data(), amount);
            if (copied != amount) throw std::runtime_error("read app0.zar: inconsistent entry size");
            // Redo the copy one guest page at a time only when the fast bulk
            // copy is rejected; that preserves the old short-read behaviour at
            // the first unwritable page without paying a syscall per page in
            // the common case.
            if (!GuestCopyOut_nid_no_patch(reinterpret_cast<void*>(address), storage.data(),
                                           static_cast<std::size_t>(copied))) {
                std::size_t written = 0;
                while (written < copied) {
                    const auto at = address + written;
                    const auto chunk = std::min<std::size_t>(copied - written,
                                                             GuestPage - (at & (GuestPage - 1)));
                    if (!GuestCopyOut_nid_no_patch(reinterpret_cast<void*>(at), storage.data() + written, chunk)) {
                        cursor += written;
                        total += written;
                        if (total != 0) return finish();
                        throw std::system_error(EFAULT, std::generic_category(),
                                                "read app0.zar: unwritable destination");
                    }
                    written += chunk;
                }
            }
            cursor += copied;
            total += copied;
            done += static_cast<std::size_t>(copied);
        }
        if (done != buffers[i].Length) break;
    }
    return finish();
}

bool AppArchiveDescriptorSeek_nid_no_patch(int descriptor, std::int64_t offset, int whence, std::int64_t* position) {
    const auto file = Attached(descriptor);
    if (!file) return false;
    if (position == nullptr) throw std::invalid_argument("AppArchiveDescriptorSeek: null position");
    std::lock_guard lock(file->mutex);
    if (file->prefetch) {
        file->prefetch->cancelled.store(true, std::memory_order_release);
        file->prefetch.reset();
    }
    constexpr auto limit = std::numeric_limits<std::int64_t>::max();
    std::int64_t base = 0;
    if (whence == 1) base = static_cast<std::int64_t>(file->position);
    else if (whence == 2) base = static_cast<std::int64_t>(file->node.Size);
    else if (whence != 0) throw std::invalid_argument("AppArchiveDescriptorSeek: invalid whence " + std::to_string(whence));
    if ((offset > 0 && base > limit - offset) || base + offset < 0) {
        *position = -1;
        return true;
    }
    file->position = static_cast<std::uint64_t>(base + offset);
    *position = base + offset;
    return true;
}

}
