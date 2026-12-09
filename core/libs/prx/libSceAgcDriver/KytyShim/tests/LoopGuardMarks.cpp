#include "prx/libSceAgcDriver/Execution/include/FrameCapture.hpp"

#include <array>
#include <chrono>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr std::uint64_t GuestBase    = 0x202400000;
constexpr std::uint64_t ShaderHeader = GuestBase + 0x100;
constexpr std::uint64_t ShaderCode   = GuestBase + 0x800;
constexpr std::uint64_t Commands     = GuestBase + 0x1000;
constexpr std::uint64_t Output       = GuestBase + 0x10000;
constexpr std::uint64_t Display      = GuestBase + 0x20000;
constexpr std::uint64_t GuestBytes   = 0x30000;
constexpr std::uint32_t OutputBytes  = 0x400;
constexpr std::uint32_t ElementBase  = 0x100;
constexpr std::uint32_t Threads      = 128;
constexpr std::uint32_t MarkFrames   = 32;
constexpr std::uint32_t Fill         = 0xdeadbeefu;
constexpr std::uint32_t Wave64Dispatch = 0x41;
constexpr const char*   GuardNotice  = "compute loop left by the loop guard";

constexpr std::array<std::uint32_t, 26> EndlessLoopCode {
    0xbe880300u, 0xbe890301u, 0xf4000280u, 0xfa000000u, 0xbe8b03ffu, 0x31014facu, 0x7e080280u, 0xdc308000u, 0x03000004u,
    0x7e020280u, 0x4a020281u, 0x7d8a02c1u, 0xbf87fffdu, 0xbf8c0070u, 0x4a020701u, 0x34040082u, 0x7e180500u, 0xbf0ac00cu,
    0xbf850003u, 0xe0701100u, 0x80020102u, 0xbf810000u, 0x4a020281u, 0xe0701100u, 0x80020102u, 0xbf810000u,
};

void append(std::vector<std::uint32_t>& words, std::uint32_t opcode, std::initializer_list<std::uint32_t> payload) {
    words.push_back(0xc0000000u | (static_cast<std::uint32_t>(payload.size() - 1) << 16u) | (opcode << 8u));
    words.insert(words.end(), payload);
}

std::vector<std::uint32_t> dispatchWords() {
    std::vector<std::uint32_t> words;
    append(words, 0x76, {0x20c, static_cast<std::uint32_t>(ShaderCode >> 8u), static_cast<std::uint32_t>(ShaderCode >> 40u)});
    append(words, 0x76, {0x212, 0u});
    append(words, 0x76, {0x213, (2u << 1u) | (1u << 7u)});
    append(words, 0x76, {0x207, Threads, 1u, 1u});
    append(words, 0x76, {0x240, static_cast<std::uint32_t>(Output), static_cast<std::uint32_t>(Output >> 32u)});
    append(words, 0x15, {1u, 1u, 1u, Wave64Dispatch});
    return words;
}

void write(std::span<std::byte> memory, std::uint64_t address, const void* data, std::size_t bytes) {
    const auto offset = address - GuestBase;
    if (offset > memory.size() || bytes > memory.size() - offset) throw std::runtime_error("fixture memory write past the guest mapping");
    std::memcpy(memory.data() + offset, data, bytes);
}

