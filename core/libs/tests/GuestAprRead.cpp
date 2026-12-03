#include "prx/libkernel/include/Api.hpp"
#include "prx/libc/include/Api.hpp"
#include "prx/libc/include/General.hpp"
#include "prx/libc/include/GuestArena.hpp"
#include "prx/libc/include/Shutdown.hpp"
#include "prx/libc/include/general/VabiMacros.hpp"
#include "prx/libkernel/Apr/include/AprCommandBuffer.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <thread>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif

namespace {

constexpr std::size_t FileBytes = (16u << 20u) + 257u;
constexpr std::size_t MappingBytes = 17u << 20u;
constexpr const char* FilePath = "apr_read_generated.bin";

void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

std::uint8_t FileByte(std::uint64_t offset) {
    return static_cast<std::uint8_t>((offset * 37u) ^ (offset >> 8u) ^ (offset >> 16u));
}

class Fixture {
public:
    Fixture() {
        std::ofstream stream(FilePath, std::ios::binary | std::ios::trunc);
        std::array<char, 65536> chunk;
        for (std::size_t offset = 0; offset < FileBytes; offset += chunk.size()) {
            const auto bytes = std::min(chunk.size(), FileBytes - offset);
            for (std::size_t index = 0; index < bytes; ++index) chunk[index] = static_cast<char>(FileByte(offset + index));
            stream.write(chunk.data(), static_cast<std::streamsize>(bytes));
        }
        stream.close();
        Require(!stream.fail(), "cannot create the synthetic APR file");
        const char* path = FilePath;
        std::uint32_t failed = 0;
        Require(sceKernelAprResolveFilepathsToIds(&path, 1, &id, &failed) == 0 && failed == 0, "cannot resolve the synthetic APR file");
    }

    ~Fixture() {
        std::error_code ignored;
        std::filesystem::remove(FilePath, ignored);
    }

    void Read(void* destination, std::uint64_t bytes, std::uint64_t offset) const { ReadFile(id, destination, bytes, offset); }

    int ReadStatus(void* destination, std::uint64_t bytes, std::uint64_t offset) const { return ReadStatus(id, destination, bytes, offset); }

    std::uint32_t Id() const { return id; }

    static void ReadFile(std::uint32_t fileId, void* destination, std::uint64_t bytes, std::uint64_t offset) {
        const int status = ReadStatus(fileId, destination, bytes, offset);
        if (status != 0) throw std::runtime_error("APR read failed with " + std::to_string(static_cast<unsigned>(status)));
    }

    static int ReadStatus(std::uint32_t fileId, void* destination, std::uint64_t bytes, std::uint64_t offset) {
        const Apr::ReadFileCommand command{{Apr::Opcode::ReadFile, sizeof(Apr::ReadFileCommand)}, fileId, 0,
            reinterpret_cast<std::uint64_t>(destination), bytes, offset};
        alignas(8) std::array<std::uint8_t, sizeof(command)> memory{};
        std::memcpy(memory.data(), &command, sizeof(command));
        Apr::CommandBufferObject buffer{Apr::BufferType::Generic, 0, sizeof(memory), 1, sizeof(memory), memory.data()};
        std::uint32_t result = 0xFFFFFFFFu;
        std::uint32_t id = 0;
        Require(sceKernelAprSubmitCommandBufferAndGetResult(&buffer, 0, &result, &id) == 0 && id != 0, "APR read submission failed");
        const int waited = sceKernelAprWaitCommandBuffer(id);
        Require(result == 0 && sceKernelAprWaitCommandBuffer(id) == waited, "APR reported different results for one read");
        return waited;
    }

private:
    std::uint32_t id = 0;
};

class DirectBuffer {
public:
    DirectBuffer() {
        Require(sceKernelAllocateDirectMemory(0, 13824ll << 20, MappingBytes, 0x4000, 0, &physical) == 0, "cannot allocate direct memory");
        if (sceKernelMapDirectMemory(&pointer, MappingBytes, 0x33, 0, physical, 0x4000) != 0) {
            sceKernelReleaseDirectMemory(physical, MappingBytes);

            throw std::runtime_error("cannot map direct memory");
        }
    }

    ~DirectBuffer() {
        sceKernelMunmap(reinterpret_cast<std::uint64_t>(pointer), MappingBytes);
        sceKernelReleaseDirectMemory(physical, MappingBytes);

    }

