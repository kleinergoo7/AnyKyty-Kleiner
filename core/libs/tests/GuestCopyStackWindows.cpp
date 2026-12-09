#include "prx/libc/include/General.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <windows.h>

static void Check(bool value, int line) {
    if (!value) {
        std::fprintf(stderr, "guest copy stack check failed at line %d\n", line);
        std::abort();
    }
}
#define Require(value) Check((value), __LINE__)

namespace {

constexpr std::size_t Page = 4096;

using VirtualQueryFunction = SIZE_T(WINAPI*)(LPCVOID, PMEMORY_BASIC_INFORMATION, SIZE_T);
using ReadProcessMemoryFunction = BOOL(WINAPI*)(HANDLE, LPCVOID, LPVOID, SIZE_T, SIZE_T*);

VirtualQueryFunction realVirtualQuery = nullptr;
ReadProcessMemoryFunction realReadProcessMemory = nullptr;
thread_local unsigned slowPathCalls = 0;

SIZE_T WINAPI CountedVirtualQuery(LPCVOID address, PMEMORY_BASIC_INFORMATION memory, SIZE_T bytes) {
    ++slowPathCalls;
    return realVirtualQuery(address, memory, bytes);
}

BOOL WINAPI CountedReadProcessMemory(HANDLE process, LPCVOID source, LPVOID destination, SIZE_T bytes, SIZE_T* copied) {
    ++slowPathCalls;
    return realReadProcessMemory(process, source, destination, bytes, copied);
}

void** ImportSlot(HMODULE module, const char* name) {
    auto* image = reinterpret_cast<std::uint8_t*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(image + dos->e_lfanew);
    const auto& imports = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    for (auto* descriptor = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(image + imports.VirtualAddress); descriptor->Name != 0; ++descriptor) {
        if (descriptor->OriginalFirstThunk == 0) continue;
        const auto* names = reinterpret_cast<const IMAGE_THUNK_DATA*>(image + descriptor->OriginalFirstThunk);
        auto* slots = reinterpret_cast<IMAGE_THUNK_DATA*>(image + descriptor->FirstThunk);
        for (; names->u1.AddressOfData != 0; ++names, ++slots) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            const auto* byName = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(image + names->u1.AddressOfData);
            if (std::strcmp(reinterpret_cast<const char*>(byName->Name), name) == 0) return reinterpret_cast<void**>(&slots->u1.Function);
        }
    }
    return nullptr;
}

template <typename Function>
void Redirect(HMODULE module, const char* name, Function replacement, Function& original) {
    void** slot = ImportSlot(module, name);
    Require(slot != nullptr);
    DWORD previous = 0;
    Require(VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &previous));
    original = reinterpret_cast<Function>(*slot);
    *slot = reinterpret_cast<void*>(replacement);
    Require(VirtualProtect(slot, sizeof(*slot), previous, &previous));
}

void CountSlowPathCalls() {
    const HMODULE libc = GetModuleHandleW(L"libc.prx");
    Require(libc != nullptr);
    Redirect(libc, "VirtualQuery", &CountedVirtualQuery, realVirtualQuery);
    Redirect(libc, "ReadProcessMemory", &CountedReadProcessMemory, realReadProcessMemory);
}

const NT_TIB* Tib() {
    return reinterpret_cast<const NT_TIB*>(NtCurrentTeb());
}

bool OldPathWritable(std::uintptr_t start, std::size_t bytes) {
    for (auto address = start; address < start + bytes;) {
        MEMORY_BASIC_INFORMATION memory{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(address), &memory, sizeof(memory)) != sizeof(memory) || memory.State != MEM_COMMIT ||
            (memory.Protect & PAGE_GUARD) != 0 ||
            (memory.Protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) == 0) return false;
        address = reinterpret_cast<std::uintptr_t>(memory.BaseAddress) + memory.RegionSize;
    }
    return true;
}