void makeCapture(const std::filesystem::path& path) {
    using AgcDriver::FrameCallKind;
    auto memory = std::vector<std::byte>(GuestBytes);
    struct Header {
        Shader shader{};
        ShaderUserData user{};
    };
    Header header{};
    header.shader.file_header = 0x34333231;
    header.shader.version = 0x18;
    header.shader.header_size = sizeof(Header);
    header.shader.shader_size = static_cast<std::uint32_t>(sizeof(EndlessLoopCode));
    header.shader.code = reinterpret_cast<const void*>(ShaderCode);
    header.shader.type = 0;
    header.shader.user_data = reinterpret_cast<ShaderUserData*>(ShaderHeader + offsetof(Header, user));
    write(memory, ShaderHeader, &header, sizeof(header));
    write(memory, ShaderCode, EndlessLoopCode.data(), sizeof(EndlessLoopCode));
    const auto words = dispatchWords();
    write(memory, Commands, words.data(), words.size() * sizeof(std::uint32_t));
    std::vector<std::uint32_t> fill(OutputBytes / 4u, Fill);
    fill[0] = OutputBytes;
    write(memory, Output, fill.data(), OutputBytes);

    AgcDriver::FrameCaptureWriter writer(path);
    writer.WriteRange(GuestBase, memory.size(), AgcDriver::FrameRangeKind::Watched, 0, 7);
    const auto snapshot = writer.WriteSnapshot(GuestBase, memory);
    std::uint64_t ordinal = 0;
    std::uint64_t windowCalls = 0;
    const auto emit = [&](AgcDriver::FrameCall call) {
        call.ordinal = ++ordinal;
        call.timeNs = ordinal * 1000u;
        call.thread = 1;
        writer.WriteCall(call);
    };
    const auto windowed = [&](AgcDriver::FrameCall call) {
        emit(std::move(call));
        ++windowCalls;
    };
    emit({.kind = FrameCallKind::RegisterShader, .address = ShaderHeader});
    emit({.kind = FrameCallKind::RegisterVideoOutput, .values = {7}});
    emit({.kind = FrameCallKind::DisplayBuffer, .address = Display, .values = {0, 0x8000000022000000ull, 64, 4, 0, 0, 0, 0, 0}});
    emit({.kind = FrameCallKind::FrameStart, .values = {1}});
    windowed({.kind = FrameCallKind::Submit, .address = Commands, .size = words.size()});
    windowed({.kind = FrameCallKind::Suspend});
    windowed({.kind = FrameCallKind::Flip, .accepted = 1, .cpuFlip = true, .values = {7, UINT64_MAX, 1, 0}});
    emit({.kind = FrameCallKind::End, .accepted = 1});
    writer.Finish("{\"magic\":\"aps5-frame-capture 1\",\"arena_base\":65536,\"arena_bytes\":1082331693056,"
                  "\"start_boundary\":1,\"frames\":1,\"calls\":" + std::to_string(windowCalls) + ",\"prologue_calls\":3,\"ranges\":1,"
                  "\"snapshot_bytes\":" + std::to_string(snapshot) +
                  ",\"unreadable_bytes\":0,\"host_only_sample_bytes\":0,\"warnings\":[]}\n");
}

std::string readFile(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

std::string quote(const std::filesystem::path& path) { return "\"" + path.string() + "\""; }

struct Replay {
    std::string output;
    std::string log;
    std::vector<std::string> notices;
};

Replay replay(const std::filesystem::path& tool, const std::filesystem::path& directory) {
    std::filesystem::create_directories(directory);
    char address[32];
    std::snprintf(address, sizeof(address), "0x%llx", static_cast<unsigned long long>(Output));
    const auto dump = directory / "output.bin";
    const auto log_path = directory / "replay.log";
    const auto command = quote(tool) + " " + quote(directory.parent_path() / "capture") +
                         " --strict --no-synthesize --repeat 100 --cold-pipelines --frames " + quote(directory / "frames") +
                         " --dump " + address + ":" + std::to_string(OutputBytes) + ":" + quote(dump) + " > " + quote(log_path) +
                         " 2>&1";
    std::fflush(nullptr);
#ifdef _WIN32
    const int status = std::system(('"' + command + '"').c_str());
#else
    const int status = std::system(command.c_str());
#endif
    Replay result;
    result.log = readFile(log_path);
    result.output = readFile(dump);
    if (status != 0 || result.output.size() != OutputBytes) result.output.clear();
    std::size_t at = 0;
    for (std::size_t host = 0; (host = result.log.find("shader accesses went to guest memory", host)) != std::string::npos; ++host) {
        const auto begin = result.log.rfind("; ", host);
        result.notices.push_back(result.log.substr(begin + 2, host - begin - 2));
    }
    while ((at = result.log.find(GuardNotice, at)) != std::string::npos) {
        const auto begin = result.log.rfind('\n', at);
        const auto end = result.log.find('\n', at);
        result.notices.push_back(result.log.substr(begin == std::string::npos ? 0 : begin + 1,
                                                   (end == std::string::npos ? result.log.size() : end) - (begin == std::string::npos ? 0 : begin + 1)));
        at = end == std::string::npos ? result.log.size() : end;
    }
    return result;
}

std::uint32_t word(const std::string& raw, std::uint32_t offset) {
    std::uint32_t value = 0;
    std::memcpy(&value, raw.data() + offset, sizeof(value));
    return value;
}

std::uint64_t MarkedLanes(const std::string& log) {
    const auto at = log.find(GuardNotice);
    if (at == std::string::npos) return 0;
    const auto end = log.find(" guest lanes left a loop", at);
    if (end == std::string::npos) return 0;
    auto begin = end;
    while (begin > at && std::isdigit(static_cast<unsigned char>(log[begin - 1])) != 0) --begin;
    return begin == end ? 0 : std::stoull(log.substr(begin, end - begin));
}

std::uint64_t GuardLimit(const std::string& log) {
    constexpr std::string_view marker = " guest lanes left a loop after ";
    const auto at = log.find(marker);
    if (at == std::string::npos) return 0;
    const auto begin = at + marker.size();
    const auto end = log.find(' ', begin);
    if (end == std::string::npos) return 0;
    return std::stoull(log.substr(begin, end - begin));
}

int failures = 0;

void check(bool condition, const std::string& what) {
    if (condition) return;
    if (++failures <= 24) std::cerr << "FAILED: " << what << '\n';
}

}

