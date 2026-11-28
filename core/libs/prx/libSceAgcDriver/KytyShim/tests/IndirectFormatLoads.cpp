#include "prx/libSceAgcDriver/Execution/include/FrameCapture.hpp"

#include <array>
#include <chrono>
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
#include <vector>

namespace {

constexpr std::uint64_t GuestBase     = 0x202000000;
constexpr std::uint64_t FormatHeader  = GuestBase + 0x100;
constexpr std::uint64_t AddressHeader = GuestBase + 0x400;
constexpr std::uint64_t FormatCode    = GuestBase + 0x800;
constexpr std::uint64_t AddressCode   = GuestBase + 0xc00;
constexpr std::uint64_t Commands      = GuestBase + 0x1000;
constexpr std::uint64_t Inputs        = GuestBase + 0x10000;
constexpr std::uint64_t Outputs       = GuestBase + 0x110000;
constexpr std::uint64_t Table         = GuestBase + 0x190000;
constexpr std::uint64_t AddressOutput = GuestBase + 0x190400;
constexpr std::uint64_t Data          = GuestBase + 0x191000;
constexpr std::uint64_t Display       = GuestBase + 0x1a0000;
constexpr std::uint64_t GuestBytes    = 0x1b0000;
constexpr std::uint64_t MappedEnd     = GuestBase + GuestBytes;
constexpr std::uint64_t DumpBytes     = AddressOutput + 0x200 - Outputs;
constexpr std::uint32_t InputBytes    = 0x1000;
constexpr std::uint32_t OutputBytes   = 0x800;
constexpr std::uint32_t ElementBase   = 0x100;
constexpr std::uint32_t Formats       = 128;
constexpr std::uint32_t Dispatches    = 2 * Formats;
constexpr std::uint32_t Lanes         = 64;
constexpr std::uint32_t InBoundsLanes = 48;
constexpr std::uint32_t Fill          = 0xdeadbeefu;
constexpr std::uint32_t Marker        = 0xa1b2c3d4u;
constexpr std::uint32_t Wave64Dispatch = 0x41;
constexpr std::uint32_t Format32x4UInt = 75;
constexpr std::array<std::uint32_t, 2> Swizzles {0xfacu, 0x847u};

constexpr std::array<std::uint32_t, 18> FormatLoadCode {
    0xbe840300u, 0xbe850301u, 0xbe880302u, 0xbe890303u, 0xf4040180u, 0xfa000000u, 0xf4000281u, 0xfa000000u, 0xbe8b03ffu,
    0x31014facu, 0xbf8cc07fu, 0x34020084u, 0xe00c1100u, 0x80010201u, 0xbf8c3f70u, 0xe0781100u, 0x80020201u, 0xbf810000u,
};

constexpr std::array<std::uint32_t, 17> AddressLoadCode {
    0xbe880302u, 0xbe890303u, 0xf4000281u, 0xfa000000u, 0xbe8b03ffu, 0x31014facu, 0x34020083u, 0xdc348000u, 0x02000001u,
    0xbf8c3f70u, 0xdc308000u, 0x047d0002u, 0x340a0082u, 0xbf8c0070u, 0xe0701100u, 0x80020405u, 0xbf810000u,
};

constexpr std::array<std::uint32_t, 40> Limits {
    0x00000000u, 0xffffffffu, 0x80000000u, 0x7fffffffu, 0x7f7f7f7fu, 0x80808080u, 0x81818181u, 0x017f7f81u,
    0x7fff8000u, 0x80017fffu, 0x80008001u, 0xfffffffeu, 0xff80ff80u, 0x00008000u, 0x7c00fc00u, 0x7e00fe00u,
    0x00010001u, 0x03ff83ffu, 0x3c00bc00u, 0x7bff7bffu, 0xf80f07c0u | (0x3e0u << 22u), 0x0000083fu | (0x01fu << 22u),
    0x400u | (0x3c0u << 11u) | (0x1e0u << 22u), 0x7c1u | (0x7c0u << 11u) | (0x3e1u << 22u), 0xc0000000u, 0x3ff003ffu,
    0x200801ffu, 0x40100401u, 0x00ff00ffu, 0xff00ff00u, 0x3f800000u, 0xbf800000u, 0x7f800000u, 0xff800000u,
    0x7fc00000u, 0x00000001u, 0x807fffffu, 0x0000ffffu, 0xffff0000u, 0x55aa55aau,
};

std::uint32_t InputWord(std::uint32_t lane, std::uint32_t word) {
    const auto index = lane * 4u + word;
    if (index < Limits.size()) return Limits[index];
    std::uint32_t x = 0x9e3779b9u * (index + 1u);
    x ^= x << 13u;
    x ^= x >> 17u;
    x ^= x << 5u;
    return x;
}

std::uint64_t InputBuffer(std::uint32_t dispatch) { return Inputs + std::uint64_t {dispatch} * InputBytes; }
std::uint64_t OutputBuffer(std::uint32_t dispatch) { return Outputs + std::uint64_t {dispatch} * OutputBytes; }

std::array<std::uint64_t, Lanes> Addresses() {
    std::array<std::uint64_t, Lanes> addresses {};
    for (std::uint32_t lane = 0; lane < Lanes; ++lane) addresses[lane] = Data + 4u * (lane % 32u);
    addresses[8]  = 0;
    addresses[9]  = MappedEnd;
    addresses[10] = MappedEnd + 0x10000u;
    addresses[11] = 0x00007fffffff0000ull;
    addresses[12] = 0xffff800000001000ull;
    addresses[13] = MappedEnd - 2u;
    addresses[14] = 0x1000u;
    return addresses;
}

std::uint32_t DataWord(std::uint32_t index) { return 0x13579bdfu ^ (index * 0x01010101u); }

void append(std::vector<std::uint32_t>& words, std::uint32_t opcode, std::initializer_list<std::uint32_t> payload) {
    words.push_back(0xc0000000u | (static_cast<std::uint32_t>(payload.size() - 1) << 16u) | (opcode << 8u));
    words.insert(words.end(), payload);
}

std::uint32_t low(std::uint64_t address) { return static_cast<std::uint32_t>(address); }
std::uint32_t high(std::uint64_t address) { return static_cast<std::uint32_t>(address >> 32u); }

std::vector<std::uint32_t> dispatchWords() {
    std::vector<std::uint32_t> words;
    append(words, 0x76, {0x20c, static_cast<std::uint32_t>(FormatCode >> 8u), static_cast<std::uint32_t>(FormatCode >> 40u)});
    append(words, 0x76, {0x212, 0u});
    append(words, 0x76, {0x213, (4u << 1u) | (1u << 7u)});
    append(words, 0x76, {0x207, Lanes, 1u, 1u});
    for (std::uint32_t dispatch = 0; dispatch < Dispatches; ++dispatch) {
        append(words, 0x76, {0x240, low(InputBuffer(dispatch)), high(InputBuffer(dispatch)), low(OutputBuffer(dispatch)),
                             high(OutputBuffer(dispatch))});
        append(words, 0x15, {1u, 1u, 1u, Wave64Dispatch});
    }
    append(words, 0x76, {0x20c, static_cast<std::uint32_t>(AddressCode >> 8u), static_cast<std::uint32_t>(AddressCode >> 40u)});
    append(words, 0x76, {0x240, low(Table), high(Table), low(AddressOutput), high(AddressOutput)});
    append(words, 0x15, {1u, 1u, 1u, Wave64Dispatch});
    return words;
}

void write(std::span<std::byte> memory, std::uint64_t address, const void* data, std::size_t bytes) {
    const auto offset = address - GuestBase;
    if (offset > memory.size() || bytes > memory.size() - offset) throw std::runtime_error("fixture memory write past the guest mapping");
    std::memcpy(memory.data() + offset, data, bytes);
}

void writeWord(std::span<std::byte> memory, std::uint64_t address, std::uint32_t value) { write(memory, address, &value, sizeof(value)); }

template <std::size_t Words>
void writeShader(std::span<std::byte> memory, std::uint64_t header_address, std::uint64_t code_address,
                 const std::array<std::uint32_t, Words>& code) {
    struct Header {
        Shader shader{};
        ShaderUserData user{};
    };
    Header header{};
    header.shader.file_header = 0x34333231;
    header.shader.version = 0x18;
    header.shader.header_size = sizeof(Header);
    header.shader.shader_size = static_cast<std::uint32_t>(sizeof(code));
    header.shader.code = reinterpret_cast<const void*>(code_address);
    header.shader.type = 0;
    header.shader.user_data = reinterpret_cast<ShaderUserData*>(header_address + offsetof(Header, user));
    write(memory, header_address, &header, sizeof(header));
    write(memory, code_address, code.data(), sizeof(code));
}

void makeCapture(const std::filesystem::path& path) {
    using AgcDriver::FrameCallKind;
    auto memory = std::vector<std::byte>(GuestBytes);
    writeShader(memory, FormatHeader, FormatCode, FormatLoadCode);
    writeShader(memory, AddressHeader, AddressCode, AddressLoadCode);
    const auto words = dispatchWords();
    write(memory, Commands, words.data(), words.size() * sizeof(std::uint32_t));
    for (std::uint32_t dispatch = 0; dispatch < Dispatches; ++dispatch) {
        const auto input = InputBuffer(dispatch);
        const auto swizzle = dispatch / Formats;
        const auto format = dispatch % Formats;
        writeWord(memory, input, swizzle == 0 ? ElementBase + Lanes * 16u : ElementBase + InBoundsLanes * 16u);
        writeWord(memory, input + 4u, 0x31000000u | (format << 12u) | Swizzles[swizzle]);
        for (std::uint32_t lane = 0; lane < Lanes; ++lane) {
            for (std::uint32_t word = 0; word < 4u; ++word) {
                writeWord(memory, input + ElementBase + lane * 16u + word * 4u, InputWord(lane, word));
            }
        }
        const auto output = OutputBuffer(dispatch);
        for (std::uint32_t at = 0; at < OutputBytes; at += 4u) writeWord(memory, output + at, Fill);
        writeWord(memory, output, OutputBytes);
    }
    const auto addresses = Addresses();
    write(memory, Table, addresses.data(), sizeof(addresses));
    for (std::uint32_t at = 0; at < 0x200u; at += 4u) writeWord(memory, AddressOutput + at, Fill);
    writeWord(memory, AddressOutput, 0x200u);
    for (std::uint32_t index = 0; index < 32u; ++index) writeWord(memory, Data + 4u * index, DataWord(index));
    writeWord(memory, MappedEnd - 4u, Marker);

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
    emit({.kind = FrameCallKind::RegisterShader, .address = FormatHeader});
    emit({.kind = FrameCallKind::RegisterShader, .address = AddressHeader});
    emit({.kind = FrameCallKind::RegisterVideoOutput, .values = {7}});
    emit({.kind = FrameCallKind::DisplayBuffer, .address = Display, .values = {0, 0x8000000022000000ull, 64, 4, 0, 0, 0, 0, 0}});
    emit({.kind = FrameCallKind::FrameStart, .values = {1}});
    windowed({.kind = FrameCallKind::Submit, .address = Commands, .size = words.size()});
    windowed({.kind = FrameCallKind::Flip, .accepted = 1, .cpuFlip = true, .values = {7, UINT64_MAX, 1, 0}});
    emit({.kind = FrameCallKind::End, .accepted = 1});
    writer.Finish("{\"magic\":\"aps5-frame-capture 1\",\"arena_base\":65536,\"arena_bytes\":1082331693056,"
                  "\"start_boundary\":1,\"frames\":1,\"calls\":" + std::to_string(windowCalls) + ",\"prologue_calls\":4,\"ranges\":1,"
                  "\"snapshot_bytes\":" + std::to_string(snapshot) +
                  ",\"unreadable_bytes\":0,\"host_only_sample_bytes\":0,\"warnings\":[]}\n");
}

std::string readFile(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

std::string quote(const std::filesystem::path& path) { return "\"" + path.string() + "\""; }

std::string replay(const std::filesystem::path& tool, const std::filesystem::path& directory, std::string& log) {
    std::filesystem::create_directories(directory);
    char address[32];
    std::snprintf(address, sizeof(address), "0x%llx", static_cast<unsigned long long>(Outputs));
    const auto dump = directory / "output.bin";
    const auto log_path = directory / "replay.log";
    const auto command = quote(tool) + " " + quote(directory.parent_path() / "capture") +
                         " --strict --no-synthesize --repeat 1 --cold-pipelines --frames " + quote(directory / "frames") +
                         " --dump " + address + ":" + std::to_string(DumpBytes) + ":" + quote(dump) + " > " + quote(log_path) +
                         " 2>&1";
    std::fflush(nullptr);
#ifdef _WIN32
    const int status = std::system(('"' + command + '"').c_str());
#else
    const int status = std::system(command.c_str());
#endif
    log = readFile(log_path);
    auto raw = readFile(dump);
    if (status != 0 || raw.size() != DumpBytes) raw.clear();
    return raw;
}

std::uint32_t word(const std::string& raw, std::uint64_t address) {
    std::uint32_t value = 0;
    std::memcpy(&value, raw.data() + (address - Outputs), sizeof(value));
    return value;
}

int failures = 0;

void check(bool condition, const std::string& what) {
    if (condition) return;
    if (++failures <= 24) std::cerr << "FAILED: " << what << '\n';
}

void checkStandalone(const std::string& raw) {
    for (std::uint32_t swizzle = 0; swizzle < 2u; ++swizzle) {
        const auto out = OutputBuffer(swizzle * Formats + Format32x4UInt);
        for (std::uint32_t lane = 0; lane < Lanes; ++lane) {
            const auto at = out + ElementBase + lane * 16u;
            const auto name = "32_32_32_32_UINT swizzle " + std::to_string(swizzle) + " lane " + std::to_string(lane);
            if (swizzle == 0) {
                for (std::uint32_t k = 0; k < 4u; ++k) check(word(raw, at + 4u * k) == InputWord(lane, k), name + " component " + std::to_string(k));
                continue;
            }
            const bool inside = lane < InBoundsLanes;
            check(word(raw, at) == (inside ? InputWord(lane, 3) : 0u), name + " x reads w");
            check(word(raw, at + 4u) == 0u, name + " y is zero");
            check(word(raw, at + 8u) == 1u, name + " z is one");
            check(word(raw, at + 12u) == (inside ? InputWord(lane, 0) : 0u), name + " w reads x");
        }
    }
    std::uint32_t written = 0;
    for (std::uint32_t dispatch = 0; dispatch < Dispatches; ++dispatch) {
        written += word(raw, OutputBuffer(dispatch) + ElementBase) != Fill ? 1u : 0u;
    }
    check(written == Dispatches, "every format dispatch wrote its output (" + std::to_string(written) + " of " +
                                     std::to_string(Dispatches) + ")");
    const auto addresses = Addresses();
    for (std::uint32_t lane = 0; lane < Lanes; ++lane) {
        const auto got = word(raw, AddressOutput + ElementBase + 4u * lane);
        std::uint32_t want = DataWord(lane % 32u);
        if (lane >= 8u && lane <= 14u) want = 0u;
        if (lane == 13u) want = Marker >> 16u;
        char line[160];
        std::snprintf(line, sizeof(line), "read of 0x%016llx: 0x%08x, expected 0x%08x",
                      static_cast<unsigned long long>(addresses[lane]), got, want);
        check(got == want, line);
    }
}

}

int main(int argc, char** argv) {
    try {
        if (argc != 2 && !(argc == 4 && std::string(argv[2]) == "--reference")) {
            throw std::runtime_error("usage: kyty_shim_indirect_format_loads_tests <agc_frame_replay> [--reference <agc_frame_replay>]");
        }
        const std::filesystem::path tool = argv[1];
        const auto root = std::filesystem::temp_directory_path() /
                          ("kyty-indirect-format-loads-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(root);
        makeCapture(root / "capture");
        std::string log;
        const auto raw = replay(tool, root / "current", log);
        if (raw.empty()) {
            const bool vulkanRequired = std::getenv("ANYPS5_REQUIRE_VULKAN") != nullptr;
            std::cerr << "replay did not complete" << (vulkanRequired ? "" : "; skipping (no usable Vulkan device?)") << '\n';
            std::cerr << log.substr(log.size() > 4000 ? log.size() - 4000 : 0) << '\n';
            return vulkanRequired ? 1 : 77;
        }
        checkStandalone(raw);
        if (argc == 4) {
            std::string reference_log;
            const auto reference = replay(argv[3], root / "reference", reference_log);
            check(!reference.empty(), "the reference replay completed");
            if (!reference.empty()) {
                std::uint32_t differing = 0;
                for (std::uint32_t dispatch = 0; dispatch < Dispatches; ++dispatch) {
                    const auto at = OutputBuffer(dispatch) - Outputs;
                    if (raw.compare(at, OutputBytes, reference, at, OutputBytes) != 0) {
                        ++differing;
                        check(false, "format " + std::to_string(dispatch % Formats) + " swizzle " + std::to_string(dispatch / Formats) +
                                         " differs from the reference");
                    }
                }
                const auto at = AddressOutput - Outputs;
                check(raw.compare(at, 0x200, reference, at, 0x200) == 0, "the address reads differ from the reference");
                std::cout << "reference: " << Dispatches - differing << " of " << Dispatches << " format dispatches identical\n";
            }
        }
        if (failures != 0) {
            std::cerr << failures << " failure(s); artifacts in " << root << '\n';
            return 1;
        }
        if (std::getenv("APS5_REPLAY_KEEP_ARTIFACTS") == nullptr) std::filesystem::remove_all(root);
        std::cout << "kyty_shim_indirect_format_loads: ok\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