bool OldPathReadable(const void* source, void* destination, std::size_t bytes) {
    SIZE_T copied = 0;
    return ReadProcessMemory(GetCurrentProcess(), source, destination, bytes, &copied) != 0 && copied == bytes;
}

template <std::size_t Bytes>
[[gnu::noinline]] void OwnStackWholeRange(unsigned char seed) {
    std::array<unsigned char, Bytes + 64> frame{};
    std::array<unsigned char, Bytes> source{};
    for (std::size_t index = 0; index < Bytes; ++index) source[index] = static_cast<unsigned char>(seed + index * 7);
    std::memset(frame.data(), 0xcc, frame.size());
    slowPathCalls = 0;
    Require(GuestCopyOut_nid_no_patch(frame.data() + 32, source.data(), Bytes));
    Require(std::memcmp(frame.data() + 32, source.data(), Bytes) == 0);
    for (std::size_t index = 0; index < 32; ++index) Require(frame[index] == 0xcc && frame[Bytes + 32 + index] == 0xcc);
    std::array<unsigned char, Bytes> copy{};
    Require(GuestCopyIn_nid_no_patch(copy.data(), frame.data() + 32, Bytes));
    Require(std::memcmp(copy.data(), source.data(), Bytes) == 0);
    for (std::size_t length = 1; length <= std::min<std::size_t>(16, Bytes); ++length) {
        std::array<unsigned char, 16> edge{};
        Require(GuestCopyIn_nid_no_patch(edge.data(), frame.data() + 32 + Bytes - length, length));
        Require(std::memcmp(edge.data(), source.data() + Bytes - length, length) == 0);
    }
    Require(slowPathCalls == 0);
}

void CrossStackTop() {
    const auto base = reinterpret_cast<std::uintptr_t>(Tib()->StackBase);
    const auto* top = reinterpret_cast<const unsigned char*>(base - 8);
    std::array<unsigned char, 16> expected{};
    std::array<unsigned char, 16> copy{};
    const bool readable = OldPathReadable(top, expected.data(), expected.size());
    slowPathCalls = 0;
    Require(GuestCopyIn_nid_no_patch(copy.data(), top, copy.size()) == readable);
    Require(slowPathCalls != 0);
    if (readable) Require(std::memcmp(copy.data(), expected.data(), copy.size()) == 0);
    std::array<unsigned char, 8> below{};
    slowPathCalls = 0;
    Require(GuestCopyIn_nid_no_patch(below.data(), top, below.size()));
    Require(slowPathCalls == 0);
    Require(std::memcmp(below.data(), top, below.size()) == 0);
    if (!OldPathWritable(base - 8, 16)) {
        Require(!GuestCopyOut_nid_no_patch(const_cast<unsigned char*>(top), expected.data(), expected.size()));
        Require(slowPathCalls != 0);
    }
}

void CrossStackLimitIntoGuard() {
    const auto limit = reinterpret_cast<std::uintptr_t>(Tib()->StackLimit);
    MEMORY_BASIC_INFORMATION memory{};
    Require(VirtualQuery(reinterpret_cast<LPCVOID>(limit - Page), &memory, sizeof(memory)) == sizeof(memory));
    Require(memory.State == MEM_COMMIT && (memory.Protect & PAGE_GUARD) != 0);
    std::array<unsigned char, 16> source{};
    slowPathCalls = 0;
    Require(!GuestCopyOut_nid_no_patch(reinterpret_cast<void*>(limit - 8), source.data(), source.size()));
    Require(slowPathCalls != 0);
    Require(VirtualQuery(reinterpret_cast<LPCVOID>(limit - Page), &memory, sizeof(memory)) == sizeof(memory));
    Require((memory.Protect & PAGE_GUARD) != 0);
    Require(reinterpret_cast<std::uintptr_t>(Tib()->StackLimit) == limit);
}