int main(int argc, char** argv) {
    try {
        // Also exercise the KYTY_DIAG_COUNT_WORD read path: the fault manager must
        // arm and drain the hack-mark buffer even when no draw/dispatch did.
#ifdef _WIN32
        _putenv_s("KYTY_DIAG_COUNT_WORD", "1");
#else
        setenv("KYTY_DIAG_COUNT_WORD", "1", 1);
#endif
        if (argc != 2 && !(argc == 4 && std::string(argv[2]) == "--reference")) {
            throw std::runtime_error("usage: kyty_shim_loop_guard_marks_tests <agc_frame_replay> [--reference <agc_frame_replay>]");
        }
        const auto root = std::filesystem::temp_directory_path() /
                          ("kyty-loop-guard-marks-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(root);
        makeCapture(root / "capture");
        const auto current = replay(argv[1], root / "current");
        if (current.output.empty()) {
            const bool vulkanRequired = std::getenv("ANYPS5_REQUIRE_VULKAN") != nullptr;
            std::cerr << "replay did not complete" << (vulkanRequired ? "" : "; skipping (no usable Vulkan device?)") << '\n';
            std::cerr << current.log.substr(current.log.size() > 4000 ? current.log.size() - 4000 : 0) << '\n';
            return vulkanRequired ? 1 : 77;
        }
        constexpr std::uint32_t Left = (1u << 20u) + OutputBytes;
        for (std::uint32_t lane = 0; lane < Threads; ++lane) {
            const auto got = word(current.output, ElementBase + 4u * lane);
            const auto want = lane < 64u ? Left + 1u : Left;
            check(got == want, "lane " + std::to_string(lane) + " left the endless loop on its exit path after 2^20 iterations (" +
                                   std::to_string(got) + ")");
        }
        const auto marked = MarkedLanes(current.log);
        check(marked == std::uint64_t {Threads} * MarkFrames,
              "the loop guard marks of both exit paths reached the host (" + std::to_string(marked) + " lanes)");
        check(GuardLimit(current.log) == std::uint64_t {1u << 20u},
              "the guard notice names the configured limit, not the old hard-coded text (" +
                  std::to_string(GuardLimit(current.log)) + ")");
        check(current.log.find("KYTY_DIAG_COUNT_WORD drain: periodic mark read started") != std::string::npos,
              "the count-word diagnostic armed the periodic hack-mark drain");
        for (const auto& notice: current.notices) std::cout << notice << '\n';
        if (argc == 4) {
            const auto reference = replay(argv[3], root / "reference");
            check(!reference.output.empty(), "the reference replay completed");
            check(reference.output == current.output, "the output differs from the reference");
            check(MarkedLanes(reference.log) == marked, "the marked lanes differ from the reference (" + std::to_string(MarkedLanes(reference.log)) + ")");
            check(reference.notices == current.notices, "the loop guard and guest access counts differ from the reference");
            for (const auto& notice: reference.notices) std::cout << "reference: " << notice << '\n';
        }
        if (failures != 0) {
            std::cerr << failures << " failure(s); artifacts in " << root << '\n';
            return 1;
        }
        if (std::getenv("APS5_REPLAY_KEEP_ARTIFACTS") == nullptr) std::filesystem::remove_all(root);
        std::cout << "kyty_shim_loop_guard_marks: ok\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