    std::uint8_t* Data() const { return static_cast<std::uint8_t*>(pointer); }

private:
    void* pointer = nullptr;
    std::int64_t physical = 0;
};

void CheckRead(const Fixture& fixture, std::uint8_t* data, std::size_t bytes, std::uint64_t offset) {
    data[-1] = 0xA5;
    data[bytes] = 0x5A;
    fixture.Read(data, bytes, offset);
    Require(data[-1] == 0xA5 && data[bytes] == 0x5A, "APR wrote outside the requested range");
    for (std::size_t index = 0; index < bytes; ++index) {
        const auto expected = offset + index < FileBytes ? FileByte(offset + index) : std::uint8_t{0};
        Require(data[index] == expected, "APR returned incorrect bytes or did not zero-fill EOF");
    }
}

void WriteBytes(const std::filesystem::path& path, std::size_t bytes) {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream << std::string(bytes, 'x');
    stream.close();
    Require(!stream.fail(), "cannot create an APR resolve file");
}

void CheckResolved(std::uint32_t id, std::uint64_t bytes) {
    FileStat stat{};
    Require(sceKernelAprGetFileStat(id, &stat) == 0 && stat.st_size == static_cast<std::int64_t>(bytes), "APR could not stat a resolved file");
    std::vector<char> data(bytes + 1, 0);
    const Apr::ReadFileCommand command{{Apr::Opcode::ReadFile, sizeof(Apr::ReadFileCommand)}, id, 0, reinterpret_cast<std::uint64_t>(data.data()), bytes, 0};
    alignas(8) std::array<std::uint8_t, sizeof(command)> memory{};
    std::memcpy(memory.data(), &command, sizeof(command));
    Apr::CommandBufferObject buffer{Apr::BufferType::Generic, 0, sizeof(memory), 1, sizeof(memory), memory.data()};
    std::uint32_t submitId = 0;
    Require(sceKernelAprSubmitCommandBufferAndGetId(&buffer, 0, &submitId) == 0 && submitId != 0, "APR could not read a resolved file");
    Require(sceKernelAprWaitCommandBuffer(submitId) == 0, "APR wait failed for a resolved file");
    Require(std::string(data.data(), bytes) == std::string(bytes, 'x'), "APR read wrong bytes from a resolved file");
}

void TestResolve() {
    const std::filesystem::path directory = "apr_resolve";
    std::error_code ignored;
    std::filesystem::remove_all(directory, ignored);
    std::filesystem::create_directories(directory / "sub");
    WriteBytes(directory / "a.bin", 3);
    WriteBytes(directory / "B.bin", 5);
    WriteBytes(directory / "sub" / "c.bin", 7);
    std::array<const char*, 3> paths{"/apr_resolve/a.bin", "/apr_resolve/b.BIN", "/apr_resolve/sub/c.bin"};
    std::array<std::uint32_t, 3> ids{};
    std::array<std::uint64_t, 3> sizes{};
    std::uint32_t failed = 0;
    std::uint32_t again = 0;
    std::uint64_t size = 0;
    Require(sceKernelAprResolveFilepathsToIdsAndFileSizes(paths.data(), 3, ids.data(), sizes.data(), &failed) == 0, "APR did not resolve absolute paths");
    Require(sizes == std::array<std::uint64_t, 3>{3, 5, 7}, "APR resolved wrong file sizes");
    Require(ids[0] != ids[1] && ids[1] != ids[2] && ids[0] != ids[2], "APR gave two files the same id");
    for (std::size_t index = 0; index < ids.size(); ++index) CheckResolved(ids[index], sizes[index]);
    const std::string longName = "/apr_resolve/" + std::string(256, 'n');
    const char* tooLong = longName.c_str();
    failed = 7;
    Require(sceKernelAprResolveFilepathsToIdsAndFileSizes(&tooLong, 1, &again, &size, &failed) == -1 && failed == 0 && size == 0, "APR resolved a name longer than the guest limit");
    Require(sceKernelAprResolveFilepathsToIdsAndFileSizes(paths.data(), 1, &again, &size, &failed) == 0 && again == ids[0] && size == 3, "APR resolved a path again to another id");
    WriteBytes(directory / "d.bin", 11);
    const char* created = "/apr_resolve/d.bin";
    Require(sceKernelAprResolveFilepathsToIdsAndFileSizes(&created, 1, &again, &size, &failed) == 0 && size == 11, "APR did not resolve a file created after its directory was listed");
    std::array<const char*, 2> missing{"/apr_resolve/a.bin", "/apr_resolve/none.bin"};
    std::array<std::uint32_t, 2> missingIds{};
    std::array<std::uint64_t, 2> missingSizes{};
    failed = 0;
    Require(sceKernelAprResolveFilepathsToIdsAndFileSizes(missing.data(), 2, missingIds.data(), missingSizes.data(), &failed) == -1 && failed == 1 && missingSizes[1] == 0, "APR resolved a missing file");
    std::filesystem::create_directories(directory / "case");
    WriteBytes(directory / "case" / "E.bin", 13);
    WriteBytes(directory / "case" / "e.bin", 17);
    if (std::distance(std::filesystem::directory_iterator(directory / "case"), std::filesystem::directory_iterator()) == 2) {
        std::array<const char*, 2> cased{"/apr_resolve/case/E.bin", "/apr_resolve/case/e.bin"};
        std::array<std::uint32_t, 2> casedIds{};
        std::array<std::uint64_t, 2> casedSizes{};
        Require(sceKernelAprResolveFilepathsToIdsAndFileSizes(cased.data(), 2, casedIds.data(), casedSizes.data(), &failed) == 0 && casedSizes == std::array<std::uint64_t, 2>{13, 17}, "APR mixed up two names that differ only in case");
        CheckResolved(casedIds[0], 13);
        CheckResolved(casedIds[1], 17);
    }
    std::filesystem::create_directories(directory / "first");
    std::filesystem::create_directories(directory / "second");
    WriteBytes(directory / "first" / "x.bin", 3);
    WriteBytes(directory / "second" / "x.bin", 9);
    const char* aliased = "/apr_alias/x.bin";
    AddPathAlias_nid_no_patch("/apr_alias", std::filesystem::absolute(directory / "first").string().c_str());
    std::uint32_t firstId = 0;
    Require(sceKernelAprResolveFilepathsToIdsAndFileSizes(&aliased, 1, &firstId, &size, &failed) == 0 && size == 3, "APR did not resolve a file under an alias");
    RemovePathAlias_nid_no_patch("/apr_alias");
    AddPathAlias_nid_no_patch("/apr_alias", std::filesystem::absolute(directory / "second").string().c_str());
    std::uint32_t secondId = 0;
    Require(sceKernelAprResolveFilepathsToIdsAndFileSizes(&aliased, 1, &secondId, &size, &failed) == 0 && size == 9 && secondId != firstId, "APR kept resolving an alias to its previous directory");
    RemovePathAlias_nid_no_patch("/apr_alias");
    std::filesystem::remove_all(directory, ignored);
}

void TestRead(const Fixture& fixture, std::uint8_t* data) {
    CheckRead(fixture, data + 17, (16u << 20u) + 13u, 7);
    for (const auto bytes : {std::size_t{0}, std::size_t{1}, std::size_t{65535}, std::size_t{65536}, std::size_t{65537}}) {
        CheckRead(fixture, data + 17, bytes, 31);
    }
}

void TestEof(const Fixture& fixture) {
    std::vector<std::uint8_t> storage(131200, 0xCC);
    auto* data = storage.data() + 17;
    CheckRead(fixture, data, 131073, FileBytes - 65537);
    CheckRead(fixture, data, 65537, FileBytes);
    CheckRead(fixture, data, 65537, FileBytes + 19);
}

#ifdef _WIN32
void TestLongEof() {
    constexpr std::size_t payloadBytes = 100;
    std::vector<std::filesystem::path> directories{std::filesystem::current_path() / "apr_long"};
    while (directories.back().native().size() < MAX_PATH + 16) directories.push_back(directories.back() / std::wstring(40, L'a'));
    const auto extended = [](const std::filesystem::path& path) { return L"\\\\?\\" + path.wstring(); };
    for (const auto& directory : directories) Require(CreateDirectoryW(extended(directory).c_str(), nullptr) != 0, "cannot create the long directory");
    const auto file = directories.back() / L"payload.bin";
    const HANDLE handle = CreateFileW(extended(file).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    Require(handle != INVALID_HANDLE_VALUE, "cannot create the long path file");
    std::array<std::uint8_t, payloadBytes> payload{};
    for (std::size_t index = 0; index < payload.size(); ++index) payload[index] = FileByte(index);
    DWORD written = 0;
    const bool wrote = WriteFile(handle, payload.data(), static_cast<DWORD>(payload.size()), &written, nullptr) != 0 && written == payload.size();
    CloseHandle(handle);
    std::array<std::uint8_t, 2 * payloadBytes + 2> storage{};
    storage.fill(0xCC);
    const auto text = file.string();
    const char* path = text.c_str();
    std::uint32_t id = 0;
    std::uint32_t failed = 0;
    const bool resolved = sceKernelAprResolveFilepathsToIds(&path, 1, &id, &failed) == 0 && failed == 0;
    std::string error;
    try {
        if (resolved) Fixture::ReadFile(id, storage.data() + 1, 2 * payloadBytes, 0);
    } catch (const std::exception& caught) {
        error = caught.what();
    }
    DeleteFileW(extended(file).c_str());
    for (auto it = directories.rbegin(); it != directories.rend(); ++it) RemoveDirectoryW(extended(*it).c_str());
    Require(wrote, "cannot write the long path file");
    Require(resolved, "cannot resolve the long path APR file");
    Require(error.empty(), "APR read of the long path file failed");
    Require(storage.front() == 0xCC && storage.back() == 0xCC, "APR wrote outside the requested range");
    for (std::size_t index = 0; index < 2 * payloadBytes; ++index) {
        const auto expected = index < payloadBytes ? FileByte(index) : std::uint8_t{0};
        Require(storage[index + 1] == expected, "APR returned incorrect bytes or did not zero-fill the end of a long path file");
    }
}
#endif

void TestErrors(const Fixture& fixture) {
    constexpr int Enoent = static_cast<int>(0x80020002);
    constexpr int Eio = static_cast<int>(0x80020005);
    constexpr int Efault = static_cast<int>(0x8002000E);
    std::array<std::uint8_t, 8> data;
    data.fill(0xA5);
    Require(fixture.ReadStatus(data.data(), data.size(), std::uint64_t{1} << 63u) == Eio, "APR did not fail an unseekable offset with EIO");
    for (const auto byte : data) Require(byte == 0xA5, "failed APR read modified the destination");
    Require(Fixture::ReadStatus(0xFFFFFFFFu, data.data(), data.size(), 0) == Enoent, "APR did not fail an invalid file id with ENOENT");
    Require(fixture.ReadStatus(data.data(), data.size(), 0) == 0 && data[0] == FileByte(0), "a failed APR read broke the next one");
    {
        std::array<std::uint8_t, 8> second;
        second.fill(0xA5);
        const Apr::ReadFileCommand failing{{Apr::Opcode::ReadFile, sizeof(Apr::ReadFileCommand)}, 0xFFFFFFFFu, 0, reinterpret_cast<std::uint64_t>(data.data()), data.size(), 0};
        const Apr::ReadFileCommand working{{Apr::Opcode::ReadFile, sizeof(Apr::ReadFileCommand)}, fixture.Id(), 0, reinterpret_cast<std::uint64_t>(second.data()), second.size(), 0};
        alignas(8) std::array<std::uint8_t, sizeof(failing) + sizeof(working)> memory{};
        std::memcpy(memory.data(), &failing, sizeof(failing));
        std::memcpy(memory.data() + sizeof(failing), &working, sizeof(working));
        Apr::CommandBufferObject buffer{Apr::BufferType::Generic, 0, sizeof(memory), 1, sizeof(memory), memory.data()};
        std::uint32_t result = 0;
        std::uint32_t id = 0;
        Require(sceKernelAprSubmitCommandBufferAndGetResult(&buffer, 0, &result, &id) == 0, "APR rejected a buffer with a failing read");
        Require(result == 0 && sceKernelAprWaitCommandBuffer(id) == Enoent, "APR did not report the failing read of a buffer");
        for (std::size_t index = 0; index < second.size(); ++index) Require(second[index] == FileByte(index), "APR stopped a buffer at its failing read");
        Require(sceKernelAprWaitCommandBuffer(id + 1000) == 0, "APR reported a failure for a submission that never happened");
    }
#ifdef _WIN32
    {
        const DirectBuffer storage;
        storage.Data()[17] = 0xA5;
        Require(sceKernelMprotect(storage.Data(), MappingBytes, 0x11) == 0, "cannot protect the direct read buffer");
        Require(fixture.ReadStatus(storage.Data() + 17, 65537, 0) == Efault && storage.Data()[17] == 0xA5, "APR did not reject a read-only guest destination");
    }
#endif
    Require(std::filesystem::remove(FilePath), "cannot remove the synthetic APR file");
    data.fill(0xA5);
    Require(fixture.ReadStatus(data.data(), data.size(), 0) == Enoent, "APR did not fail a missing file with ENOENT");
    for (const auto byte : data) Require(byte == 0xA5, "missing-file APR read modified the destination");
}

void TestStreams(const Fixture& fixture) {
    constexpr int StreamCount = 600;
    std::vector<FileStream*> streams;
    for (int index = 0; index < StreamCount; ++index) {
        FileStream* stream = fopen_nid_postfix(("apr_stream_" + std::to_string(index) + ".tmp").c_str(), "w");
        if (stream == nullptr) break;
        streams.push_back(stream);
    }
    const bool held = streams.size() == StreamCount;
    std::vector<std::uint8_t> storage(131200, 0xCC);
    std::string error;
    try {
        CheckRead(fixture, storage.data() + 17, 65537, 0);
    } catch (const std::runtime_error& failure) {
        error = failure.what();
    }
    for (FileStream* stream : streams) fclose_nid_postfix(stream);
    for (int index = 0; index < StreamCount; ++index) std::filesystem::remove("apr_stream_" + std::to_string(index) + ".tmp");
    Require(error.empty(), ("APR read failed while " + std::to_string(streams.size()) + " guest streams were open: " + error).c_str());
    Require(held, "cannot hold 600 guest fopen streams");
}

void TestQueries() {
    constexpr int GuestEinval = 22;
    constexpr int GuestEnoent = 2;
    constexpr int GuestEfault = 14;
    constexpr int GuestEnotsup = 45;
    const char* names[] = {"generated.bin", "missing.bin"};
    std::array<std::uint32_t, 2> ids{0, 0};
    std::array<std::uint64_t, 2> sizes{1, 1};
    std::uint32_t failed = 7;
    Require(sceKernelAprResolveFilepathsWithPrefixToIdsAndFileSizes("apr_read_", names, 1, ids.data(), sizes.data(), &failed) == 0, "APR did not resolve a prefixed path");
    Require(failed == 7 && sizes[0] == FileBytes, "APR did not report the prefixed file's size");
    const auto id = ids[0];
    ids = {0, 0};
    sizes = {1, 1};
    Require(sceKernelAprResolveFilepathsWithPrefixToIdsAndFileSizes("apr_read_", names, 2, ids.data(), sizes.data(), &failed) == -1 && *__error_nid_postfix() == GuestEnoent, "APR resolved a missing prefixed path");
    Require(failed == 1 && ids[0] == id && sizes[0] == FileBytes && ids[1] == 0xFFFFFFFFu && sizes[1] == 0, "APR did not mark only the missing prefixed path");
    Require(sceKernelAprResolveFilepathsWithPrefixToIdsAndFileSizes("apr_read_", names, 1, reinterpret_cast<std::uint32_t*>(0x10), sizes.data(), &failed) == -1 && *__error_nid_postfix() == GuestEfault, "APR accepted an unwritable prefixed id array");
    Require(sceKernelAprResolveFilepathsWithPrefixToIdsAndFileSizes("apr_read_", names, 1, ids.data(), reinterpret_cast<std::uint64_t*>(0x10), &failed) == -1 && *__error_nid_postfix() == GuestEfault, "APR accepted an unwritable prefixed size array");
    Require(sceKernelAprResolveFilepathsWithPrefixToIdsAndFileSizes("apr_read_", names, 2, ids.data(), sizes.data(), reinterpret_cast<std::uint32_t*>(0x10)) == -1 && *__error_nid_postfix() == GuestEfault, "APR accepted an unwritable prefixed error index");
    const char* paths[] = {"apr_read_generated.bin", "apr_read_missing.bin"};
    ids = {0, 0};
    sizes = {1, 1};
    failed = 7;
    Require(sceKernelAprResolveFilepathsToIdsAndFileSizes(paths, 2, ids.data(), sizes.data(), &failed) == -1 && *__error_nid_postfix() == GuestEnoent, "APR resolved a missing path");
    Require(failed == 1 && ids[0] == id && sizes[0] == FileBytes && ids[1] == 0xFFFFFFFFu && sizes[1] == 0, "APR did not mark only the missing path");
    Require(sceKernelAprResolveFilepathsToIdsAndFileSizes(paths, 1, reinterpret_cast<std::uint32_t*>(0x10), sizes.data(), &failed) == -1 && *__error_nid_postfix() == GuestEfault, "APR accepted an unwritable id array");
    Require(sceKernelAprResolveFilepathsToIdsAndFileSizes(paths, 1, ids.data(), reinterpret_cast<std::uint64_t*>(0x10), &failed) == -1 && *__error_nid_postfix() == GuestEfault, "APR accepted an unwritable size array");
    Require(sceKernelAprResolveFilepathsToIdsAndFileSizes(paths, 2, ids.data(), sizes.data(), reinterpret_cast<std::uint32_t*>(0x10)) == -1 && *__error_nid_postfix() == GuestEfault, "APR accepted an unwritable error index");
    std::uint64_t size = 0;
    Require(sceKernelAprGetFileSize(id, nullptr) == -1 && *__error_nid_postfix() == GuestEinval, "APR accepted a null file size");
    Require(sceKernelAprGetFileSize(id, &size) == 0 && size == FileBytes, "APR reported a wrong file size");
    FileStat stat{};
    Require(sceKernelAprGetFileStat(id, nullptr) == -1 && *__error_nid_postfix() == GuestEinval, "APR accepted a null file stat");
    Require(sceKernelAprGetFileStat(id, &stat) == 0 && stat.st_size == static_cast<std::int64_t>(FileBytes), "APR reported a wrong file stat size");
    for (const std::uint32_t badId : {0xFFFFFFFFu, 0x7FFFFFFFu}) {
        *__error_nid_postfix() = 0;
        Require(sceKernelAprGetFileSize(badId, &size) == -1 && *__error_nid_postfix() == GuestEnotsup, "APR accepted an unknown file id for the size");
        *__error_nid_postfix() = 0;
        Require(sceKernelAprGetFileSize(badId, nullptr) == -1 && *__error_nid_postfix() == GuestEnotsup, "APR did not fail an unknown file id first for the size");
        *__error_nid_postfix() = 0;
        Require(sceKernelAprGetFileStat(badId, &stat) == -1 && *__error_nid_postfix() == GuestEnotsup, "APR accepted an unknown file id for the stat");
        *__error_nid_postfix() = 0;
        Require(sceKernelAprGetFileStat(badId, nullptr) == -1 && *__error_nid_postfix() == GuestEnotsup, "APR did not fail an unknown file id first for the stat");
    }
    for (const bool readable : {true, false}) {
#ifdef _WIN32
        void* page = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, readable ? PAGE_READONLY : PAGE_NOACCESS);
        Require(page != nullptr, "cannot map an unwritable APR destination");
#else
        void* page = mmap(nullptr, 4096, readable ? PROT_READ : PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        Require(page != MAP_FAILED, "cannot map an unwritable APR destination");
#endif
        *__error_nid_postfix() = 0;
        Require(sceKernelAprGetFileSize(id, static_cast<std::uint64_t*>(page)) == -1 && *__error_nid_postfix() == GuestEfault, "APR accepted an unwritable file size");
        *__error_nid_postfix() = 0;
        Require(sceKernelAprGetFileStat(id, static_cast<FileStat*>(page)) == -1 && *__error_nid_postfix() == GuestEfault, "APR accepted an unwritable file stat");
        if (readable) {
            const auto* bytes = static_cast<const std::uint8_t*>(page);
            Require(std::all_of(bytes, bytes + 4096, [](std::uint8_t byte) { return byte == 0; }), "APR wrote into an unwritable destination");
        }
#ifdef _WIN32
        VirtualFree(page, 0, MEM_RELEASE);
#else
        munmap(page, 4096);
#endif
    }
    std::vector<std::uint8_t> data(4096, 0xCC);
    const Apr::ReadFileCommand command{{Apr::Opcode::ReadFile, sizeof(Apr::ReadFileCommand)}, id, 0, reinterpret_cast<std::uint64_t>(data.data()), data.size(), 100};
    alignas(8) std::array<std::uint8_t, sizeof(command)> memory{};
    std::memcpy(memory.data(), &command, sizeof(command));
    Apr::CommandBufferObject buffer{Apr::BufferType::Generic, 0, sizeof(memory), 1, sizeof(memory), memory.data()};
    std::uint32_t result = 0xFFFFFFFFu;
    std::uint32_t first = 0;
    Require(sceKernelAprSubmitCommandBufferAndGetResult(&buffer, 0, nullptr, &first) == -1 && *__error_nid_postfix() == GuestEinval && first == 0, "APR accepted a null result");
    Require(sceKernelAprSubmitCommandBufferAndGetResult(nullptr, 0, &result, &first) == -1 && *__error_nid_postfix() == GuestEinval, "APR accepted a null command buffer");
    Require(sceKernelAprSubmitCommandBufferAndGetResult(&buffer, 0, &result, nullptr) == -1 && *__error_nid_postfix() == GuestEinval, "APR accepted a null submission id");
    Require(result == 0xFFFFFFFFu && first == 0, "a rejected APR submission wrote its result or id");
    *__error_nid_postfix() = 0;
    Require(sceKernelAprSubmitCommandBufferAndGetId(reinterpret_cast<const Apr::CommandBufferObject*>(0x10), 0, &first) == -1 && *__error_nid_postfix() == GuestEfault, "APR accepted an unreadable command buffer object");
    Apr::CommandBufferObject unreadable{Apr::BufferType::Generic, 0, sizeof(memory), 1, sizeof(memory), nullptr};
    *__error_nid_postfix() = 0;
    Require(sceKernelAprSubmitCommandBufferAndGetId(&unreadable, 0, &first) == -1 && *__error_nid_postfix() == GuestEfault, "APR accepted a command buffer with an unreadable base");
    const Apr::CommandBufferObject oversized{Apr::BufferType::Generic, 0, sizeof(memory) + 1, 1, sizeof(memory), memory.data()};
    *__error_nid_postfix() = 0;
    Require(sceKernelAprSubmitCommandBufferAndGetId(&oversized, 0, &first) == -1 && *__error_nid_postfix() == GuestEfault, "APR accepted a cursor past the command buffer capacity");
    Require(sceKernelAprSubmitCommandBuffer(&oversized, 0) == -1 && *__error_nid_postfix() == GuestEfault, "APR accepted a cursor past the command buffer capacity without an id");
    const Apr::CommandBufferObject zero{Apr::BufferType::Generic, 0, 1, 1, 0, memory.data()};
    *__error_nid_postfix() = 0;
    Require(sceKernelAprSubmitCommandBufferAndGetId(&zero, 0, &first) == -1 && *__error_nid_postfix() == GuestEfault, "APR accepted a cursor past a command buffer without capacity");
    Require(sceKernelAprSubmitCommandBuffer(&zero, 0) == -1 && *__error_nid_postfix() == GuestEfault, "APR accepted a cursor past a command buffer without capacity without an id");
    Require(first == 0 && result == 0xFFFFFFFFu, "a rejected APR submission wrote its result or id");
    Require(sceKernelAprSubmitCommandBufferAndGetResult(&buffer, 0, &result, &first) == 0 && result == 0 && first != 0, "APR did not return a result and an id");
    Require(sceKernelAprWaitCommandBuffer(first) == 0, "APR did not wait for the submission");
    for (std::size_t index = 0; index < data.size(); ++index) Require(data[index] == FileByte(100 + index), "APR read through the submission with a result returned incorrect bytes");
    std::uint32_t second = 0;
    Require(sceKernelAprSubmitCommandBufferAndGetResult(&buffer, 1, &result, &second) == 0 && second == first + 1, "APR submission ids did not count up");
    Require(sceKernelAprWaitCommandBuffer(second) == 0, "APR did not wait for the second submission");
}

template<class TCommand>
void Append(std::vector<std::uint8_t>& memory, const TCommand& command) {
    const auto at = memory.size();
    memory.resize(at + sizeof(command));
    std::memcpy(memory.data() + at, &command, sizeof(command));
}

Apr::WaitCommand WaitAtLeast(const std::uint64_t* address, std::uint64_t reference) {
    Apr::WaitCommand command{};
    command.header = {Apr::Opcode::WaitOnAddress, sizeof(Apr::WaitCommand)};
    command.address = reinterpret_cast<std::uint64_t>(address);
    command.reference = reference;
    command.mask = ~std::uint64_t{0};
    command.compare = 4;
    return command;
}

Apr::WriteAddressCommand WriteValue(std::uint64_t* address, std::uint64_t value) {
    return {{Apr::Opcode::WriteAddress, sizeof(Apr::WriteAddressCommand)}, reinterpret_cast<std::uint64_t>(address), value, 0, 0};
}

std::uint64_t LoadValue(std::uint64_t* address) {
    return std::atomic_ref<std::uint64_t>(*address).load(std::memory_order_acquire);
}

Apr::WriteCounterCommand WriteCounterValue(std::uint32_t counter, std::uint32_t value) {
    return {{Apr::Opcode::WriteCounter, sizeof(Apr::WriteCounterCommand)}, counter, Apr::CounterAccess::Size4, Apr::CounterOperation::Store, 0, value};
}

Apr::WaitCommand WaitCounterEqual(std::uint32_t counter, std::uint32_t reference) {
    Apr::WaitCommand command{};
    command.header = {Apr::Opcode::WaitOnCounter, sizeof(Apr::WaitCommand)};
    command.reference = reference;
    command.mask = ~std::uint64_t{0};
    command.counter = counter;
    command.compare = 0;
    command.access = Apr::CounterAccess::Size4;
    return command;
}

Apr::ReadFileCommand ReadCommand(Apr::Opcode opcode, std::uint32_t fileId, void* destination, std::uint64_t bytes, std::uint64_t offset) {
    return {{opcode, sizeof(Apr::ReadFileCommand)}, fileId, 0, reinterpret_cast<std::uint64_t>(destination), bytes, offset};
}

Apr::CompactReadFileGatherCommand CompactGatherCommand(std::uint64_t bytes, std::uint64_t offset) {
    return {static_cast<std::uint32_t>(Apr::Opcode::CompactReadFileGather) | (static_cast<std::uint32_t>(offset >> 32u) << 8u),
        static_cast<std::uint32_t>(bytes - 1u), static_cast<std::uint32_t>(offset)};
}

struct ReadHookState {
    std::uintptr_t rangeBegin = 0;
    std::uintptr_t rangeEnd = 0;
    int sleepMs = 0;
    std::atomic<bool>* gate = nullptr;
    std::atomic<int>* releaseQuota = nullptr;
    std::atomic<int> active{0};
    std::atomic<int> maxActive{0};
    std::atomic<int> calls{0};
    std::atomic<int> slowCalls{0};
    std::atomic<bool> gateTimedOut{false};
    std::uintptr_t watchBegin = 0;
    std::uintptr_t watchEnd = 0;
    std::atomic<int> watchCalls{0};
    std::atomic<int> watchSlowCalls{-1};
    std::uintptr_t slowBegin = 0;
    std::uintptr_t slowEnd = 0;
};

ReadHookState* g_readHook = nullptr;

void UpdateMax(std::atomic<int>& target, int value) {
    int current = target.load(std::memory_order_relaxed);
    while (current < value && !target.compare_exchange_weak(current, value, std::memory_order_relaxed)) {}
}

void ReadDelayHook(std::uintptr_t address, std::size_t bytes) {
    auto* state = g_readHook;
    if (!state || bytes == 0) return;
    if (address < state->rangeBegin || address >= state->rangeEnd) return;
    if (state->watchBegin != 0 && address >= state->watchBegin && address < state->watchEnd) {
        state->watchSlowCalls.store(state->slowCalls.load(std::memory_order_acquire), std::memory_order_release);
        state->watchCalls.fetch_add(1, std::memory_order_acq_rel);
    }
    const bool applySlow = state->slowBegin == 0 || (address >= state->slowBegin && address < state->slowEnd);
    const int current = state->active.fetch_add(1, std::memory_order_acq_rel) + 1;
    UpdateMax(state->maxActive, current);
    state->calls.fetch_add(1, std::memory_order_acq_rel);
    if (state->gate) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!state->gate->load(std::memory_order_acquire)) {
            if (std::chrono::steady_clock::now() >= deadline) {
                state->gateTimedOut.store(true, std::memory_order_release);
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    if (applySlow && state->releaseQuota) {
        const int ticket = state->slowCalls.fetch_add(1, std::memory_order_acq_rel);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (ticket >= state->releaseQuota->load(std::memory_order_acquire)) {
            if (std::chrono::steady_clock::now() >= deadline) {
                state->gateTimedOut.store(true, std::memory_order_release);
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    if (applySlow && state->sleepMs > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(state->sleepMs));
    }
    state->active.fetch_sub(1, std::memory_order_acq_rel);
}

struct ScopedReadHook {
    explicit ScopedReadHook(ReadHookState& state) {
        g_readHook = &state;
        GuestArena::GuestArenaSetHostWriteHook_nid_no_patch(&ReadDelayHook);
    }
    ~ScopedReadHook() {
        GuestArena::GuestArenaSetHostWriteHook_nid_no_patch(nullptr);
        g_readHook = nullptr;
    }
    ScopedReadHook(const ScopedReadHook&) = delete;
    ScopedReadHook& operator=(const ScopedReadHook&) = delete;
};

void CheckSlice(const std::uint8_t* data, std::size_t bytes, std::uint64_t offset, const char* message) {
    for (std::size_t index = 0; index < bytes; ++index) {
        const auto expected = offset + index < FileBytes ? FileByte(offset + index) : std::uint8_t{0};
        Require(data[index] == expected, message);
    }
}

void TestAsyncSubmit(const Fixture& fixture) {
    constexpr std::size_t ReadBytes = 4096;
    std::vector<std::uint8_t> storage(ReadBytes * 2, 0xCC);
    std::atomic<bool> submitReturned{false};
    ReadHookState hook;
    hook.rangeBegin = reinterpret_cast<std::uintptr_t>(storage.data());
    hook.rangeEnd = hook.rangeBegin + storage.size();
    hook.sleepMs = 80;
    hook.gate = &submitReturned;
    {
        const ScopedReadHook guard(hook);
        std::vector<std::uint8_t> commands;
        Append(commands, ReadCommand(Apr::Opcode::ReadFile, fixture.Id(), storage.data(), ReadBytes, 128));
        Apr::CommandBufferObject buffer{Apr::BufferType::Generic, 0, static_cast<std::uint32_t>(commands.size()), 1, static_cast<std::uint32_t>(commands.size()), commands.data()};
        std::uint32_t id = 0;
        const auto beforeSubmit = std::chrono::steady_clock::now();
        Require(sceKernelAprSubmitCommandBufferAndGetId(&buffer, 0, &id) == 0 && id != 0, "async APR submission failed");
        const auto submitMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - beforeSubmit).count();
        submitReturned.store(true, std::memory_order_release);
        Require(submitMs < 50, "APR submit blocked on the file read");
        Require(sceKernelAprWaitCommandBuffer(id) == 0, "APR wait failed after async submit");
        Require(!hook.gateTimedOut.load(std::memory_order_acquire), "APR read did not wait for submit to return");
        Require(hook.calls.load(std::memory_order_acquire) == 1, "APR read hook was not invoked");
    }
    CheckSlice(storage.data(), ReadBytes, 128, "async APR read returned wrong bytes");

    alignas(8) std::uint64_t done = 0;
    submitReturned.store(false, std::memory_order_release);
    ReadHookState fireHook;
    fireHook.rangeBegin = reinterpret_cast<std::uintptr_t>(storage.data() + ReadBytes);
    fireHook.rangeEnd = fireHook.rangeBegin + ReadBytes;
    fireHook.sleepMs = 60;
    fireHook.gate = &submitReturned;
    {
        const ScopedReadHook guard(fireHook);
        std::vector<std::uint8_t> commands;
        Append(commands, ReadCommand(Apr::Opcode::ReadFile, fixture.Id(), storage.data() + ReadBytes, ReadBytes, 512));
        Append(commands, WriteValue(&done, 1));
        Apr::CommandBufferObject buffer{Apr::BufferType::Generic, 0, static_cast<std::uint32_t>(commands.size()), 2, static_cast<std::uint32_t>(commands.size()), commands.data()};
        const auto beforeSubmit = std::chrono::steady_clock::now();
        Require(sceKernelAprSubmitCommandBuffer(&buffer, 0) == 0, "async fire-and-forget APR submission failed");
        const auto submitMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - beforeSubmit).count();
        Require(LoadValue(&done) == 0, "APR completion write ran before the read finished");
        submitReturned.store(true, std::memory_order_release);
        Require(submitMs < 50, "APR fire-and-forget submit blocked on the file read");
        for (int poll = 0; poll < 5000 && LoadValue(&done) == 0; ++poll) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        Require(LoadValue(&done) == 1 && !fireHook.gateTimedOut.load(std::memory_order_acquire), "APR completion write did not publish after async read");
    }
    CheckSlice(storage.data() + ReadBytes, ReadBytes, 512, "async fire-and-forget APR read returned wrong bytes");
}

void TestParallelReads(const Fixture& fixture) {
    constexpr std::size_t Count = 4;
    constexpr std::size_t ChunkBytes = 4096;
    constexpr int DelayMs = 80;
    std::vector<std::uint8_t> storage(Count * ChunkBytes, 0xCC);
    {
        ReadHookState hook;
        hook.rangeBegin = reinterpret_cast<std::uintptr_t>(storage.data());
        hook.rangeEnd = hook.rangeBegin + storage.size();
        hook.sleepMs = DelayMs;
        const ScopedReadHook guard(hook);
        std::vector<std::uint8_t> commands;
        for (std::size_t i = 0; i < Count; ++i) {
            Append(commands, ReadCommand(Apr::Opcode::ReadFile, fixture.Id(), storage.data() + i * ChunkBytes, ChunkBytes, i * ChunkBytes + 33));
        }
        Apr::CommandBufferObject buffer{Apr::BufferType::Generic, 0, static_cast<std::uint32_t>(commands.size()), static_cast<std::uint32_t>(Count), static_cast<std::uint32_t>(commands.size()), commands.data()};
        std::uint32_t id = 0;
        const auto start = std::chrono::steady_clock::now();
        Require(sceKernelAprSubmitCommandBufferAndGetId(&buffer, 0, &id) == 0 && id != 0, "single-buffer parallel submit failed");
        const auto submitMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
        Require(submitMs < 50, "single-buffer parallel submit blocked");
        Require(sceKernelAprWaitCommandBuffer(id) == 0, "single-buffer parallel wait failed");
        const auto wallMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
        Require(hook.maxActive.load(std::memory_order_acquire) >= 2, "independent reads in one buffer did not overlap");
        Require(wallMs < static_cast<long long>(Count * DelayMs - DelayMs), "single-buffer parallel reads were not faster than sequential");
    }
    for (std::size_t i = 0; i < Count; ++i) {
        CheckSlice(storage.data() + i * ChunkBytes, ChunkBytes, i * ChunkBytes + 33, "single-buffer parallel read returned wrong bytes");
    }

    std::fill(storage.begin(), storage.end(), 0xCC);
    alignas(8) std::array<std::uint64_t, Count> done{};
    {
        ReadHookState hook;
        hook.rangeBegin = reinterpret_cast<std::uintptr_t>(storage.data());
        hook.rangeEnd = hook.rangeBegin + storage.size();
        hook.sleepMs = DelayMs;
        const ScopedReadHook guard(hook);
        std::array<std::vector<std::uint8_t>, Count> commandBuffers;
        std::array<std::uint32_t, Count> ids{};
        const auto start = std::chrono::steady_clock::now();
        for (std::size_t i = 0; i < Count; ++i) {
            Append(commandBuffers[i], ReadCommand(Apr::Opcode::ReadFile, fixture.Id(), storage.data() + i * ChunkBytes, ChunkBytes, (i + 10) * ChunkBytes));
            Append(commandBuffers[i], WriteValue(&done[i], i + 1));
            Apr::CommandBufferObject buffer{Apr::BufferType::Generic, 0, static_cast<std::uint32_t>(commandBuffers[i].size()), 2, static_cast<std::uint32_t>(commandBuffers[i].size()), commandBuffers[i].data()};
            Require(sceKernelAprSubmitCommandBufferAndGetId(&buffer, 0, &ids[i]) == 0 && ids[i] != 0, "multi-buffer same-priority submit failed");
        }
        const auto submitMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
        Require(submitMs < 50, "multi-buffer submits blocked");
        for (std::size_t i = 1; i < Count; ++i) Require(ids[i] == ids[0] + i, "multi-buffer submission ids were not in order");
        Require(sceKernelAprWaitCommandBuffer(ids[Count - 1]) == 0, "multi-buffer wait failed");
        const auto wallMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
        Require(hook.maxActive.load(std::memory_order_acquire) >= 2, "independent reads across buffers on one priority did not overlap");
        Require(wallMs < static_cast<long long>(Count * DelayMs - DelayMs), "multi-buffer reads on one priority were not faster than sequential");
        for (std::size_t i = 0; i < Count; ++i) {
            Require(sceKernelAprWaitCommandBuffer(ids[i]) == 0 && LoadValue(&done[i]) == i + 1, "multi-buffer completion writes were missing");
        }
    }
    for (std::size_t i = 0; i < Count; ++i) {
        CheckSlice(storage.data() + i * ChunkBytes, ChunkBytes, (i + 10) * ChunkBytes, "multi-buffer same-priority read returned wrong bytes");
    }

    std::fill(storage.begin(), storage.end(), 0xCC);
    {
        ReadHookState hook;
        hook.rangeBegin = reinterpret_cast<std::uintptr_t>(storage.data());
        hook.rangeEnd = hook.rangeBegin + storage.size();
        hook.sleepMs = DelayMs;
        const ScopedReadHook guard(hook);
        std::array<std::vector<std::uint8_t>, Count> commandBuffers;
        std::array<std::uint32_t, Count> ids{};
        const auto start = std::chrono::steady_clock::now();
        for (std::size_t i = 0; i < Count; ++i) {
            Append(commandBuffers[i], ReadCommand(Apr::Opcode::ReadFile, fixture.Id(), storage.data() + i * ChunkBytes, ChunkBytes, (i + 20) * ChunkBytes));
            Apr::CommandBufferObject buffer{Apr::BufferType::Generic, 0, static_cast<std::uint32_t>(commandBuffers[i].size()), 1, static_cast<std::uint32_t>(commandBuffers[i].size()), commandBuffers[i].data()};
            Require(sceKernelAprSubmitCommandBufferAndGetId(&buffer, static_cast<std::uint32_t>(i + 1), &ids[i]) == 0 && ids[i] != 0, "multi-priority submit failed");
        }
        for (std::size_t i = 1; i < Count; ++i) Require(ids[i] == ids[0] + i, "multi-priority submission ids were not in order");
        for (std::size_t i = 0; i < Count; ++i) Require(sceKernelAprWaitCommandBuffer(ids[i]) == 0, "multi-priority wait failed");
        const auto wallMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
        Require(hook.maxActive.load(std::memory_order_acquire) >= 2, "independent reads across priorities did not overlap");
        Require(wallMs < static_cast<long long>(Count * DelayMs - DelayMs), "multi-priority reads were not faster than sequential");
    }
    for (std::size_t i = 0; i < Count; ++i) {
        CheckSlice(storage.data() + i * ChunkBytes, ChunkBytes, (i + 20) * ChunkBytes, "multi-priority read returned wrong bytes");
    }

    std::vector<std::uint8_t> overlap(6144, 0xCC);
    {
        ReadHookState hook;
        hook.rangeBegin = reinterpret_cast<std::uintptr_t>(overlap.data());
        hook.rangeEnd = hook.rangeBegin + overlap.size();
        hook.sleepMs = 60;
        const ScopedReadHook guard(hook);
        std::vector<std::uint8_t> commands;
        Append(commands, ReadCommand(Apr::Opcode::ReadFile, fixture.Id(), overlap.data(), 4096, 0));
        Append(commands, ReadCommand(Apr::Opcode::ReadFile, fixture.Id(), overlap.data() + 2048, 4096, 8192));
        Apr::CommandBufferObject buffer{Apr::BufferType::Generic, 0, static_cast<std::uint32_t>(commands.size()), 2, static_cast<std::uint32_t>(commands.size()), commands.data()};
        std::uint32_t id = 0;
        Require(sceKernelAprSubmitCommandBufferAndGetId(&buffer, 0, &id) == 0 && id != 0, "overlapping read submit failed");
        Require(sceKernelAprWaitCommandBuffer(id) == 0, "overlapping read wait failed");
        Require(hook.maxActive.load(std::memory_order_acquire) == 1, "overlapping reads in one buffer ran concurrently");
    }
    CheckSlice(overlap.data(), 2048, 0, "first part of overlapping reads had wrong bytes");
    CheckSlice(overlap.data() + 2048, 4096, 8192, "second overlapping read did not win");
}

void TestWaitOrdering(const Fixture& fixture) {
    constexpr std::size_t ChunkBytes = 4096;
    std::vector<std::uint8_t> storage(3 * ChunkBytes, 0xCC);
    alignas(8) std::uint64_t beforeWait = 0;
    alignas(8) std::uint64_t gate = 0;
    alignas(8) std::uint64_t afterWait = 0;
    {
        ReadHookState hook;
        hook.rangeBegin = reinterpret_cast<std::uintptr_t>(storage.data());
        hook.rangeEnd = hook.rangeBegin + storage.size();
        hook.sleepMs = 60;
        hook.slowBegin = hook.rangeBegin;
        hook.slowEnd = hook.rangeBegin + 2 * ChunkBytes;
        hook.watchBegin = hook.rangeBegin + 2 * ChunkBytes;
        hook.watchEnd = hook.rangeEnd;
        const ScopedReadHook guard(hook);
        std::vector<std::uint8_t> commands;
        Append(commands, ReadCommand(Apr::Opcode::ReadFile, fixture.Id(), storage.data(), ChunkBytes, 100));
        Append(commands, ReadCommand(Apr::Opcode::ReadFile, fixture.Id(), storage.data() + ChunkBytes, ChunkBytes, 5000));
        Append(commands, WriteValue(&beforeWait, 1));
        Append(commands, WaitAtLeast(&gate, 1));
        Append(commands, ReadCommand(Apr::Opcode::ReadFile, fixture.Id(), storage.data() + 2 * ChunkBytes, ChunkBytes, 10000));
        Append(commands, WriteValue(&afterWait, 1));
        Apr::CommandBufferObject buffer{Apr::BufferType::Generic, 0, static_cast<std::uint32_t>(commands.size()), 6, static_cast<std::uint32_t>(commands.size()), commands.data()};
        std::uint32_t id = 0;
        Require(sceKernelAprSubmitCommandBufferAndGetId(&buffer, 0, &id) == 0 && id != 0, "wait-order submit failed");
        for (int poll = 0; poll < 5000 && LoadValue(&beforeWait) == 0; ++poll) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        Require(LoadValue(&beforeWait) == 1, "commands before wait did not finish");
        Require(hook.maxActive.load(std::memory_order_acquire) == 2, "reads before wait did not run in parallel");
        Require(hook.calls.load(std::memory_order_acquire) == 2 && hook.watchCalls.load(std::memory_order_acquire) == 0, "read after wait started before wait was satisfied");
        CheckSlice(storage.data(), ChunkBytes, 100, "first read before wait was incomplete when pre-wait write fired");
        CheckSlice(storage.data() + ChunkBytes, ChunkBytes, 5000, "second read before wait was incomplete when pre-wait write fired");
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        Require(hook.watchCalls.load(std::memory_order_acquire) == 0 && LoadValue(&afterWait) == 0, "commands after wait ran while wait was unsatisfied");
        std::atomic_ref<std::uint64_t>(gate).store(1, std::memory_order_release);
        Require(sceKernelAprWaitCommandBuffer(id) == 0, "wait-order buffer did not finish after gate release");
        Require(hook.watchCalls.load(std::memory_order_acquire) == 1 && LoadValue(&afterWait) == 1, "post-wait commands did not run after gate release");
    }
    CheckSlice(storage.data() + 2 * ChunkBytes, ChunkBytes, 10000, "post-wait read returned wrong bytes");

    std::fill(storage.begin(), storage.end(), 0xCC);
    alignas(8) std::uint64_t counterBefore = 0;
    alignas(8) std::uint64_t counterAfter = 0;
    {
        ReadHookState hook;
        hook.rangeBegin = reinterpret_cast<std::uintptr_t>(storage.data());
        hook.rangeEnd = hook.rangeBegin + 2 * ChunkBytes;
        hook.watchBegin = hook.rangeBegin + ChunkBytes;
        hook.watchEnd = hook.rangeEnd;
        const ScopedReadHook guard(hook);
        std::vector<std::uint8_t> waiter;
        Append(waiter, ReadCommand(Apr::Opcode::ReadFile, fixture.Id(), storage.data(), ChunkBytes, 200));
        Append(waiter, WriteValue(&counterBefore, 1));
        Append(waiter, WaitCounterEqual(40, 7));
        Append(waiter, ReadCommand(Apr::Opcode::ReadFile, fixture.Id(), storage.data() + ChunkBytes, ChunkBytes, 6000));
        Append(waiter, WriteValue(&counterAfter, 1));
        Apr::CommandBufferObject waiterBuffer{Apr::BufferType::Generic, 0, static_cast<std::uint32_t>(waiter.size()), 5, static_cast<std::uint32_t>(waiter.size()), waiter.data()};
        std::uint32_t waiterId = 0;
        Require(sceKernelAprSubmitCommandBufferAndGetId(&waiterBuffer, 2, &waiterId) == 0 && waiterId != 0, "counter-wait submit failed");
        for (int poll = 0; poll < 5000 && LoadValue(&counterBefore) == 0; ++poll) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        Require(LoadValue(&counterBefore) == 1, "pre-counter-wait write did not fire");
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        Require(hook.watchCalls.load(std::memory_order_acquire) == 0 && LoadValue(&counterAfter) == 0, "read after counter wait ran early");
        std::vector<std::uint8_t> releaser;
        Append(releaser, WriteCounterValue(40, 7));
        Apr::CommandBufferObject releaserBuffer{Apr::BufferType::Generic, 0, static_cast<std::uint32_t>(releaser.size()), 1, static_cast<std::uint32_t>(releaser.size()), releaser.data()};
        std::uint32_t releaserId = 0;
        Require(sceKernelAprSubmitCommandBufferAndGetId(&releaserBuffer, 1, &releaserId) == 0 && releaserId == waiterId + 1, "counter releaser submit failed");
        Require(sceKernelAprWaitCommandBuffer(releaserId) == 0 && sceKernelAprWaitCommandBuffer(waiterId) == 0, "counter wait completion failed");
        Require(hook.watchCalls.load(std::memory_order_acquire) == 1 && LoadValue(&counterAfter) == 1, "post-counter-wait commands did not finish");
    }
    CheckSlice(storage.data(), ChunkBytes, 200, "pre-counter-wait read returned wrong bytes");
    CheckSlice(storage.data() + ChunkBytes, ChunkBytes, 6000, "post-counter-wait read returned wrong bytes");
}

void TestGatherScatterAsync(const Fixture& fixture) {
    constexpr std::size_t ChunkBytes = 4096;
    constexpr int DelayMs = 60;
    std::vector<std::uint8_t> storage(8 * ChunkBytes, 0xCC);
    auto* first = storage.data();
    auto* second = storage.data() + 4 * ChunkBytes;
    {
        ReadHookState hook;
        hook.rangeBegin = reinterpret_cast<std::uintptr_t>(storage.data());
        hook.rangeEnd = hook.rangeBegin + storage.size();
        hook.sleepMs = DelayMs;
        const ScopedReadHook guard(hook);
        std::vector<std::uint8_t> commands;
        Append(commands, ReadCommand(Apr::Opcode::ReadFile, fixture.Id(), first, ChunkBytes, 1000));
        Append(commands, CompactGatherCommand(ChunkBytes, 9000));
        Append(commands, ReadCommand(Apr::Opcode::ReadFileGather, 0, nullptr, ChunkBytes, 17000));
        Append(commands, ReadCommand(Apr::Opcode::ReadFileScatter, 0, second, ChunkBytes, 0));
        Append(commands, ReadCommand(Apr::Opcode::ReadFileGatherScatter, 0, second + ChunkBytes, ChunkBytes, 25000));
        Append(commands, Apr::ResetGatherScatterStateCommand{{Apr::Opcode::ResetGatherScatterState, sizeof(Apr::ResetGatherScatterStateCommand)}});
        Append(commands, ReadCommand(Apr::Opcode::ReadFile, fixture.Id(), first + 3 * ChunkBytes, ChunkBytes, 33000));
        Append(commands, ReadCommand(Apr::Opcode::ReadFileScatter, 0, second + 2 * ChunkBytes, ChunkBytes, 0));
        Apr::CommandBufferObject buffer{Apr::BufferType::Generic, 0, static_cast<std::uint32_t>(commands.size()), 8, static_cast<std::uint32_t>(commands.size()), commands.data()};
        std::uint32_t id = 0;
        const auto start = std::chrono::steady_clock::now();
        Require(sceKernelAprSubmitCommandBufferAndGetId(&buffer, 0, &id) == 0 && id != 0, "gather/scatter async submit failed");
        Require(sceKernelAprWaitCommandBuffer(id) == 0, "gather/scatter async wait failed");
        const auto wallMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
        Require(hook.maxActive.load(std::memory_order_acquire) >= 2, "disjoint gather/scatter reads did not overlap");
        Require(wallMs < static_cast<long long>(7 * DelayMs - 2 * DelayMs), "disjoint gather/scatter reads were not faster than sequential");
    }
    CheckSlice(first, ChunkBytes, 1000, "gather/scatter initial read failed");
    CheckSlice(first + ChunkBytes, ChunkBytes, 9000, "compact gather read failed");
    CheckSlice(first + 2 * ChunkBytes, ChunkBytes, 17000, "gather read failed");
    CheckSlice(second, ChunkBytes, 17000 + ChunkBytes, "scatter read failed");
    CheckSlice(second + ChunkBytes, ChunkBytes, 25000, "gather-scatter read failed");
    CheckSlice(first + 3 * ChunkBytes, ChunkBytes, 33000, "post-reset read failed");
    CheckSlice(second + 2 * ChunkBytes, ChunkBytes, 33000 + ChunkBytes, "post-reset scatter read failed");

    std::vector<std::uint8_t> overlap(2 * ChunkBytes, 0xCC);
    {
        ReadHookState hook;
        hook.rangeBegin = reinterpret_cast<std::uintptr_t>(overlap.data());
        hook.rangeEnd = hook.rangeBegin + overlap.size();
        hook.sleepMs = DelayMs;
        const ScopedReadHook guard(hook);
        std::vector<std::uint8_t> commands;
        Append(commands, ReadCommand(Apr::Opcode::ReadFile, fixture.Id(), overlap.data(), ChunkBytes, 2000));
        Append(commands, ReadCommand(Apr::Opcode::ReadFileScatter, 0, overlap.data() + ChunkBytes / 2, ChunkBytes, 0));
        Apr::CommandBufferObject buffer{Apr::BufferType::Generic, 0, static_cast<std::uint32_t>(commands.size()), 2, static_cast<std::uint32_t>(commands.size()), commands.data()};
        std::uint32_t id = 0;
        Require(sceKernelAprSubmitCommandBufferAndGetId(&buffer, 0, &id) == 0 && id != 0, "overlapping scatter submit failed");
        Require(sceKernelAprWaitCommandBuffer(id) == 0, "overlapping scatter wait failed");
        Require(hook.maxActive.load(std::memory_order_acquire) == 1, "overlapping scatter reads ran concurrently");
    }
    CheckSlice(overlap.data(), ChunkBytes / 2, 2000, "first slice of overlapping scatter had wrong bytes");
    CheckSlice(overlap.data() + ChunkBytes / 2, ChunkBytes, 2000 + ChunkBytes, "second slice of overlapping scatter did not win");
}

void TestErrorPropagation(const Fixture& fixture) {
    constexpr int Enoent = static_cast<int>(0x80020002);
    constexpr int Eio = static_cast<int>(0x80020005);
    constexpr std::size_t ChunkBytes = 4096;
    std::vector<std::uint8_t> ok0(ChunkBytes, 0xCC);
    std::vector<std::uint8_t> ok1(ChunkBytes, 0xCC);
    std::vector<std::uint8_t> ok3(ChunkBytes, 0xCC);
    std::vector<std::uint8_t> ok4(ChunkBytes, 0xCC);
    std::array<std::uint8_t, 16> unused{};
    unused.fill(0xA5);

    std::array<std::vector<std::uint8_t>, 5> buffers;
    Append(buffers[0], ReadCommand(Apr::Opcode::ReadFile, fixture.Id(), ok0.data(), ChunkBytes, 0));

    Append(buffers[1], ReadCommand(Apr::Opcode::ReadFile, 0xFFFFFFFFu, unused.data(), unused.size(), 0));
    Append(buffers[1], ReadCommand(Apr::Opcode::ReadFile, fixture.Id(), ok1.data(), ChunkBytes, 4096));

    Append(buffers[2], ReadCommand(Apr::Opcode::ReadFile, fixture.Id(), unused.data(), unused.size(), std::uint64_t{1} << 63u));
    Append(buffers[2], ReadCommand(Apr::Opcode::ReadFile, 0xFFFFFFFFu, unused.data(), unused.size(), 0));

    Append(buffers[3], ReadCommand(Apr::Opcode::ReadFile, fixture.Id(), ok3.data(), ChunkBytes, 8192));
    Append(buffers[3], ReadCommand(Apr::Opcode::ReadFile, 0xFFFFFFFFu, unused.data(), unused.size(), 0));
    Append(buffers[3], ReadCommand(Apr::Opcode::ReadFile, fixture.Id(), unused.data(), unused.size(), std::uint64_t{1} << 63u));

    Append(buffers[4], ReadCommand(Apr::Opcode::ReadFile, fixture.Id(), ok4.data(), ChunkBytes, 12288));

    ReadHookState hook;
    hook.rangeBegin = reinterpret_cast<std::uintptr_t>(ok3.data());
    hook.rangeEnd = hook.rangeBegin + ok3.size();
    hook.sleepMs = 50;
    std::array<std::uint32_t, 5> ids{};
    {
        const ScopedReadHook guard(hook);
        for (std::size_t i = 0; i < buffers.size(); ++i) {
            Apr::CommandBufferObject object{Apr::BufferType::Generic, 0, static_cast<std::uint32_t>(buffers[i].size()), 1, static_cast<std::uint32_t>(buffers[i].size()), buffers[i].data()};
            std::uint32_t result = 0xFFFFFFFFu;
            Require(sceKernelAprSubmitCommandBufferAndGetResult(&object, 0, &result, &ids[i]) == 0 && result == 0 && ids[i] != 0, "error propagation submit failed");
        }
        for (std::size_t i = 1; i < ids.size(); ++i) Require(ids[i] == ids[0] + i, "error propagation ids were not in submission order");
        Require(sceKernelAprWaitCommandBuffer(ids[0]) == 0, "first valid buffer reported an error");
        Require(sceKernelAprWaitCommandBuffer(ids[1]) == Enoent, "buffer with failing read did not propagate ENOENT");
        Require(sceKernelAprWaitCommandBuffer(ids[2]) == Eio, "buffer with EIO before ENOENT did not report first error");
        Require(sceKernelAprWaitCommandBuffer(ids[3]) == Enoent, "buffer with slow ok read and ENOENT before EIO did not report ENOENT");
        Require(sceKernelAprWaitCommandBuffer(ids[4]) == 0, "valid buffer after failing buffers reported an error");
        Require(sceKernelAprWaitCommandBuffer(ids[2]) == Eio && sceKernelAprWaitCommandBuffer(ids[3]) == Enoent, "repeated wait changed reported error");
    }
    CheckSlice(ok0.data(), ChunkBytes, 0, "ok0 read had wrong bytes");
    CheckSlice(ok1.data(), ChunkBytes, 4096, "working read after failing read in buffer 1 did not finish");
    CheckSlice(ok3.data(), ChunkBytes, 8192, "slow working read before failing reads in buffer 3 did not finish");
    CheckSlice(ok4.data(), ChunkBytes, 12288, "ok4 read after failing buffers had wrong bytes");
}

void TestPriorityOrder(const Fixture& fixture) {
    constexpr std::size_t LowCount = 32;
    constexpr std::size_t ReaderThreads = 16;
    constexpr std::size_t ChunkBytes = 4096;
    alignas(8) std::uint64_t warmDone = 0;
    {
        std::vector<std::uint8_t> warmCommands;
        Append(warmCommands, WriteValue(&warmDone, 1));
        Apr::CommandBufferObject warmBuffer{Apr::BufferType::Generic, 0, static_cast<std::uint32_t>(warmCommands.size()), 1, static_cast<std::uint32_t>(warmCommands.size()), warmCommands.data()};
        std::uint32_t warmId = 0;
        Require(sceKernelAprSubmitCommandBufferAndGetId(&warmBuffer, 0, &warmId) == 0 && warmId != 0, "priority-order warm submit failed");
        Require(sceKernelAprWaitCommandBuffer(warmId) == 0 && LoadValue(&warmDone) == 1, "priority-order warm wait failed");
    }

    std::vector<std::uint8_t> storage((LowCount + 1) * ChunkBytes, 0xCC);
    std::atomic<int> releaseQuota{0};
    ReadHookState hook;
    hook.rangeBegin = reinterpret_cast<std::uintptr_t>(storage.data());
    hook.rangeEnd = hook.rangeBegin + storage.size();
    hook.slowBegin = hook.rangeBegin;
    hook.slowEnd = hook.rangeBegin + LowCount * ChunkBytes;
    hook.watchBegin = hook.slowEnd;
    hook.watchEnd = hook.rangeEnd;
    hook.releaseQuota = &releaseQuota;
    hook.sleepMs = 20;
    {
        const ScopedReadHook guard(hook);
        std::vector<std::uint8_t> lowCommands;
        for (std::size_t i = 0; i < LowCount; ++i) {
            Append(lowCommands, ReadCommand(Apr::Opcode::ReadFile, fixture.Id(), storage.data() + i * ChunkBytes, ChunkBytes, i * ChunkBytes + 64));
        }
        Apr::CommandBufferObject lowBuffer{Apr::BufferType::Generic, 0, static_cast<std::uint32_t>(lowCommands.size()), static_cast<std::uint32_t>(LowCount), static_cast<std::uint32_t>(lowCommands.size()), lowCommands.data()};
        std::uint32_t lowId = 0;
        Require(sceKernelAprSubmitCommandBufferAndGetId(&lowBuffer, 6, &lowId) == 0 && lowId != 0, "low-priority burst submit failed");

        const auto fillDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (hook.slowCalls.load(std::memory_order_acquire) < static_cast<int>(ReaderThreads) && std::chrono::steady_clock::now() < fillDeadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        Require(hook.slowCalls.load(std::memory_order_acquire) == static_cast<int>(ReaderThreads), "low-priority burst did not fill the reader pool");

        std::vector<std::uint8_t> highCommands;
        Append(highCommands, ReadCommand(Apr::Opcode::ReadFile, fixture.Id(), storage.data() + LowCount * ChunkBytes, ChunkBytes, LowCount * ChunkBytes + 64));
        Apr::CommandBufferObject highBuffer{Apr::BufferType::Generic, 0, static_cast<std::uint32_t>(highCommands.size()), 1, static_cast<std::uint32_t>(highCommands.size()), highCommands.data()};
        std::uint32_t highId = 0;
        Require(sceKernelAprSubmitCommandBufferAndGetId(&highBuffer, 0, &highId) == 0 && highId != 0, "high-priority read submit failed");

        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        releaseQuota.store(1, std::memory_order_release);

        const auto highDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (hook.watchCalls.load(std::memory_order_acquire) == 0 && std::chrono::steady_clock::now() < highDeadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const int highWatchCalls = hook.watchCalls.load(std::memory_order_acquire);
        const int lowStartedBeforeHigh = hook.watchSlowCalls.load(std::memory_order_acquire);
        const int highStatus = highWatchCalls == 1 ? sceKernelAprWaitCommandBuffer(highId) : -1;
        releaseQuota.store(static_cast<int>(LowCount), std::memory_order_release);

        Require(highWatchCalls == 1, "high-priority read did not start ahead of queued low-priority reads");
        Require(lowStartedBeforeHigh == static_cast<int>(ReaderThreads), "queued low-priority reads started before the high-priority read");
        Require(highStatus == 0, "high-priority read wait failed");
        Require(sceKernelAprWaitCommandBuffer(lowId) == 0, "low-priority burst wait failed");
        Require(!hook.gateTimedOut.load(std::memory_order_acquire), "priority-order test gate timed out");
    }
    for (std::size_t i = 0; i <= LowCount; ++i) {
        CheckSlice(storage.data() + i * ChunkBytes, ChunkBytes, i * ChunkBytes + 64, "priority-order read returned wrong bytes");
    }
}

std::atomic<bool> g_shutdownCallbackEntered{false};

void NoteShutdownEntered() {
    g_shutdownCallbackEntered.store(true, std::memory_order_release);
}

void TestShutdown(const Fixture& fixture) {
    constexpr std::size_t Count = 32;
    constexpr std::size_t ReaderThreads = 16;
    constexpr std::size_t ChunkBytes = 4096;
    std::vector<std::uint8_t> storage(Count * ChunkBytes, 0xCC);
    std::atomic<bool> gate{false};
    ReadHookState hook;
    hook.rangeBegin = reinterpret_cast<std::uintptr_t>(storage.data());
    hook.rangeEnd = hook.rangeBegin + storage.size();
    hook.gate = &gate;
    {
        const ScopedReadHook guard(hook);
        std::vector<std::uint8_t> commands;
        for (std::size_t i = 0; i < Count; ++i) {
            Append(commands, ReadCommand(Apr::Opcode::ReadFile, fixture.Id(), storage.data() + i * ChunkBytes, ChunkBytes, i * ChunkBytes + 128));
        }
        Apr::CommandBufferObject buffer{Apr::BufferType::Generic, 0, static_cast<std::uint32_t>(commands.size()), static_cast<std::uint32_t>(Count), static_cast<std::uint32_t>(commands.size()), commands.data()};
        std::uint32_t id = 0;
        Require(sceKernelAprSubmitCommandBufferAndGetId(&buffer, 0, &id) == 0 && id != 0, "shutdown test submit failed");

        const auto fillDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (hook.active.load(std::memory_order_acquire) < static_cast<int>(ReaderThreads) && std::chrono::steady_clock::now() < fillDeadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        Require(hook.active.load(std::memory_order_acquire) == static_cast<int>(ReaderThreads), "shutdown test did not fill the reader pool");

        g_shutdownCallbackEntered.store(false, std::memory_order_release);
        LibcRegisterShutdown_nid_postfix(&NoteShutdownEntered);

        std::atomic<bool> shutdownDone{false};
        struct ShutdownThreadGuard {
            std::atomic<bool>& release;
            std::thread worker;
            ~ShutdownThreadGuard() {
                release.store(true, std::memory_order_release);
                if (worker.joinable()) worker.join();
            }
        } shutdownRunner{gate, std::thread([&] {
            LibcRunShutdown_nid_postfix();
            shutdownDone.store(true, std::memory_order_release);
        })};

        const auto enterDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!g_shutdownCallbackEntered.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < enterDeadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        Require(g_shutdownCallbackEntered.load(std::memory_order_acquire), "shutdown callback sequence did not start");

        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        Require(!shutdownDone.load(std::memory_order_acquire), "APR shutdown returned while reads were still inside HostWrite");

        gate.store(true, std::memory_order_release);
        const auto exitDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!shutdownDone.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < exitDeadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        Require(shutdownDone.load(std::memory_order_acquire), "APR shutdown did not return after in-flight reads left HostWrite");
        shutdownRunner.worker.join();

        Require(hook.active.load(std::memory_order_acquire) == 0, "APR reader remained inside HostWrite after shutdown");
        const int callsAfterShutdown = hook.calls.load(std::memory_order_acquire);
        Require(callsAfterShutdown == static_cast<int>(ReaderThreads), "APR started queued reads after shutdown began");

        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        Require(hook.active.load(std::memory_order_acquire) == 0 && hook.calls.load(std::memory_order_acquire) == callsAfterShutdown, "APR dispatched reads after shutdown completed");
        Require(!hook.gateTimedOut.load(std::memory_order_acquire), "APR shutdown test gate timed out");
    }
}

void TestCompletionStore() {
    alignas(std::atomic_ref<std::uint64_t>::required_alignment) std::uint64_t done = 0;
    std::atomic_ref<std::uint64_t> completion(done);
    std::atomic<unsigned> started = 0;
    std::atomic<unsigned> consumed = 0;
    std::vector<std::uint8_t> commands;
    Append(commands, WriteValue(&done, 1));
    const auto bytes = static_cast<std::uint32_t>(commands.size());
    const Apr::CommandBufferObject buffer{Apr::BufferType::Generic, 0, bytes, 1, bytes, commands.data()};
    std::jthread consumer([&](std::stop_token stop) {
        for (unsigned round = 1; !stop.stop_requested(); ++round) {
            while (started.load(std::memory_order_acquire) != round && !stop.stop_requested()) {}
            while (completion.load(std::memory_order_acquire) == 0 && !stop.stop_requested()) {}
            if (stop.stop_requested()) return;
            completion.store(0, std::memory_order_release);
            consumed.store(round, std::memory_order_release);
        }
    });
    for (unsigned round = 1; round <= 10000; ++round) {
        started.store(round, std::memory_order_release);
        Require(sceKernelAprSubmitCommandBuffer(&buffer, 0) == 0, "cannot submit the APR completion store");
        while (consumed.load(std::memory_order_acquire) != round) std::this_thread::yield();
        Require(completion.load(std::memory_order_acquire) == 0, "APR rewrote a completion after the consumer cleared it");
    }
}

void TestPriorities() {
    alignas(8) static std::uint64_t release = 0;
    alignas(8) static std::uint64_t waiterDone = 0;
    alignas(8) static std::uint64_t releaserDone = 0;
    alignas(8) static std::uint64_t behindDone = 0;
    std::vector<std::uint8_t> waiter;
    Append(waiter, WaitAtLeast(&release, 1));
    Append(waiter, WriteValue(&waiterDone, 1));
    std::vector<std::uint8_t> behind;
    Append(behind, WriteValue(&behindDone, 1));
    std::vector<std::uint8_t> releaser;
    Append(releaser, WriteValue(&release, 1));
    Append(releaser, WriteValue(&releaserDone, 1));
    const auto object = [](std::vector<std::uint8_t>& memory) {
        return Apr::CommandBufferObject{Apr::BufferType::Generic, 0, static_cast<std::uint32_t>(memory.size()), 2, static_cast<std::uint32_t>(memory.size()), memory.data()};
    };
    auto waiterBuffer = object(waiter);
    auto behindBuffer = object(behind);
    auto releaserBuffer = object(releaser);
    std::uint32_t waiterId = 0, behindId = 0, releaserId = 0;
    Require(sceKernelAprSubmitCommandBufferAndGetId(&waiterBuffer, 5, &waiterId) == 0, "the waiting APR buffer was not submitted");
    Require(sceKernelAprSubmitCommandBufferAndGetId(&behindBuffer, 5, &behindId) == 0, "the APR buffer behind the wait was not submitted");
    Require(behindId == waiterId + 1, "APR submission ids did not count up across one priority");
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    Require(LoadValue(&waiterDone) == 0 && LoadValue(&behindDone) == 0, "an APR buffer ran past an unsatisfied wait of its own priority");
    Require(sceKernelAprSubmitCommandBufferAndGetId(&releaserBuffer, 1, &releaserId) == 0 && releaserId == behindId + 1, "APR submission ids did not count up across priorities");
    for (int poll = 0; poll < 5000 && LoadValue(&releaserDone) == 0; ++poll) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    Require(LoadValue(&releaserDone) == 1, "an APR buffer at another priority stayed behind a waiting buffer");
    Require(sceKernelAprWaitCommandBuffer(releaserId) == 0 && sceKernelAprWaitCommandBuffer(waiterId) == 0 && sceKernelAprWaitCommandBuffer(behindId) == 0, "APR did not wait for the buffers by id");
    Require(LoadValue(&waiterDone) == 1 && LoadValue(&behindDone) == 1, "the released APR buffers did not finish in order");
}

void TestSubmitOrder() {
    alignas(8) static std::uint64_t idSlot = 0;
    alignas(8) static std::uint64_t resultSlot = 0;
    constexpr std::uint64_t written = 0xA5A5A5A5A5A5A5A5ull;
    std::vector<std::uint8_t> commands;
    Append(commands, WriteValue(&idSlot, written));
    Append(commands, WriteValue(&resultSlot, written));
    Apr::CommandBufferObject buffer{Apr::BufferType::Generic, 0, static_cast<std::uint32_t>(commands.size()), 2, static_cast<std::uint32_t>(commands.size()), commands.data()};
    auto* id = reinterpret_cast<std::uint32_t*>(&idSlot);
    auto* result = reinterpret_cast<std::uint32_t*>(&resultSlot);
    Require(sceKernelAprSubmitCommandBufferAndGetResult(&buffer, 3, result, id) == 0, "the APR buffer that writes its own id and result was not submitted");
    for (int poll = 0; poll < 5000 && (LoadValue(&idSlot) != written || LoadValue(&resultSlot) != written); ++poll) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    Require(LoadValue(&idSlot) == written, "APR wrote the submission id after the commands that write the same memory ran");
    Require(LoadValue(&resultSlot) == written, "APR wrote the submission result after the commands that write the same memory ran");
    idSlot = 0;
    Require(sceKernelAprSubmitCommandBufferAndGetId(&buffer, 3, id) == 0, "the APR buffer that writes its own id was not submitted");
    for (int poll = 0; poll < 5000 && LoadValue(&idSlot) != written; ++poll) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    Require(LoadValue(&idSlot) == written, "APR wrote the submission id after the commands that write the same memory ran");
}

#ifdef _WIN32
std::uintptr_t faultBegin = 0;
std::size_t faultBytes = 0;
std::size_t faultPage = 0;
std::size_t committedPages = 0;

LONG CALLBACK CommitOnWrite(EXCEPTION_POINTERS* exception) {
    const auto& record = *exception->ExceptionRecord;
    if (record.ExceptionCode != EXCEPTION_ACCESS_VIOLATION || record.NumberParameters < 2 || record.ExceptionInformation[0] != 1) return EXCEPTION_CONTINUE_SEARCH;
    const auto address = static_cast<std::uintptr_t>(record.ExceptionInformation[1]);
    if (address < faultBegin || address - faultBegin >= faultBytes) return EXCEPTION_CONTINUE_SEARCH;
    const auto page = address & ~(static_cast<std::uintptr_t>(faultPage) - 1);
    if (VirtualAlloc(reinterpret_cast<void*>(page), faultPage, MEM_COMMIT, PAGE_READWRITE) == nullptr) return EXCEPTION_CONTINUE_SEARCH;
    ++committedPages;
    return EXCEPTION_CONTINUE_EXECUTION;
}

class FaultBuffer {
public:
    FaultBuffer() {
        SYSTEM_INFO system{};
        GetSystemInfo(&system);
        pointer = VirtualAlloc(nullptr, MappingBytes, MEM_RESERVE, PAGE_NOACCESS);
        Require(pointer != nullptr, "cannot reserve the fault-backed read buffer");
        handler = AddVectoredExceptionHandler(1, CommitOnWrite);
        if (handler == nullptr) {
            VirtualFree(pointer, 0, MEM_RELEASE);
            throw std::runtime_error("cannot install the synthetic page fault handler");
        }
        faultPage = system.dwPageSize;
        faultBytes = MappingBytes;
        faultBegin = reinterpret_cast<std::uintptr_t>(pointer);
        committedPages = 0;
    }

    ~FaultBuffer() {
        faultBytes = 0;
        RemoveVectoredExceptionHandler(handler);
        VirtualFree(pointer, 0, MEM_RELEASE);
    }

    std::uint8_t* Data() const { return static_cast<std::uint8_t*>(pointer); }

private:
    void* pointer = nullptr;
    void* handler = nullptr;
};

struct SmallStackRead {
    const Fixture* fixture = nullptr;
    std::vector<std::uint8_t>* storage = nullptr;
    std::string error;
};

DWORD WINAPI ReadOnSmallStack(void* parameter) {
    auto& read = *static_cast<SmallStackRead*>(parameter);
    try {
        CheckRead(*read.fixture, read.storage->data() + 17, 65537, 0);
    } catch (const std::exception& failure) {
        read.error = failure.what();
    }
    return 0;
}

void TestSmallStack(const Fixture& fixture) {
    std::vector<std::uint8_t> storage(131200, 0xCC);
    SmallStackRead read{&fixture, &storage, {}};
    const HANDLE thread = CreateThread(nullptr, 64u * 1024u, ReadOnSmallStack, &read, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    Require(thread != nullptr, "cannot start the small-stack APR reader");
    WaitForSingleObject(thread, INFINITE);
    CloseHandle(thread);
    Require(read.error.empty(), read.error.c_str());
}
#endif

}

int main(int argc, char** argv) {
    try {
        Require(argc == 2, "expected host, direct, eof, errors, streams, resolve, fault or stack");
        const Fixture fixture;
        const std::string mode = argv[1];
        if (mode == "host") {
            std::vector<std::uint8_t> storage(MappingBytes, 0xCC);
            TestRead(fixture, storage.data());
        } else if (mode == "direct") {
            const DirectBuffer storage;
            TestRead(fixture, storage.Data());
        } else if (mode == "eof") {
            TestEof(fixture);
        } else if (mode == "queries") {
            TestQueries();
        } else if (mode == "errors") {
            TestErrors(fixture);
        } else if (mode == "streams") {
            TestStreams(fixture);
        } else if (mode == "resolve") {
            TestResolve();
        } else if (mode == "priorities") {
            TestPriorities();
        } else if (mode == "order") {
            TestSubmitOrder();
        } else if (mode == "completion_store") {
            TestCompletionStore();
        } else if (mode == "async") {
            TestAsyncSubmit(fixture);
        } else if (mode == "parallel") {
            TestParallelReads(fixture);
        } else if (mode == "wait_order") {
            TestWaitOrdering(fixture);
        } else if (mode == "gather_scatter") {
            TestGatherScatterAsync(fixture);
        } else if (mode == "error_order") {
            TestErrorPropagation(fixture);
        } else if (mode == "priority_order") {
            TestPriorityOrder(fixture);
        } else if (mode == "shutdown") {
            TestShutdown(fixture);
#ifdef _WIN32
        } else if (mode == "fault") {
            const FaultBuffer storage;
            TestRead(fixture, storage.Data());
            Require(committedPages > 2, "APR did not exercise demand-committed destination pages");
        } else if (mode == "stack") {
            TestSmallStack(fixture);
        } else if (mode == "longeof") {
            TestLongEof();
#endif
        } else {
            throw std::runtime_error("unknown APR read case");
        }
        std::puts("APR synthetic read checks passed");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