void OtherThreadStack() {
    std::atomic<unsigned char*> published{nullptr};
    std::atomic<bool> done{false};
    std::array<unsigned char, 256> result{};
    std::thread owner([&] {
        std::array<unsigned char, 256> buffer{};
        std::memset(buffer.data(), 0x11, buffer.size());
        published.store(buffer.data(), std::memory_order_release);
        while (!done.load(std::memory_order_acquire)) std::this_thread::yield();
        result = buffer;
    });
    unsigned char* remote = nullptr;
    while ((remote = published.load(std::memory_order_acquire)) == nullptr) std::this_thread::yield();
    const auto here = reinterpret_cast<std::uintptr_t>(remote);
    Require(here < reinterpret_cast<std::uintptr_t>(Tib()->StackLimit) || here >= reinterpret_cast<std::uintptr_t>(Tib()->StackBase));
    std::array<unsigned char, 256> source{};
    for (std::size_t index = 0; index < source.size(); ++index) source[index] = static_cast<unsigned char>(index ^ 0x5a);
    slowPathCalls = 0;
    Require(GuestCopyOut_nid_no_patch(remote + 16, source.data(), 128));
    Require(slowPathCalls != 0);
    std::array<unsigned char, 256> copy{};
    slowPathCalls = 0;
    Require(GuestCopyIn_nid_no_patch(copy.data(), remote, copy.size()));
    Require(slowPathCalls != 0);
    done.store(true, std::memory_order_release);
    owner.join();
    Require(std::memcmp(copy.data(), result.data(), result.size()) == 0);
    Require(std::memcmp(result.data() + 16, source.data(), 128) == 0);
    for (std::size_t index = 0; index < 16; ++index) Require(result[index] == 0x11 && result[144 + index] == 0x11);
}

void NullAndUnmapped() {
    std::array<unsigned char, 16> local{};
    Require(!GuestCopyOut_nid_no_patch(nullptr, local.data(), local.size()));
    Require(!GuestCopyIn_nid_no_patch(local.data(), nullptr, local.size()));
    Require(!GuestCopyOut_nid_no_patch(reinterpret_cast<void*>(0x10), local.data(), 8));
    Require(!GuestCopyIn_nid_no_patch(local.data(), reinterpret_cast<const void*>(0x10), 8));
    Require(GuestCopyOut_nid_no_patch(nullptr, local.data(), 0));
    Require(GuestCopyIn_nid_no_patch(local.data(), nullptr, 0));
    Require(!GuestCopyOut_nid_no_patch(local.data(), local.data(), SIZE_MAX));
    Require(!GuestCopyIn_nid_no_patch(local.data(), local.data(), SIZE_MAX));
    auto* reserved = static_cast<unsigned char*>(VirtualAlloc(nullptr, 2 * Page, MEM_RESERVE, PAGE_NOACCESS));
    Require(reserved != nullptr);
    Require(!GuestCopyOut_nid_no_patch(reserved, local.data(), 8));
    Require(!GuestCopyIn_nid_no_patch(local.data(), reserved, 8));
    Require(VirtualFree(reserved, 0, MEM_RELEASE));
}

void RunOnThread(void (*body)()) {
    std::thread worker(body);
    worker.join();
}

}

int main() {
    CountSlowPathCalls();
    errno = 71;
    OwnStackWholeRange<1>(3);
    OwnStackWholeRange<64>(5);
    OwnStackWholeRange<3 * Page + 17>(9);
    OwnStackWholeRange<64 * 1024>(11);
    CrossStackTop();
    NullAndUnmapped();
    RunOnThread([] {
        OwnStackWholeRange<4 * Page>(13);
        OwnStackWholeRange<64 * 1024>(15);
        CrossStackTop();
        CrossStackLimitIntoGuard();
        NullAndUnmapped();
    });
    OtherThreadStack();
    Require(errno == 71);
    std::puts("guest copy stack tests passed");
    return 0;
}
