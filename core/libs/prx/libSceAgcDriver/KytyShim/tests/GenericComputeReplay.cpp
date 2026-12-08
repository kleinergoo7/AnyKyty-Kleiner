#include "prx/libSceAgcDriver/Execution/include/FrameCapture.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <map>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr std::uint64_t GuestBase = 0x200800000;
constexpr std::uint64_t Block = 0x10000;
constexpr std::uint64_t Header = GuestBase + 0x100;
constexpr std::uint64_t Code = GuestBase + 0x800;
constexpr std::uint64_t Commands = GuestBase + 0x8000;
constexpr std::uint64_t Tables = GuestBase + 0x9000;
constexpr std::uint64_t Textures = GuestBase + Block;
constexpr std::uint64_t Output = GuestBase + 2 * Block;
constexpr std::uint64_t GuestBytes = 3 * Block;
constexpr std::uint32_t Lanes = 64;
constexpr std::uint32_t RowBytes = Lanes * 16u;
constexpr std::uint32_t Width = 64;
constexpr std::uint32_t Format8888 = 56;
constexpr std::uint32_t Format32UInt = 20;
constexpr std::uint32_t Fill = 0xdeadbeefu;
constexpr std::string_view BuildLine = "[kyty-variant] build stage=CS";
constexpr std::string_view ServeLine = "[kyty-variant] serve stage=CS";
constexpr std::string_view WidenLine = "[kyty-variant] widen stage=CS";
constexpr std::string_view ReadyLine = "[kyty-variant] ready-pipeline stage=CS module=";
constexpr std::string_view UnservedLine = "[kyty-gpl] unserved compute 0x";

constexpr std::array<std::uint32_t, 31> LoopWords{
    0xf4080600, 0xfa000100, 0x7e080d00, 0x060808f0, 0x100808ff, 0x3c800000, 0x7e0a02f0, 0x340c0084,
    0x7e100280, 0x7e120280, 0x7e140280, 0x7e160280, 0xbe830380, 0xbf0a0203, 0xbf84000d, 0x8f248503,
    0xf40c0200, 0x48000000, 0xbf8cc07f, 0xf09c0f08, 0x00c20004, 0xbf8c3f70, 0x3a100108, 0x3a120309,
    0x3a14050a, 0x3a16070b, 0x80038103, 0xbf82fff1, 0xe0781000, 0x80010806, 0xbf810000,
};

constexpr std::array<std::uint32_t, 7> FormattedWords{
    0x34020082u, 0xe0001000u, 0x80000201u, 0xbf8c0000u, 0xe0701000u, 0x80010201u, 0xbf810000u,
};

enum Texture : std::uint32_t { FloatA, FloatB, UintC };

struct Dispatch {
    std::array<Texture, 3> table;
    std::uint32_t count;
    std::uint32_t stride = 0;
    std::uint32_t bounds = 3;
};

constexpr std::array<Dispatch, 7> Dispatches{{
    {{FloatA, FloatB, FloatA}, 2u},
    {{FloatA, FloatA, FloatA}, 1u},
    {{FloatB, FloatA, FloatA}, 3u},
    {{FloatA, UintC, FloatA}, 2u},
    {{FloatB, FloatB, FloatB}, 3u},
    {{FloatB, UintC, FloatA}, 3u},
    {{FloatA, FloatB, FloatA}, 2u},
}};

constexpr std::array<Dispatch, 2> PreparedDispatches{{
    {{FloatA, FloatB, FloatA}, 2u},
    {{FloatA, UintC, FloatA}, 2u},
}};

constexpr std::uint32_t Rows = 32;
static_assert(Dispatches.size() * RowBytes <= Rows * Width * 4u);

std::uint64_t textureAddress(Texture texture) {
    return Textures + texture * 0x100u;
}

std::array<std::uint32_t, 8> tsharp(Texture texture) {
    const auto base = textureAddress(texture) >> 8u;
    const auto format = texture == UintC ? Format32UInt : Format8888;
    return {static_cast<std::uint32_t>(base),
            static_cast<std::uint32_t>((base >> 32u) & 0xffu) | (format << 20u) | (3u << 30u),
            15u, 0xfacu | (9u << 28u), 0u, 0u, 0u, 0u};
}

std::array<std::uint32_t, 4> output(std::uint32_t row, const Dispatch& dispatch) {
    const auto address = Output + row * RowBytes;
    return {static_cast<std::uint32_t>(address), static_cast<std::uint32_t>((address >> 32u) & 0xffffu) | (dispatch.stride << 16u),
            dispatch.stride ? RowBytes / dispatch.stride : RowBytes,
            0xfacu | (Format32UInt << 12u) | (1u << 24u) | (dispatch.bounds << 28u)};
}

void append(std::vector<std::uint32_t>& words, std::uint32_t opcode, std::initializer_list<std::uint32_t> payload) {
    words.push_back(0xc0000000u | (static_cast<std::uint32_t>(payload.size() - 1) << 16u) | (opcode << 8u));
    words.insert(words.end(), payload);
}

std::vector<std::uint32_t> dispatchWords(std::span<const Dispatch> dispatches, int buffer_format) {
    std::vector<std::uint32_t> words;
    for (std::uint32_t row = 0; row < dispatches.size(); ++row) {
        const auto table = Tables + row * 0x200u;
        const auto target = output(row, dispatches[row]);
        append(words, 0x76, {0x20c, static_cast<std::uint32_t>(Code >> 8u), static_cast<std::uint32_t>(Code >> 40u)});
        append(words, 0x76, {0x212, 0u});
        append(words, 0x76, {0x213, 8u << 1u});
        append(words, 0x76, {0x207, Lanes, 1u, 1u});
        std::array<std::uint32_t, 4> source{
            static_cast<std::uint32_t>(table), static_cast<std::uint32_t>(table >> 32u), dispatches[row].count, 0u};
        if (buffer_format >= 0) {
            const auto address = textureAddress(FloatA);
            source = buffer_format == 0 ? std::array<std::uint32_t, 4>{} :
                std::array<std::uint32_t, 4>{static_cast<std::uint32_t>(address), static_cast<std::uint32_t>(address >> 32u),
                    Lanes * 4u, 0xfacu | (static_cast<std::uint32_t>(buffer_format) << 12u) | (1u << 24u) | (3u << 28u)};
        }
        append(words, 0x76, {0x240, source[0], source[1], source[2], source[3], target[0], target[1], target[2], target[3]});
        append(words, 0x15, {1u, 1u, 1u, 0x41u});
    }
    return words;
}

template <typename T, std::size_t Extent>
void write(std::span<std::byte> memory, std::uint64_t address, std::span<const T, Extent> items) {
    const auto offset = address - GuestBase;
    if (offset > memory.size() || items.size_bytes() > memory.size() - offset) {
        throw std::runtime_error("fixture memory write past the guest mapping");
    }
    std::memcpy(memory.data() + offset, items.data(), items.size_bytes());
}

void writeShader(std::span<std::byte> memory, std::span<const std::uint32_t> code, std::uint64_t header_address = Header,
                 std::uint64_t code_address = Code) {
    struct ShaderHeader {
        Shader shader{};
        ShaderUserData user{};
    };
    ShaderHeader header{};
    header.shader.file_header = 0x34333231;
    header.shader.version = 0x18;
    header.shader.header_size = sizeof(ShaderHeader);
    header.shader.shader_size = static_cast<std::uint32_t>(code.size_bytes());
    header.shader.code = reinterpret_cast<const void*>(code_address);
    header.shader.type = 0;
    header.shader.user_data = reinterpret_cast<ShaderUserData*>(header_address + offsetof(ShaderHeader, user));
    write(memory, header_address, std::span<const ShaderHeader>(&header, 1));
    write(memory, code_address, code);
}

void makeCapture(const std::filesystem::path& path, std::span<const Dispatch> dispatches, int buffer_format = -1) {
    using AgcDriver::FrameCallKind;
    auto memory = std::vector<std::byte>(GuestBytes);
    const auto commands = dispatchWords(dispatches, buffer_format);
    writeShader(memory, buffer_format < 0 ? std::span<const std::uint32_t>(LoopWords) : std::span<const std::uint32_t>(FormattedWords));
    write(memory, Commands, std::span(commands));
    for (std::uint32_t row = 0; row < dispatches.size(); ++row) {
        const std::array<std::uint32_t, 4> sampler{0x12u, 0u, 0u, 0u};
        const auto table = Tables + row * 0x200u;
        for (std::uint32_t entry = 0; entry < dispatches[row].table.size(); ++entry) {
            const auto descriptor = tsharp(dispatches[row].table[entry]);
            write(memory, table + entry * 0x20u, std::span<const std::uint32_t>(descriptor));
        }
        write(memory, table + 0x100u, std::span<const std::uint32_t>(sampler));
    }
    for (std::uint32_t texture = 0; texture < 3u; ++texture) {
        std::vector<std::uint32_t> texels(Lanes);
        for (std::uint32_t lane = 0; lane < Lanes; ++lane) {
            texels[lane] = (0x9e3779b9u * (lane + 1u + texture * 97u)) ^ (0x01234567u << texture);
        }
        write(memory, textureAddress(static_cast<Texture>(texture)), std::span<const std::uint32_t>(texels));
    }
    std::vector<std::uint32_t> filled(Width * Rows, Fill);
    write(memory, Output, std::span<const std::uint32_t>(filled));

    AgcDriver::FrameCaptureWriter writer(path);
    writer.WriteRange(GuestBase, memory.size(), AgcDriver::FrameRangeKind::Watched, 0, 7);
    const auto snapshot = writer.WriteSnapshot(GuestBase, memory);
    std::uint64_t ordinal = 0;
    const auto emit = [&](AgcDriver::FrameCall call) {
        call.ordinal = ++ordinal;
        call.timeNs = ordinal * 1000u;
        call.thread = 1;
        writer.WriteCall(call);
    };
    emit({.kind = FrameCallKind::RegisterShader, .address = Header});
    emit({.kind = FrameCallKind::RegisterVideoOutput, .values = {7}});
    emit({.kind = FrameCallKind::DisplayBuffer, .address = Output,
          .values = {0, 0x8000000022000000ull, Width, Rows, 0, 0, 0, 0, 0}});
    emit({.kind = FrameCallKind::FrameStart, .values = {1}});
    emit({.kind = FrameCallKind::Submit, .address = Commands, .size = commands.size()});
    emit({.kind = FrameCallKind::Flip, .accepted = 1, .cpuFlip = true, .values = {7, UINT64_MAX, 1, 0}});
    emit({.kind = FrameCallKind::End, .accepted = 2});
    writer.Finish("{\"magic\":\"aps5-frame-capture 1\",\"source\":\"synthetic\",\"arena_base\":65536,\"arena_bytes\":1082331693056,"
                  "\"start_boundary\":1,\"frames\":1,\"calls\":2,\"prologue_calls\":3,\"ranges\":1,"
                  "\"snapshot_bytes\":" + std::to_string(snapshot) +
                  ",\"unreadable_bytes\":0,\"host_only_sample_bytes\":0,\"warnings\":[]}\n");
}

constexpr std::array<std::uint32_t, 8> DirectSample{0x7e0002f0u, 0x7e0202f0u, 0xf0800f08u, 0x00600200u,
                                                    0xbf8c3f70u, 0xe0780000u, 0x80020200u, 0xbf810000u};
constexpr std::array<std::uint32_t, 8> DirectLoad{0x7e000280u, 0x7e020280u, 0xf0001f08u, 0x00000200u,
                                                  0xbf8c3f70u, 0xe0780000u, 0x80020200u, 0xbf810000u};
constexpr std::array<std::uint32_t, 8> DirectCopy{0x7e000280u, 0x7e020280u, 0xf0001f08u, 0x00000200u,
                                                  0xbf8c3f70u, 0xf0201f08u, 0x00020200u, 0xbf810000u};

constexpr std::uint64_t ReadbackHeader = GuestBase + 0x500;
constexpr std::uint64_t ReadbackCode   = GuestBase + 0x2000;

void appendDirectDispatch(std::vector<std::uint32_t>& commands, std::uint64_t code, const std::array<std::uint32_t, 16>& user) {
    append(commands, 0x76, {0x20c, static_cast<std::uint32_t>(code >> 8u), static_cast<std::uint32_t>(code >> 40u)});
    append(commands, 0x76, {0x212, 0u});
    append(commands, 0x76, {0x213, 16u << 1u});
    append(commands, 0x76, {0x207, Lanes, 1u, 1u});
    commands.push_back(0xc0000000u | (16u << 16u) | (0x76u << 8u));
    commands.push_back(0x240);
    commands.insert(commands.end(), user.begin(), user.end());
    append(commands, 0x15, {1u, 1u, 1u, 0x41u});
}

std::uint64_t fnvHash(std::span<const std::uint32_t> words) {
    std::uint64_t hash = 0xcbf29ce484222325ull;
    for (const auto word : words) {
        auto value = word;
        for (int byte = 0; byte < 4; ++byte) {
            hash ^= value & 0xffu;
            hash *= 0x100000001b3ull;
            value >>= 8u;
        }
    }
    return hash;
}

void makeDirectCapture(const std::filesystem::path& path, std::span<const std::uint32_t> code,
                       const std::array<std::uint32_t, 16>& user, std::span<const std::uint32_t> readback = {},
                       const std::array<std::uint32_t, 16>& readback_user = {}, bool shaderRecords = false,
                       std::uint32_t textureSalt = 0) {
    using AgcDriver::FrameCallKind;
    auto memory = std::vector<std::byte>(GuestBytes);
    std::vector<std::uint32_t> commands;
    appendDirectDispatch(commands, Code, user);
    if (!readback.empty()) appendDirectDispatch(commands, ReadbackCode, readback_user);
    writeShader(memory, code);
    if (!readback.empty()) writeShader(memory, readback, ReadbackHeader, ReadbackCode);
    write(memory, Commands, std::span<const std::uint32_t>(commands));
    for (std::uint32_t texture = 0; texture < 3u; ++texture) {
        std::vector<std::uint32_t> texels(Lanes);
        for (std::uint32_t lane = 0; lane < Lanes; ++lane) {
            texels[lane] = ((0x9e3779b9u * (lane + 1u + texture * 97u)) ^ (0x01234567u << texture)) ^ textureSalt;
        }
        write(memory, textureAddress(static_cast<Texture>(texture)), std::span<const std::uint32_t>(texels));
    }
    std::vector<std::uint32_t> filled(Width * Rows, Fill);
    write(memory, Output, std::span<const std::uint32_t>(filled));
    AgcDriver::FrameCaptureWriter writer(path);
    writer.WriteRange(GuestBase, memory.size(), AgcDriver::FrameRangeKind::Watched, 0, 7);
    const auto snapshot = writer.WriteSnapshot(GuestBase, memory);
    std::uint64_t ordinal = 0;
    const auto emit = [&](AgcDriver::FrameCall call) {
        call.ordinal = ++ordinal;
        call.timeNs = ordinal * 1000u;
        call.thread = 1;
        writer.WriteCall(call);
    };
    emit({.kind = FrameCallKind::RegisterShader, .address = Header});
    if (!readback.empty()) emit({.kind = FrameCallKind::RegisterShader, .address = ReadbackHeader});
    emit({.kind = FrameCallKind::RegisterVideoOutput, .values = {7}});
    emit({.kind = FrameCallKind::DisplayBuffer, .address = Output,
          .values = {0, 0x8000000022000000ull, Width, Rows, 0, 0, 0, 0, 0}});
    emit({.kind = FrameCallKind::FrameStart, .values = {1}});
    emit({.kind = FrameCallKind::Submit, .address = Commands, .size = commands.size()});
    emit({.kind = FrameCallKind::Flip, .accepted = 1, .cpuFlip = true, .values = {7, UINT64_MAX, 1, 0}});
    emit({.kind = FrameCallKind::End, .accepted = 2});
    if (shaderRecords) {
        const auto hash = fnvHash(code);
        emit({.kind = FrameCallKind::PipelineKey, .values = {0, hash, 0, 64, 64, 0}});
        std::vector<ShaderRegister> registers;
        for (std::uint32_t word = 0; word < 4; ++word) registers.push_back({word, user[8 + word]});
        for (std::uint32_t word = 0; word < 8; ++word) registers.push_back({(1u << 28u) | word, user[word]});
        emit({.kind = FrameCallKind::DescriptorState, .values = {2}, .context = registers});
        emit({.kind = FrameCallKind::ResourceState, .values = {1, Output, 64}});
        emit({.kind = FrameCallKind::SyncState, .values = {0, 1, hash}});
        std::vector<ShaderRegister> ranges;
        for (std::uint32_t word = 0; word < 4; ++word) ranges.push_back({word, user[8 + word]});
        emit({.kind = FrameCallKind::ShaderCapture,
              .values = {1, 0, hash, 0, 64, 64, 0, 1, 1, 1, 64, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 2, 1, 0, 0, 0},
              .context = registers,
              .primitive = ranges});
    }
    const auto prologue = readback.empty() ? 3 : 4;
    writer.Finish("{\"magic\":\"aps5-frame-capture 1\",\"source\":\"synthetic\",\"arena_base\":65536,\"arena_bytes\":1082331693056,"
                  "\"start_boundary\":1,\"frames\":1,\"calls\":2,\"prologue_calls\":" + std::to_string(prologue) +
                  ",\"ranges\":1,\"snapshot_bytes\":" + std::to_string(snapshot) +
                  ",\"unreadable_bytes\":0,\"host_only_sample_bytes\":0,\"warnings\":[]}\n");
}

int directCaptures(const std::filesystem::path& root) {
    const auto buffer = std::array<std::uint32_t, 4>{static_cast<std::uint32_t>(Output), static_cast<std::uint32_t>(Output >> 32u),
                                                     16u, 0xfacu | (Format32UInt << 12u) | (1u << 24u) | (3u << 28u)};
    const auto target = [](std::uint32_t swizzle) {
        const auto base = (Textures + 0x800u) >> 8u;
        return std::array<std::uint32_t, 8>{static_cast<std::uint32_t>(base),
                                            static_cast<std::uint32_t>((base >> 32u) & 0xffu) | (Format8888 << 20u) | (3u << 30u),
                                            15u, swizzle | (9u << 28u), 0u, 0u, 0u, 0u};
    };
    const auto user = [](std::span<const std::uint32_t> first, std::span<const std::uint32_t> second,
                         std::span<const std::uint32_t> third) {
        std::array<std::uint32_t, 16> words{};
        std::ranges::copy(first, words.begin());
        std::ranges::copy(second, words.begin() + 8);
        std::ranges::copy(third, words.begin() + 12);
        return words;
    };
    const std::array<std::uint32_t, 4> sampler{0x12u, 0u, 0u, 0u};
    const auto float_a = tsharp(FloatA);
    const auto uint_c  = tsharp(UintC);
    const auto bgra    = target(6u | (5u << 3u) | (4u << 6u) | (7u << 9u));
    makeDirectCapture(root / "sample-float", DirectSample, user(float_a, buffer, sampler));
    makeDirectCapture(root / "load-uint", DirectLoad, user(uint_c, buffer, {}));
    const auto plain = target(0xfacu);
    makeDirectCapture(root / "copy-bgra", DirectCopy, user(float_a, std::span(bgra).first(4), std::span(bgra).subspan(4, 4)),
                      DirectLoad, user(plain, buffer, {}));
    std::cout << "direct image captures written to " << root << '\n';
    return 0;
}

std::string readFile(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

void writeFile(const std::filesystem::path& path, std::string_view contents) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream << contents;
    if (!stream) throw std::runtime_error("could not write synthetic cache file");
}

std::map<std::string, std::string> cacheFiles(const std::filesystem::path& directory) {
    std::map<std::string, std::string> files;
    for (const auto& entry : std::filesystem::directory_iterator(directory)) {
        const auto name = entry.path().filename().string();
        if (entry.is_regular_file()) files.emplace(name, readFile(entry.path()));
        if (name.ends_with(".compute-v1") && entry.is_directory()) {
            for (const auto& binary : std::filesystem::directory_iterator(entry.path())) {
                if (binary.is_regular_file()) files.emplace(name + "/" + binary.path().filename().string(), readFile(binary.path()));
            }
        }
    }
    return files;
}

std::string quote(const std::filesystem::path& path) {
    return "\"" + path.string() + "\"";
}

void setVariable(const char* name, const char* value) {
#if defined(_WIN32)
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

struct Replay {
    bool completed = false;
    int status = 0;
    std::string log;
    std::string frame;
    std::string dump;
};

Replay replay(const std::filesystem::path& tool, const std::filesystem::path& root, const char* name,
              const char* generic) {
    const auto directory = root / name;
    std::filesystem::create_directories(directory);
    makeCapture(directory / "capture", Dispatches);
    const auto log = directory / "replay.log";
    const auto frames = directory / "frames";
    setVariable("KYTY_GENERIC_COMPUTE_VARIANT", generic);
    const auto command = quote(tool) + " " + quote(directory / "capture") +
                         " --strict --no-synthesize --repeat 1 --cold-pipelines --frames " + quote(frames) + " > " +
                         quote(log) + " 2>&1";
    std::fflush(nullptr);
#ifdef _WIN32
    const int status = std::system(('"' + command + '"').c_str());
#else
    const int status = std::system(command.c_str());
#endif
    Replay result;
    result.status = status;
    result.log = readFile(log);
    result.frame = readFile(frames / "replay-0.bmp");
    result.completed = status == 0 && !result.frame.empty();
    return result;
}

Replay preparedReplay(const std::filesystem::path& tool, const std::filesystem::path& root,
                      const char* scenario, const char* phase, std::span<const Dispatch> dispatches,
                      bool wait_manifest, bool cold_pipelines = true, int buffer_format = -1) {
    const auto directory = root / scenario;
    const auto run = directory / phase;
    std::filesystem::create_directories(directory / "app0" / "sce_sys");
    std::filesystem::create_directories(run);
    {
        std::ofstream param(directory / "app0" / "sce_sys" / "param.json", std::ios::binary | std::ios::trunc);
        param << "{\"titleId\":\"PREP00001\",\"appVersion\":\"01.00\"}\n";
        if (!param) throw std::runtime_error("could not write synthetic title metadata");
    }
    makeCapture(run / "capture", dispatches, buffer_format);
    const auto log = run / "replay.log";
    const auto frames = run / "frames";
    const auto dump = run / "output.bin";
    const auto command = quote(tool) + " " + quote(run / "capture") +
                         " --strict --no-synthesize --repeat 1" +
                         (cold_pipelines ? " --cold-pipelines" : "") +
                         (wait_manifest ? " --wait-manifest" : "") + " --frames " + quote(frames) +
                         " --dump \"" + std::to_string(Output) + ":" +
                         std::to_string(Width * Rows * 4u) + ":" + dump.string() + "\"" +
                         " > " + quote(log) + " 2>&1";
    const auto previous = std::filesystem::current_path();
    std::filesystem::current_path(directory);
    std::fflush(nullptr);
#ifdef _WIN32
    const int status = std::system(('"' + command + '"').c_str());
#else
    const int status = std::system(command.c_str());
#endif
    std::filesystem::current_path(previous);
    Replay result;
    result.status = status;
    result.log = readFile(log);
    result.frame = readFile(frames / "replay-0.bmp");
    result.dump = readFile(dump);
    result.completed = status == 0 && !result.frame.empty() && result.dump.size() == Width * Rows * 4u;
    return result;
}

std::size_t count(const std::string& text, std::string_view line) {
    std::size_t found = 0;
    for (auto at = text.find(line); at != std::string::npos; at = text.find(line, at + line.size())) ++found;
    return found;
}

bool vulkanUnavailable(const Replay& result) {
    if (result.status == 0) return false;
    constexpr std::array<std::string_view, 6> diagnostics{
        "Could not find suitable device:",
        "kyty presentation: the Vulkan loader offers no window surface extension",
        "Unable to find a compatible Vulkan Driver",
        "Could not load Vulkan",
        " is required, but loader supports only ",
        "cannot run on this GPU"};
    return std::ranges::any_of(diagnostics, [&result](std::string_view diagnostic) {
        return result.log.find(diagnostic) != std::string::npos;
    });
}

std::vector<std::string_view> readyPipelineIds(const std::string& log) {
    std::vector<std::string_view> ids;
    const std::string_view text(log);
    for (auto at = text.find(ReadyLine); at != std::string_view::npos;
         at = text.find(ReadyLine, at + ReadyLine.size())) {
        const auto start = at + ReadyLine.size();
        if (text.size() - start < 16) return {};
        ids.push_back(text.substr(start, 16));
    }
    return ids;
}

void printTail(const std::string& log) {
    constexpr std::size_t TailBytes = 4000;
    std::cerr << (log.size() > TailBytes ? log.substr(log.size() - TailBytes) : log) << '\n';
}

namespace heap_images {

constexpr std::uint64_t Bytes = 0x80000;
constexpr std::uint64_t Headers = GuestBase + 0x100;
constexpr std::uint64_t Codes = GuestBase + 0x1000;
constexpr std::uint64_t Commands = GuestBase + 0x6000;
constexpr std::uint64_t Images = GuestBase + 0x10000;
constexpr std::uint64_t RowImages = GuestBase + 0x8000;
constexpr std::uint64_t Output = GuestBase + 0x30000;
constexpr std::uint64_t Msaa = GuestBase + 0x40000;
constexpr std::uint32_t RowCount = 15;
constexpr std::uint32_t Rgba8Srgb = 130;
constexpr std::uint32_t R8Srgb = 128;
constexpr std::uint32_t R32UInt = 20;
constexpr std::uint32_t R32SInt = 21;
constexpr std::uint32_t R32Float = 22;
constexpr std::uint32_t Image2D = 9;
constexpr std::uint32_t Image3D = 10;
constexpr std::uint32_t ImageCube = 11;
constexpr std::uint32_t Image2DArray = 13;
constexpr std::uint32_t Image2DMsaa = 14;
constexpr std::uint32_t RenderTargetTile = 0x1b;

enum Program : std::uint32_t { WriteCube, Write3D, WriteLayers, WriteMips, WriteMsaa, ReadCube, Read3D, ReadLayers, ReadMips,
                               ReadMsaa, ReadSint, ReadSrgb, ReadDepth, ProgramCount };

const std::array<std::vector<std::uint32_t>, ProgramCount> Code{{
    {0xbe9403ffu, 0x40010000u, 0x360c0083u, 0xd5480007u, 0x02090500u, 0x2c100084u, 0x34040088u, 0x4a040414u, 0xf0201118u, 0x00000206u, 0xbf810000u},
    {0xbe9403ffu, 0x40020000u, 0x360c0083u, 0xd5480007u, 0x02090500u, 0x2c100084u, 0x34040088u, 0x4a040414u, 0xf0201110u, 0x00000206u, 0xbf810000u},
    {0xbe9403ffu, 0x40030000u, 0x360c0083u, 0xd5480007u, 0x02090500u, 0x2c100084u, 0x34040088u, 0x4a040414u, 0xf0201128u, 0x00000206u, 0xbf810000u},
    {0xbe9403ffu, 0x40040000u, 0x360c0083u, 0xd5480007u, 0x02090500u, 0x2c100084u, 0x34040088u, 0x4a040414u, 0xf0241108u, 0x00000206u, 0xbf810000u},
    {0xbe9403ffu, 0x40050000u, 0x360c0083u, 0xd5480007u, 0x02090500u, 0x2c100084u, 0x34040088u, 0x4a040414u, 0xf0201130u, 0x00000206u, 0xbf810000u},
    {0xbe9403ffu, 0x40060000u, 0x360c0083u, 0xd5480007u, 0x02090500u, 0x2c100084u, 0xf0001f18u, 0x00000206u, 0x34140084u, 0xbf8c3f70u, 0xe0781000u, 0x8002020au, 0xbf810000u},
    {0xbe9403ffu, 0x40070000u, 0x360c0083u, 0xd5480007u, 0x02090500u, 0x2c100084u, 0xf0001f10u, 0x00000206u, 0x34140084u, 0xbf8c3f70u, 0xe0781000u, 0x8002020au, 0xbf810000u},
    {0xbe9403ffu, 0x40080000u, 0x360c0083u, 0xd5480007u, 0x02090500u, 0x2c100084u, 0xf0001f28u, 0x00000206u, 0x34140084u, 0xbf8c3f70u, 0xe0781000u, 0x8002020au, 0xbf810000u},
    {0xbe9403ffu, 0x40090000u, 0x360c0083u, 0xd5480007u, 0x02090500u, 0x2c100084u, 0xf0041f08u, 0x00000206u, 0x34140084u, 0xbf8c3f70u, 0xe0781000u, 0x8002020au, 0xbf810000u},
    {0xbe9403ffu, 0x400a0000u, 0x360c0083u, 0xd5480007u, 0x02090500u, 0x2c100084u, 0xf0001f30u, 0x00000206u, 0x34140084u, 0xbf8c3f70u, 0xe0781000u, 0x8002020au, 0xbf810000u},
    {0xbe9403ffu, 0x400b0000u, 0x7e0c0300u, 0x7e0e0280u, 0xf0001f08u, 0x00000206u, 0x34140084u, 0xbf8c3f70u, 0xe0781000u, 0x8002020au, 0xbf810000u},
    {0xbe9403ffu, 0x400c0000u, 0x7e0c0300u, 0x7e0e0280u, 0xf0001f08u, 0x00000206u, 0x34140084u, 0xbf8c3f70u, 0xe0781000u, 0x8002020au, 0xbf810000u},
    {0xbe9403ffu, 0x400d0000u, 0x7e0e0d00u, 0x060e0ef0u, 0x100e0effu, 0x3c800000u, 0x7e1002f0u, 0x7e0c02f2u, 0x7e060280u, 0x7e080280u,
     0x7e0a0280u, 0xf0bc0108u, 0x00600206u, 0x34140084u, 0xbf8c3f70u, 0xe0781000u, 0x8002020au, 0xbf810000u},
}};

struct Texture {
    std::uint64_t address;
    std::uint32_t format;
    std::uint32_t type;
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t depth = 1;
    std::uint32_t last_level = 0;
    std::uint32_t tile = 0;
    std::uint32_t swizzle = 0xfacu;
};

std::array<std::uint32_t, 8> tsharp(const Texture& texture) {
    const auto base = texture.address >> 8u;
    return {static_cast<std::uint32_t>(base),
            static_cast<std::uint32_t>((base >> 32u) & 0xffu) | (texture.format << 20u) | (((texture.width - 1u) & 3u) << 30u),
            ((texture.width - 1u) >> 2u) | ((texture.height - 1u) << 14u),
            texture.swizzle | (texture.last_level << 16u) | (texture.tile << 20u) | (texture.type << 28u),
            texture.depth - 1u, texture.last_level << 4u, 0u, 0u};
}

std::array<std::uint32_t, 16> userData(const Texture& texture, std::uint32_t row, std::uint32_t compare = 0u) {
    std::array<std::uint32_t, 16> words{};
    const auto image = tsharp(texture);
    std::ranges::copy(image, words.begin());
    const auto address = Output + std::uint64_t{row} * RowBytes;
    words[8] = static_cast<std::uint32_t>(address);
    words[9] = static_cast<std::uint32_t>((address >> 32u) & 0xffffu);
    words[10] = RowBytes;
    words[11] = 0xfacu | (Format32UInt << 12u) | (1u << 24u) | (3u << 28u);
    words[12] = 0x12u | (compare << 12u);
    return words;
}

std::uint32_t written(Program writer, std::uint32_t lane) {
    return 0x40010000u + static_cast<std::uint32_t>(writer) * 0x10000u + (lane << 8u);
}

float srgbToLinear(std::uint8_t value) {
    const float c = static_cast<float>(value) / 255.0f;
    return c <= 0.04045f ? c / 12.92f : static_cast<float>(std::pow((c + 0.055) / 1.055, 2.4));
}

struct Step {
    Program program;
    Texture texture;
    std::uint32_t row = UINT32_MAX;
    std::uint32_t compare = 0u;
};

struct Expect {
    std::uint32_t row;
    const char* what;
    std::function<bool(std::uint32_t, const std::uint32_t*, std::string&)> lane;
};

int run(const std::filesystem::path& tool, const std::filesystem::path& root) {
    using AgcDriver::FrameCallKind;
    setVariable("KYTY_SHADER_VARIANT_LOG", "1");
    setVariable("KYTY_GENERIC_COMPUTE_VARIANT", "0");
    setVariable("KYTY_GENERIC_COMPUTE_SPECIALIZE", "0");
    setVariable("KYTY_ASYNC_PIPELINES", "0");
    setVariable("KYTY_GPU_PIPELINE", "0");
    setVariable("ANYPS5_NO_SHADER_CACHE", "1");
    auto memory = std::vector<std::byte>(Bytes);
    const auto image = [](std::uint32_t slot) { return Images + std::uint64_t{slot} * 0x8000u; };
    const auto row_image = [](std::uint32_t slot) { return RowImages + std::uint64_t{slot} * 0x1000u; };
    const auto pair = [&](Program writer, Program reader, Texture uint_image, std::uint32_t row, std::vector<Step>& steps) {
        auto float_image = uint_image;
        float_image.address += 0x4000u;
        if (uint_image.tile == RenderTargetTile) float_image.address = uint_image.address + 0x10000u;
        float_image.format = R32Float;
        steps.push_back({writer, uint_image});
        steps.push_back({writer, float_image});
        steps.push_back({reader, uint_image, row});
        steps.push_back({reader, float_image, row + 1u});
    };
    std::vector<Step> steps;
    pair(WriteCube, ReadCube, {image(0), R32UInt, ImageCube, 4, 4}, 0, steps);
    pair(Write3D, Read3D, {image(1), R32UInt, Image3D, 4, 4, 4}, 2, steps);
    pair(WriteLayers, ReadLayers, {image(2), R32UInt, Image2DArray, 4, 4, 4}, 4, steps);
    pair(WriteMips, ReadMips, {image(3), R32UInt, Image2D, 32, 32, 1, 3}, 6, steps);
    pair(WriteMsaa, ReadMsaa, {Msaa, R32UInt, Image2DMsaa, 4, 4, 1, 2, RenderTargetTile}, 8, steps);
    const Texture sint{row_image(0), R32SInt, Image2D, Lanes, 1};
    const Texture uint{row_image(1), R32UInt, Image2D, Lanes, 1};
    const Texture rgba{row_image(2), Rgba8Srgb, Image2D, Lanes, 1};
    const Texture red{row_image(3), R8Srgb, Image2D, Lanes, 1};
    const Texture depth{row_image(4), R32Float, Image2D, Lanes, 8, 1, 0, 0, 0x204u};
    steps.push_back({ReadSint, sint, 10});
    steps.push_back({ReadSint, uint, 11});
    steps.push_back({ReadSrgb, rgba, 12});
    steps.push_back({ReadSrgb, red, 13});
    steps.push_back({ReadDepth, depth, 14, 2u});
    std::array<std::int32_t, Lanes> sint_texels{};
    std::array<std::uint32_t, Lanes> uint_texels{};
    std::array<std::uint8_t, Lanes * 4u> rgba_texels{};
    std::array<std::uint8_t, Lanes> red_texels{};
    std::array<float, Lanes * 8u> depth_texels{};
    for (std::uint32_t lane = 0; lane < Lanes; ++lane) {
        sint_texels[lane] = -1000 + 37 * static_cast<std::int32_t>(lane);
        uint_texels[lane] = 0x12345600u + lane;
        rgba_texels[lane * 4u] = static_cast<std::uint8_t>(lane * 4u);
        rgba_texels[lane * 4u + 1u] = static_cast<std::uint8_t>(255u - lane * 4u);
        rgba_texels[lane * 4u + 2u] = static_cast<std::uint8_t>((lane * 7u) & 0xffu);
        rgba_texels[lane * 4u + 3u] = 128u;
        red_texels[lane] = static_cast<std::uint8_t>(lane * 4u + 1u);
        for (std::uint32_t y = 0; y < 8u; ++y) depth_texels[y * Lanes + lane] = (lane & 1u) != 0u ? 1.0f : 0.25f;
    }
    write(memory, sint.address, std::span<const std::int32_t>(sint_texels));
    write(memory, uint.address, std::span<const std::uint32_t>(uint_texels));
    write(memory, rgba.address, std::span<const std::uint8_t>(rgba_texels));
    write(memory, red.address, std::span<const std::uint8_t>(red_texels));
    write(memory, depth.address, std::span<const float>(depth_texels));
    std::vector<std::uint32_t> filled(RowCount * RowBytes / 4u, Fill);
    write(memory, Output, std::span<const std::uint32_t>(filled));
    for (std::uint32_t program = 0; program < ProgramCount; ++program) {
        writeShader(memory, Code[program], Headers + program * 0x100u, Codes + program * 0x400u);
    }
    std::vector<std::uint32_t> commands;
    for (const auto& step: steps) {
        appendDirectDispatch(commands, Codes + step.program * 0x400u,
                             userData(step.texture, step.row == UINT32_MAX ? RowCount : step.row, step.compare));
    }
    write(memory, Commands, std::span<const std::uint32_t>(commands));

    const auto capture = root / "heap-images" / "capture";
    std::filesystem::create_directories(capture.parent_path());
    {
        AgcDriver::FrameCaptureWriter writer(capture);
        writer.WriteRange(GuestBase, memory.size(), AgcDriver::FrameRangeKind::Watched, 0, 7);
        const auto snapshot = writer.WriteSnapshot(GuestBase, memory);
        std::uint64_t ordinal = 0;
        const auto emit = [&](AgcDriver::FrameCall call) {
            call.ordinal = ++ordinal;
            call.timeNs = ordinal * 1000u;
            call.thread = 1;
            writer.WriteCall(call);
        };
        for (std::uint32_t program = 0; program < ProgramCount; ++program) {
            emit({.kind = FrameCallKind::RegisterShader, .address = Headers + program * 0x100u});
        }
        emit({.kind = FrameCallKind::RegisterVideoOutput, .values = {7}});
        emit({.kind = FrameCallKind::DisplayBuffer, .address = Output,
              .values = {0, 0x8000000022000000ull, Width, RowCount * RowBytes / (Width * 4u), 0, 0, 0, 0, 0}});
        emit({.kind = FrameCallKind::FrameStart, .values = {1}});
        emit({.kind = FrameCallKind::Submit, .address = Commands, .size = commands.size()});
        emit({.kind = FrameCallKind::Flip, .accepted = 1, .cpuFlip = true, .values = {7, UINT64_MAX, 1, 0}});
        emit({.kind = FrameCallKind::End, .accepted = 2});
        writer.Finish("{\"magic\":\"aps5-frame-capture 1\",\"source\":\"synthetic\",\"arena_base\":65536,\"arena_bytes\":1082331693056,"
                      "\"start_boundary\":1,\"frames\":1,\"calls\":2,\"prologue_calls\":" +
                      std::to_string(ProgramCount + 2u) + ",\"ranges\":1,\"snapshot_bytes\":" + std::to_string(snapshot) +
                      ",\"unreadable_bytes\":0,\"host_only_sample_bytes\":0,\"warnings\":[]}\n");
    }
    const auto log = root / "heap-images" / "replay.log";
    const auto frames = root / "heap-images" / "frames";
    const auto dump = root / "heap-images" / "output.bin";
    const auto command = quote(tool) + " " + quote(capture) + " --strict --no-synthesize --repeat 1 --cold-pipelines --frames " +
                         quote(frames) + " --dump \"" + std::to_string(Output) + ":" + std::to_string(RowCount * RowBytes) + ":" +
                         dump.string() + "\" > " + quote(log) + " 2>&1";
    std::fflush(nullptr);
#ifdef _WIN32
    const int status = std::system(('"' + command + '"').c_str());
#else
    const int status = std::system(command.c_str());
#endif
    Replay result;
    result.status = status;
    result.log = readFile(log);
    result.dump = readFile(dump);
    result.completed = status == 0 && result.dump.size() == RowCount * RowBytes;
    if (!result.completed) {
        std::cerr << "compute heap image replay files: " << root << '\n';
        printTail(result.log);
        if (std::getenv("ANYPS5_REQUIRE_VULKAN") == nullptr && vulkanUnavailable(result)) return 77;
        std::cerr << "the compute heap image replay did not complete\n";
        return 1;
    }
    std::vector<std::uint32_t> words(RowCount * RowBytes / 4u);
    std::memcpy(words.data(), result.dump.data(), RowCount * RowBytes);
    const auto near = [](std::uint32_t bits, float expected) {
        float value = 0.0f;
        std::memcpy(&value, &bits, sizeof(value));
        return std::fabs(value - expected) <= std::max(1e-5f, std::fabs(expected) * 0.01f);
    };
    std::vector<Expect> expects;
    const std::array<std::pair<Program, const char*>, 5> stored{{{WriteCube, "cube"}, {Write3D, "3D"}, {WriteLayers, "layers"},
                                                                  {WriteMips, "mips"}, {WriteMsaa, "MSAA"}}};
    for (std::uint32_t index = 0; index < stored.size(); ++index) {
        const auto writer = stored[index].first;
        for (std::uint32_t half = 0; half < 2u; ++half) {
            expects.push_back({index * 2u + half, stored[index].second, [writer](std::uint32_t lane, const std::uint32_t* texel, std::string& seen) {
                seen = std::to_string(texel[0]);
                return texel[0] == written(writer, lane);
            }});
        }
    }
    expects.push_back({10, "Sint", [&](std::uint32_t lane, const std::uint32_t* texel, std::string& seen) {
        seen = std::to_string(static_cast<std::int32_t>(texel[0]));
        return static_cast<std::int32_t>(texel[0]) == sint_texels[lane];
    }});
    expects.push_back({11, "Uint", [&](std::uint32_t lane, const std::uint32_t* texel, std::string& seen) {
        seen = std::to_string(texel[0]);
        return texel[0] == uint_texels[lane];
    }});
    expects.push_back({12, "sRGB RGBA8", [&](std::uint32_t lane, const std::uint32_t* texel, std::string& seen) {
        seen = std::to_string(texel[0]) + "," + std::to_string(texel[1]) + "," + std::to_string(texel[2]) + "," + std::to_string(texel[3]);
        return near(texel[0], srgbToLinear(rgba_texels[lane * 4u])) && near(texel[1], srgbToLinear(rgba_texels[lane * 4u + 1u])) &&
               near(texel[2], srgbToLinear(rgba_texels[lane * 4u + 2u])) && near(texel[3], 128.0f / 255.0f);
    }});
    expects.push_back({13, "sRGB R8", [&](std::uint32_t lane, const std::uint32_t* texel, std::string& seen) {
        seen = std::to_string(texel[0]);
        return near(texel[0], srgbToLinear(red_texels[lane]));
    }});
    expects.push_back({14, "depth compare", [&](std::uint32_t lane, const std::uint32_t* texel, std::string& seen) {
        seen = std::to_string(texel[0]);
        return near(texel[0], (lane & 1u) != 0u ? 1.0f : 0.0f);
    }});
    std::string failure;
    for (const auto& expect: expects) {
        for (std::uint32_t lane = 0; lane < Lanes && failure.empty(); ++lane) {
            std::string seen;
            if (!expect.lane(lane, words.data() + (expect.row * RowBytes) / 4u + lane * 4u, seen)) {
                failure = std::string(expect.what) + " row " + std::to_string(expect.row) + " lane " + std::to_string(lane) +
                          " read " + seen;
            }
        }
    }
    std::map<std::string, std::pair<std::uint32_t, std::uint32_t>> builds;
    for (auto at = result.log.find(BuildLine); at != std::string::npos; at = result.log.find(BuildLine, at + 1u)) {
        const auto end = result.log.find('\n', at);
        const auto line = result.log.substr(at, end == std::string::npos ? std::string::npos : end - at);
        const auto shader = line.find(" shader=");
        const auto heap = line.find(" heap_images=");
        if (shader == std::string::npos || heap == std::string::npos) continue;
        auto& entry = builds[line.substr(shader + 8u, 16u)];
        ++entry.first;
        entry.second = std::max<std::uint32_t>(entry.second, static_cast<std::uint32_t>(std::stoul(line.substr(heap + 13u))));
    }
    std::uint32_t heap_programs = 0;
    for (const auto& [shader, entry]: builds) {
        if (entry.second == 0u) continue;
        ++heap_programs;
        if (entry.first != 1u && failure.empty()) {
            failure = "the heap program " + shader + " built " + std::to_string(entry.first) +
                      " modules for images of two numeric classes";
        }
    }
    constexpr std::uint32_t Readers = ProgramCount - ReadCube;
    if (failure.empty() && heap_programs != Readers) {
        failure = std::to_string(heap_programs) + " of the " + std::to_string(Readers) + " reading programs read the image heap";
    }
    if (failure.empty() && result.log.find("takes the exact path") != std::string::npos) {
        failure = "an image of the replay left the heap for the exact path";
    }
    if (!failure.empty()) {
        std::cerr << "compute heap image replay files: " << root << '\n';
        printTail(result.log);
        std::cerr << failure << '\n';
        return 1;
    }
    if (std::getenv("APS5_REPLAY_KEEP_ARTIFACTS") == nullptr) std::filesystem::remove_all(root);
    std::cout << "kyty_shim_compute_heap_images: ok (" << Readers << " programs read the heap: cube, 3D, layers, mips, MSAA, "
              << "Sint, sRGB, depth compare; cube storage on the exact path)\n";
    return 0;
}

enum FormProgram : std::uint32_t { SelectRead, WriteMip, ReadMip, AtomicAdd, GatherMip, FormProgramCount };

const std::array<std::vector<std::uint32_t>, FormProgramCount> FormCode{{
    {0x7e020280u, 0x7e040280u, 0x7da8000cu, 0xbf880015u, 0xe0302000u, 0x80010200u, 0xbe94047eu, 0xbf8c3f70u,
     0x7ed40502u, 0x7d8404f9u, 0x06868e6au, 0xbe90240eu, 0x8f6a856au, 0xf42c0600u, 0xd4000000u, 0xbf8cc07fu,
     0xf0001f08u, 0x00060400u, 0x8afe0e10u, 0xbf89fff4u, 0xbefe0414u, 0x34140084u, 0xbf8c3f70u, 0xe0781000u,
     0x8002040au, 0xbf810000u},
    {0x7e020280u, 0x7e04020cu, 0x4a06000du, 0xf0241108u, 0x00000300u, 0xbf810000u},
    {0x7e020280u, 0x7e04020cu, 0xf0041f08u, 0x00000400u, 0x34140084u, 0xbf8c3f70u, 0xe0781000u, 0x8002040au, 0xbf810000u},
    {0x7e020280u, 0x4a080081u, 0xf0443108u, 0x00000400u, 0x34140084u, 0xbf8c3f70u, 0xe0701000u, 0x8002040au, 0xbf810000u},
    {0x7e020280u, 0x7e040280u, 0x7e0602f6u, 0xf1100108u, 0x00600401u, 0x34140084u, 0xbf8c3f70u, 0xe0781000u, 0x8002040au,
     0xbf810000u},
}};

std::array<std::uint32_t, 4> bufferWords(std::uint64_t address, std::uint32_t stride, std::uint32_t records,
                                         std::uint32_t bounds = 3u) {
    return {static_cast<std::uint32_t>(address), static_cast<std::uint32_t>((address >> 32u) & 0xffffu) | (stride << 16u), records,
            0xfacu | (Format32UInt << 12u) | (1u << 24u) | (bounds << 28u)};
}

std::map<std::string, std::pair<std::uint32_t, std::uint32_t>> buildsByShader(const std::string& log) {
    std::map<std::string, std::pair<std::uint32_t, std::uint32_t>> builds;
    for (auto at = log.find(BuildLine); at != std::string::npos; at = log.find(BuildLine, at + 1u)) {
        const auto end = log.find('\n', at);
        const auto line = log.substr(at, end == std::string::npos ? std::string::npos : end - at);
        const auto shader = line.find(" shader=");
        const auto heap = line.find(" heap_images=");
        if (shader == std::string::npos || heap == std::string::npos) continue;
        auto& entry = builds[line.substr(shader + 8u, 16u)];
        ++entry.first;
        entry.second = std::max<std::uint32_t>(entry.second, static_cast<std::uint32_t>(std::stoul(line.substr(heap + 13u))));
    }
    return builds;
}

int forms(const std::filesystem::path& tool, const std::filesystem::path& root) {
    using AgcDriver::FrameCallKind;
    setVariable("KYTY_SHADER_VARIANT_LOG", "1");
    setVariable("KYTY_GENERIC_COMPUTE_VARIANT", "0");
    setVariable("KYTY_GENERIC_COMPUTE_SPECIALIZE", "0");
    setVariable("KYTY_ASYNC_PIPELINES", "0");
    setVariable("KYTY_GPU_PIPELINE", "0");
    setVariable("ANYPS5_NO_SHADER_CACHE", "1");
    constexpr std::uint64_t Table = GuestBase + 0x7000;
    constexpr std::uint64_t Materials = GuestBase + 0x7400;
    constexpr std::uint64_t Selected = GuestBase + 0x10000;
    constexpr std::uint64_t Mipped = GuestBase + 0x48000;
    constexpr std::uint64_t Atomics = GuestBase + 0x60000;
    constexpr std::uint32_t Rows = 14;
    constexpr std::uint32_t TableEntries = 8;
    constexpr std::uint32_t UintTextures = 4;
    constexpr std::uint32_t SelectedTextures = 6;
    auto memory = std::vector<std::byte>(Bytes);
    const auto selected = [&](std::uint32_t texture) {
        return Texture{Selected + std::uint64_t{texture} * 0x1000u, texture < UintTextures ? R32UInt : R32Float, Image2D, Lanes, 1};
    };
    const auto selected_texel = [](std::uint32_t texture, std::uint32_t lane) {
        if (texture < UintTextures) return 0x50000000u + (texture << 16u) + lane;
        const float value = static_cast<float>(texture * 100u + lane) + 0.5f;
        std::uint32_t bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        return bits;
    };
    std::array<std::uint32_t, TableEntries * 8u> table{};
    for (std::uint32_t texture = 0; texture < SelectedTextures; ++texture) {
        std::ranges::copy(tsharp(selected(texture)), table.begin() + texture * 8u);
        std::array<std::uint32_t, Lanes> texels{};
        for (std::uint32_t lane = 0; lane < Lanes; ++lane) texels[lane] = selected_texel(texture, lane);
        write(memory, selected(texture).address, std::span<const std::uint32_t>(texels));
    }
    write(memory, Table, std::span<const std::uint32_t>(table));
    const std::array<std::function<std::uint32_t(std::uint32_t)>, 3> choices{
        [](std::uint32_t lane) { return lane % 2u; },
        [](std::uint32_t lane) { return lane * 3u % 5u; },
        [](std::uint32_t) { return 5u; },
    };
    std::vector<std::pair<FormProgram, std::array<std::uint32_t, 16>>> steps;
    for (std::uint32_t row = 0; row < choices.size(); ++row) {
        std::array<std::uint32_t, Lanes> material{};
        for (std::uint32_t lane = 0; lane < Lanes; ++lane) material[lane] = choices[row](lane);
        const auto address = Materials + std::uint64_t{row} * 0x100u;
        write(memory, address, std::span<const std::uint32_t>(material));
        std::array<std::uint32_t, 16> user{};
        std::ranges::copy(bufferWords(Table, 0u, TableEntries * 32u), user.begin());
        std::ranges::copy(bufferWords(address, 4u, Lanes, 0u), user.begin() + 4);
        std::ranges::copy(bufferWords(Output + std::uint64_t{row} * RowBytes, 0u, RowBytes), user.begin() + 8);
        user[12] = Lanes;
        steps.push_back({SelectRead, user});
    }
    const Texture three{Mipped, R32UInt, Image2D, Lanes, 1, 1, 2};
    const Texture single{Mipped + 0x8000u, R32Float, Image2D, Lanes, 1};
    const Texture five{Mipped + 0x10000u, R32UInt, Image2D, Lanes, 1, 1, 4};
    const auto store = [&](const Texture& texture, std::uint32_t mip, std::uint32_t marker) {
        std::array<std::uint32_t, 16> user{};
        std::ranges::copy(tsharp(texture), user.begin());
        user[12] = mip;
        user[13] = marker;
        steps.push_back({WriteMip, user});
    };
    const auto load = [&](const Texture& texture, std::uint32_t mip, std::uint32_t row) {
        std::array<std::uint32_t, 16> user{};
        std::ranges::copy(tsharp(texture), user.begin());
        std::ranges::copy(bufferWords(Output + std::uint64_t{row} * RowBytes, 0u, RowBytes), user.begin() + 8);
        user[12] = mip;
        steps.push_back({ReadMip, user});
    };
    store(three, 2u, 0x1000u);
    store(single, 0u, 0x3f800000u);
    store(five, 4u, 0x2000u);
    store(three, 3u, 0x5000u);
    load(three, 2u, 3u);
    load(single, 0u, 4u);
    load(five, 4u, 5u);
    load(five, 0u, 6u);
    load(three, 0u, 7u);
    const Texture counters{Atomics, R32UInt, Image2D, Lanes, 1};
    const Texture signed_counters{Atomics + 0x1000u, R32SInt, Image2D, Lanes, 1};
    auto moved_x = counters;
    moved_x.swizzle = 4u << 3u | 1u << 9u;
    std::array<std::uint32_t, Lanes> counter_texels{};
    std::array<std::int32_t, Lanes> signed_texels{};
    for (std::uint32_t lane = 0; lane < Lanes; ++lane) {
        counter_texels[lane] = lane * 0x100u;
        signed_texels[lane] = -5 * static_cast<std::int32_t>(lane) - 7;
    }
    write(memory, counters.address, std::span<const std::uint32_t>(counter_texels));
    write(memory, signed_counters.address, std::span<const std::int32_t>(signed_texels));
    const auto add = [&](const Texture& texture, std::uint32_t row) {
        std::array<std::uint32_t, 16> user{};
        std::ranges::copy(tsharp(texture), user.begin());
        std::ranges::copy(bufferWords(Output + std::uint64_t{row} * RowBytes, 0u, RowBytes), user.begin() + 8);
        steps.push_back({AtomicAdd, user});
    };
    add(counters, 8u);
    add(moved_x, 9u);
    add(signed_counters, 10u);
    add(signed_counters, 11u);
    const auto gather = [&](const Texture& texture, std::uint32_t row) {
        std::array<std::uint32_t, 16> user{};
        std::ranges::copy(tsharp(texture), user.begin());
        std::ranges::copy(bufferWords(Output + std::uint64_t{row} * RowBytes, 0u, RowBytes), user.begin() + 8);
        user[12] = 0x12u;
        user[13] = 0xf00u << 12u;
        user[14] = 1u << 26u;
        steps.push_back({GatherMip, user});
    };
    gather(five, 12u);
    gather(three, 13u);
    std::vector<std::uint32_t> filled(Rows * RowBytes / 4u, Fill);
    write(memory, Output, std::span<const std::uint32_t>(filled));
    for (std::uint32_t program = 0; program < FormProgramCount; ++program) {
        writeShader(memory, FormCode[program], Headers + program * 0x100u, Codes + program * 0x400u);
    }
    std::vector<std::uint32_t> commands;
    for (const auto& [program, user]: steps) appendDirectDispatch(commands, Codes + program * 0x400u, user);
    write(memory, Commands, std::span<const std::uint32_t>(commands));

    const auto directory = root / "heap-forms";
    const auto capture = directory / "capture";
    std::filesystem::create_directories(directory);
    {
        AgcDriver::FrameCaptureWriter writer(capture);
        writer.WriteRange(GuestBase, memory.size(), AgcDriver::FrameRangeKind::Watched, 0, 7);
        const auto snapshot = writer.WriteSnapshot(GuestBase, memory);
        std::uint64_t ordinal = 0;
        const auto emit = [&](AgcDriver::FrameCall call) {
            call.ordinal = ++ordinal;
            call.timeNs = ordinal * 1000u;
            call.thread = 1;
            writer.WriteCall(call);
        };
        for (std::uint32_t program = 0; program < FormProgramCount; ++program) {
            emit({.kind = FrameCallKind::RegisterShader, .address = Headers + program * 0x100u});
        }
        emit({.kind = FrameCallKind::RegisterVideoOutput, .values = {7}});
        emit({.kind = FrameCallKind::DisplayBuffer, .address = Output,
              .values = {0, 0x8000000022000000ull, Width, Rows * RowBytes / (Width * 4u), 0, 0, 0, 0, 0}});
        emit({.kind = FrameCallKind::FrameStart, .values = {1}});
        emit({.kind = FrameCallKind::Submit, .address = Commands, .size = commands.size()});
        emit({.kind = FrameCallKind::Flip, .accepted = 1, .cpuFlip = true, .values = {7, UINT64_MAX, 1, 0}});
        emit({.kind = FrameCallKind::End, .accepted = 2});
        writer.Finish("{\"magic\":\"aps5-frame-capture 1\",\"source\":\"synthetic\",\"arena_base\":65536,\"arena_bytes\":1082331693056,"
                      "\"start_boundary\":1,\"frames\":1,\"calls\":2,\"prologue_calls\":" +
                      std::to_string(FormProgramCount + 2u) + ",\"ranges\":1,\"snapshot_bytes\":" + std::to_string(snapshot) +
                      ",\"unreadable_bytes\":0,\"host_only_sample_bytes\":0,\"warnings\":[]}\n");
    }
    const auto log = directory / "replay.log";
    const auto dump = directory / "output.bin";
    const auto command = quote(tool) + " " + quote(capture) + " --strict --no-synthesize --repeat 1 --cold-pipelines --frames " +
                         quote(directory / "frames") + " --dump \"" + std::to_string(Output) + ":" +
                         std::to_string(Rows * RowBytes) + ":" + dump.string() + "\" > " + quote(log) + " 2>&1";
    std::fflush(nullptr);
#ifdef _WIN32
    const int status = std::system(('"' + command + '"').c_str());
#else
    const int status = std::system(command.c_str());
#endif
    Replay result;
    result.status = status;
    result.log = readFile(log);
    result.dump = readFile(dump);
    if (status != 0 || result.dump.size() != Rows * RowBytes) {
        std::cerr << "compute heap form replay files: " << root << '\n';
        printTail(result.log);
        if (std::getenv("ANYPS5_REQUIRE_VULKAN") == nullptr && vulkanUnavailable(result)) return 77;
        std::cerr << "the compute heap form replay did not complete\n";
        return 1;
    }
    std::vector<std::uint32_t> words(Rows * RowBytes / 4u);
    std::memcpy(words.data(), result.dump.data(), Rows * RowBytes);
    std::string failure;
    const auto check = [&](std::uint32_t row, const char* what, std::uint32_t lanes, const std::function<std::uint32_t(std::uint32_t)>& expected) {
        for (std::uint32_t lane = 0; lane < lanes && failure.empty(); ++lane) {
            const auto seen = words[(row * RowBytes) / 4u + lane * 4u];
            if (seen != expected(lane)) {
                failure = std::string(what) + " row " + std::to_string(row) + " lane " + std::to_string(lane) + " read " +
                          std::to_string(seen) + " instead of " + std::to_string(expected(lane));
            }
        }
    };
    for (std::uint32_t row = 0; row < choices.size(); ++row) {
        check(row, "selected table texel", Lanes, [&](std::uint32_t lane) { return selected_texel(choices[row](lane), lane); });
    }
    check(3, "store at mip 2 of three levels", Lanes >> 2u, [](std::uint32_t lane) { return 0x1000u + lane; });
    check(4, "Float store at the only level", Lanes, [](std::uint32_t lane) { return 0x3f800000u + lane; });
    check(5, "store at mip 4 of five levels", Lanes >> 4u, [](std::uint32_t lane) { return 0x2000u + lane; });
    check(6, "level 0 left untouched by a store at mip 4", Lanes, [](std::uint32_t) { return 0u; });
    check(7, "level 0 left untouched by a store past the last level", Lanes, [](std::uint32_t) { return 0u; });
    check(8, "Uint atomic add", Lanes, [&](std::uint32_t lane) { return counter_texels[lane]; });
    check(9, "Uint atomic add through a T# with X in another slot", Lanes,
          [&](std::uint32_t lane) { return counter_texels[lane] + lane + 1u; });
    check(10, "Sint atomic add", Lanes, [&](std::uint32_t lane) { return static_cast<std::uint32_t>(signed_texels[lane]); });
    check(11, "second Sint atomic add", Lanes,
          [&](std::uint32_t lane) { return static_cast<std::uint32_t>(signed_texels[lane]) + lane + 1u; });
    check(12, "gather at LOD 4 of five levels", Lanes, [](std::uint32_t) { return 0x2000u; });
    check(13, "gather at LOD 4 clamped to the last of three levels", Lanes, [](std::uint32_t) { return 0x1000u; });
    const auto builds = buildsByShader(result.log);
    std::uint32_t heap_programs = 0;
    for (const auto& [shader, entry]: builds) {
        heap_programs += entry.second != 0u ? 1u : 0u;
        if (entry.first != 1u && failure.empty()) {
            failure = "the program " + shader + " built " + std::to_string(entry.first) +
                      " modules for table selections, mip counts or numeric classes that are data";
        }
    }
    if (failure.empty() && (builds.size() != FormProgramCount || heap_programs != 2u)) {
        failure = std::to_string(builds.size()) + " programs built, " + std::to_string(heap_programs) +
                  " of them read the heap; the selected table and the mip reader should read it, the mip writer, the atomic and the gather "
                  "should not";
    }
    if (failure.empty() && result.log.find("takes the exact path") != std::string::npos) {
        failure = "an image of the replay left the heap or the bank for the exact path";
    }
    if (!failure.empty()) {
        std::cerr << "compute heap form replay files: " << root << '\n';
        printTail(result.log);
        std::cerr << failure << '\n';
        return 1;
    }
    if (std::getenv("APS5_REPLAY_KEEP_ARTIFACTS") == nullptr) std::filesystem::remove_all(root);
    std::cout << "kyty_shim_compute_heap_forms: ok (selected table through the heap, storage mips and atomics as bank data, "
              << "gathers at an explicit LOD with the mip count read at run time, "
              << builds.size() << " programs, one module each)\n";
    return 0;
}

}

std::uint64_t manifestCompute(const std::string& log) {
    const auto at = log.rfind("; compute pipelines ");
    unsigned built = 0, cached = 0, failed = 0;
    if (at == std::string::npos ||
        std::sscanf(log.c_str() + at, "; compute pipelines %u built, %u cached, %u failed", &built, &cached, &failed) != 3 ||
        failed != 0) return UINT64_MAX;
    return static_cast<std::uint64_t>(built) + cached;
}

bool changedOutput(std::string_view output) {
    if (output.size() != RowBytes) return false;
    for (std::size_t at = 0; at < output.size(); at += sizeof(std::uint32_t)) {
        std::uint32_t value = 0;
        std::memcpy(&value, output.data() + at, sizeof(value));
        if (value == Fill) return false;
    }
    return true;
}

int prepared(const std::filesystem::path& tool, const std::filesystem::path& root) {
    setVariable("KYTY_PIPELINE_MANIFEST", "1");
    setVariable("KYTY_RECORD_PIPELINE_MANIFEST", "1");
    setVariable("KYTY_GENERIC_COMPUTE_VARIANT", "0");
    setVariable("KYTY_SHADER_VARIANT_LOG", "1");
    setVariable("KYTY_ASYNC_PIPELINES", "0");
    setVariable("KYTY_GPU_PIPELINE", "0");
    setVariable("KYTY_PIPELINE_STALL_LOG_MS", "0");
    setVariable("ANYPS5_NO_SHADER_CACHE", "1");
    const auto require = [&](bool condition, const char* message, const Replay& result) {
        if (condition) return;
        std::cerr << "prepared replay files: " << root << '\n';
        printTail(result.log);
        throw std::runtime_error(message);
    };
    const auto seed = preparedReplay(tool, root, "both", "seed", PreparedDispatches, false);
    if (!seed.completed) {
        std::cerr << "prepared replay files: " << root << '\n';
        printTail(seed.log);
        if (std::getenv("ANYPS5_REQUIRE_VULKAN") == nullptr && vulkanUnavailable(seed)) return 77;
        throw std::runtime_error("the two-variant seed replay did not complete");
    }
    const auto both_cache = root / "both" / "_PipelineCache";
    const auto cache_file = both_cache / "PREP00001_01.00.kpm";
    const auto code_file = both_cache / "PREP00001_01.00.code";
    require(std::filesystem::is_regular_file(cache_file) && std::filesystem::file_size(cache_file) > 0 &&
                std::filesystem::is_regular_file(code_file) && std::filesystem::file_size(code_file) > 0,
            "the seed did not save a manifest and shader code", seed);
    require(readyPipelineIds(seed.log).empty() && changedOutput(std::string_view(seed.dump).substr(0, RowBytes)) &&
                changedOutput(std::string_view(seed.dump).substr(RowBytes, RowBytes)) &&
                seed.dump.substr(0, RowBytes) != seed.dump.substr(RowBytes, RowBytes) &&
                seed.log.find("\"dispatches\":2.0") != std::string::npos,
            "the two seed dispatches did not produce distinct output values", seed);

    const auto warm = preparedReplay(tool, root, "both", "warm", PreparedDispatches, true);
    const auto warm_ready = readyPipelineIds(warm.log);
    require(warm.completed && warm.dump == seed.dump && warm.frame == seed.frame &&
                warm.log.find("Pipeline manifest: 2 modules, 0 pipelines in ") != std::string::npos &&
                manifestCompute(warm.log) == 2 &&
                warm_ready.size() == 2 && warm_ready[0] != warm_ready[1] &&
                warm.log.find("compute-sync") == std::string::npos &&
                warm.log.find("compute-wait") == std::string::npos &&
                warm.log.find("TEMPORARY COMPUTE DISPATCH SKIP") == std::string::npos &&
                warm.log.find("\"dispatches\":2.0") != std::string::npos &&
                warm.log.find("\"unfinished\":0") != std::string::npos &&
                warm.log.find("\"skipped_bytes\":0") != std::string::npos,
            "the prepared variants were not both served on first use without a pipeline wait", warm);

    const auto only_a = std::span<const Dispatch>(PreparedDispatches.data(), 1);
    const auto only_b = std::span<const Dispatch>(PreparedDispatches.data() + 1, 1);
    const auto control_seed = preparedReplay(tool, root, "one", "seed", only_a, false);
    require(control_seed.completed && readyPipelineIds(control_seed.log).empty() &&
                control_seed.dump.substr(0, RowBytes) == seed.dump.substr(0, RowBytes) &&
                control_seed.log.find("\"dispatches\":1.0") != std::string::npos,
            "the one-variant control seed did not produce the first expected output", control_seed);
    const auto control_file = root / "one" / "_PipelineCache" / "PREP00001_01.00.kpm";
    require(std::filesystem::is_regular_file(control_file) && std::filesystem::file_size(control_file) > 0,
            "the one-variant control did not save its manifest", control_seed);
    const auto control = preparedReplay(tool, root, "one", "missing", only_b, true);
    require(control.completed && readyPipelineIds(control.log).empty() &&
                control.dump.substr(0, RowBytes) == seed.dump.substr(RowBytes, RowBytes) &&
                control.log.find("Pipeline manifest: 1 modules, 0 pipelines in ") != std::string::npos &&
                manifestCompute(control.log) == 1 &&
                count(control.log, "compute-sync") == 1 &&
                control.log.find("\"dispatches\":1.0") != std::string::npos &&
                control.log.find("\"unfinished\":0") != std::string::npos,
            "omitting the second variant did not expose its first-use pipeline miss", control);

    const auto recooked = preparedReplay(tool, root, "one", "recooked", only_b, true);
    const auto recooked_release = recooked.log.find("[kyty-startup] manifest_release");
    const auto recooked_dispatch = recooked.log.find("[kyty-startup] first_dispatch");
    require(recooked.completed && recooked.dump == control.dump && recooked.frame == control.frame &&
                manifestCompute(recooked.log) == 2 && readyPipelineIds(recooked.log).size() == 1 &&
                recooked_dispatch != std::string::npos && recooked_release < recooked_dispatch &&
                recooked.log.find(BuildLine, recooked_release) == std::string::npos &&
                recooked.log.find("compute-sync") == std::string::npos &&
                recooked.log.find("compute-wait") == std::string::npos &&
                recooked.log.find("\"dispatches\":1.0") != std::string::npos &&
                recooked.log.find("\"unfinished\":0") != std::string::npos,
            "the observed variant was not recooked before its next first use", recooked);

    const auto refused_seed = preparedReplay(tool, root, "refused", "seed", only_a, false);
    require(refused_seed.completed && count(refused_seed.log, UnservedLine) == 0,
            "the seed of the refused variant did not complete", refused_seed);
    setVariable("KYTY_GENERIC_COMPUTE_VARIANT", "1");
    const auto refused = preparedReplay(tool, root, "refused", "missing", only_b, true);
    setVariable("KYTY_GENERIC_COMPUTE_VARIANT", "0");
    require(refused.completed && refused.dump.substr(0, RowBytes) == seed.dump.substr(RowBytes, RowBytes) &&
                readyPipelineIds(refused.log).empty() && count(refused.log, ServeLine) == 0 &&
                count(refused.log, "compute-sync") == 1,
            "a prepared variant of another table must not serve the dispatch", refused);
    require(count(refused.log, UnservedLine) == 1 &&
                refused.log.find(" variants 1 align placement rebind same-addressing @") != std::string::npos,
            "a dispatch that no prepared variant serves must name the rule that refused the closest one", refused);

    const std::array<Dispatch, 1> unstructured{{{only_a[0].table, only_a[0].count, 16u, 1u}}};
    auto structured = unstructured;
    structured[0].bounds = 0;
    const auto bounds_seed = preparedReplay(tool, root, "bounds", "seed", unstructured, false);
    const auto exact = preparedReplay(tool, root, "exact-bounds", "control", structured, false);
    require(bounds_seed.completed && exact.completed && bounds_seed.dump != exact.dump &&
                changedOutput(std::string_view(bounds_seed.dump).substr(0, RowBytes)),
            "the two bounds modes must produce different results for writes past the first record", exact);
    setVariable("KYTY_GENERIC_COMPUTE_VARIANT", "1");
    setVariable("KYTY_ASYNC_PIPELINES", "1");
    const auto served = preparedReplay(tool, root, "bounds", "first-use", structured, true);
    require(served.completed && served.dump == exact.dump && served.frame == exact.frame,
            "a pipeline prepared from a recipe with other bounds must enforce the live record bounds", served);
    require(served.log.find("\"dispatches\":1.0") != std::string::npos,
            "the replay served by the prepared pipeline must report its one dispatch", served);
    const auto first_dispatch = served.log.find("[kyty-startup] first_dispatch");
    require(manifestCompute(served.log) == 1 && readyPipelineIds(served.log).size() == 1 &&
                count(served.log, ServeLine) == 0 &&
                first_dispatch != std::string::npos && served.log.find(BuildLine, first_dispatch) == std::string::npos,
            "a pipeline prepared from a recipe with other bounds must be the variant its first dispatch requests", served);
    require(served.log.find("compute-sync") == std::string::npos && served.log.find("compute-wait") == std::string::npos,
            "a pipeline prepared from a recipe with other bounds must not wait on its first dispatch", served);

    const auto formatted_control = preparedReplay(tool, root, "format-control", "run", only_a, false, true, Format8888);
    const auto integer_control = preparedReplay(tool, root, "integer-control", "run", only_a, false, true, Format32UInt);
    require(formatted_control.completed && integer_control.completed && formatted_control.dump != integer_control.dump,
            "normalized and integer buffer reads must return different values", formatted_control);
    setVariable("KYTY_GENERIC_COMPUTE_VARIANT", "1");
    const auto empty = preparedReplay(tool, root, "formats", "empty", only_a, false, true, 0);
    require(empty.completed && empty.dump.substr(0, Lanes * 4u) == std::string(Lanes * 4u, '\0'),
            "the empty formatted buffer must read zero for each lane", empty);
    const auto normalized = preparedReplay(tool, root, "formats", "normalized", only_a, true, true, Format8888);
    const auto integer = preparedReplay(tool, root, "formats", "integer", only_a, true, true, Format32UInt);
    const auto normalized_ready = readyPipelineIds(normalized.log);
    const auto integer_ready = readyPipelineIds(integer.log);
    require(normalized.completed && normalized.dump == formatted_control.dump &&
                manifestCompute(normalized.log) == 1 && normalized_ready.size() == 1 &&
                normalized.log.find("compute-sync") == std::string::npos &&
                normalized.log.find("compute-wait") == std::string::npos,
            "the module recorded with an empty buffer must serve the normalized format on first use", normalized);
    require(integer.completed && integer.dump == integer_control.dump &&
                manifestCompute(integer.log) == 1 && integer_ready == normalized_ready &&
                integer.log.find("compute-sync") == std::string::npos &&
                integer.log.find("compute-wait") == std::string::npos,
            "the same module must serve the integer format on first use", integer);

    if (std::getenv("APS5_REPLAY_KEEP_ARTIFACTS") == nullptr) {
        std::filesystem::remove_all(root);
    } else {
        std::cout << "prepared replay files: " << root << '\n';
    }
    std::cout << "kyty_shim_prepared_variant_first_use: ok (2 prepared native hits, 0 waits; omitted variant: 1 compute-sync miss; "
                 "recook: ready before first use, identical output, 0 waits)\n";
    return 0;
}

int warmupRelease(const std::filesystem::path& tool, const std::filesystem::path& root) {
    setVariable("KYTY_PIPELINE_MANIFEST", "0");
    setVariable("KYTY_RECORD_PIPELINE_MANIFEST", "0");
    setVariable("ANYPS5_NO_SHADER_CACHE", "0");
    setVariable("KYTY_GENERIC_COMPUTE_VARIANT", "0");
    setVariable("KYTY_SHADER_VARIANT_LOG", "1");
    setVariable("KYTY_ASYNC_PIPELINES", "0");
    setVariable("KYTY_GPU_PIPELINE", "0");
    constexpr std::string_view Released = " compute pipelines released after filling the driver cache";
    const auto require = [&](bool condition, const char* message, const Replay& result) {
        if (condition) return;
        std::cerr << "warm-up release replay files: " << root << '\n';
        printTail(result.log);
        throw std::runtime_error(message);
    };
    const auto run = [&](const char* phase) {
        return preparedReplay(tool, root, "store", phase, PreparedDispatches, false, false);
    };
    const auto seed = run("seed");
    if (!seed.completed) {
        std::cerr << "warm-up release replay files: " << root << '\n';
        printTail(seed.log);
        if (vulkanUnavailable(seed)) return 77;
        throw std::runtime_error("the shader-store seed replay did not complete");
    }
    require(std::filesystem::is_regular_file(root / "store" / "_PipelineCache" / "PREP00001.shaders") &&
                seed.log.find(Released) == std::string::npos,
            "the seed replay did not save a shader store, or released pipelines without one", seed);

    const auto released = run("release");
    require(released.completed && released.dump == seed.dump &&
                released.log.find("Shader cache: loaded ") != std::string::npos &&
                released.log.find("Shader cache: loaded 0 programs") == std::string::npos &&
                released.log.find(Released) != std::string::npos,
            "the warm replay did not release its warmed compute pipelines and give the same output", released);

    setVariable("KYTY_PIPELINE_WARMUP_RELEASE", "0");
    const auto kept = run("keep");
    require(kept.completed && kept.dump == seed.dump && kept.log.find(Released) == std::string::npos,
            "with KYTY_PIPELINE_WARMUP_RELEASE=0 the warm replay released pipelines or changed its output", kept);

    if (std::getenv("APS5_REPLAY_KEEP_ARTIFACTS") == nullptr) {
        std::filesystem::remove_all(root);
    } else {
        std::cout << "warm-up release replay files: " << root << '\n';
    }
    std::cout << "kyty_shim_warmup_release: ok (warmed compute pipelines released and created again with the same "
                 "output; kept with the setting off)\n";
    return 0;
}

int rtStatsCache(const std::filesystem::path& tool, const std::filesystem::path& root) {
    setVariable("KYTY_NATIVE_RT", "1");
    setVariable("KYTY_RT_STATS", "0");
    setVariable("KYTY_GENERIC_COMPUTE_VARIANT", "0");
    setVariable("KYTY_SHADER_VARIANT_LOG", "1");
    setVariable("KYTY_ASYNC_PIPELINES", "0");
    setVariable("KYTY_GPU_PIPELINE", "0");
    const auto dispatches = std::span<const Dispatch>(PreparedDispatches.data(), 1);
    const auto require = [&](bool condition, const char* message, const Replay& result) {
        if (condition) return;
        std::cerr << "RT statistics cache replay files: " << root << '\n';
        printTail(result.log);
        throw std::runtime_error(message);
    };
    const auto run = [&](const char* scenario, const char* phase, bool wait_manifest) {
        return preparedReplay(tool, root, scenario, phase, dispatches, wait_manifest, false);
    };
    const auto loadedUseOrder = [](const Replay& result, const std::filesystem::path& path) {
        const auto start = result.log.find("1 shaders used in 1 earlier sessions go first");
        if (start == std::string::npos) return false;
        const auto line = std::string_view(result.log).substr(start, result.log.find('\n', start) - start);
        return line.find("(" + path.string() + ")") != std::string_view::npos;
    };

    setVariable("KYTY_PIPELINE_MANIFEST", "0");
    setVariable("KYTY_RECORD_PIPELINE_MANIFEST", "0");
    setVariable("ANYPS5_NO_SHADER_CACHE", "0");
    const auto store_seed = run("store", "normal-seed", false);
    if (!store_seed.completed) {
        std::cerr << "RT statistics cache replay files: " << root << '\n';
        printTail(store_seed.log);
        if (store_seed.log.find("asks for native ray tracing") != std::string::npos ||
            vulkanUnavailable(store_seed)) return 77;
        throw std::runtime_error("the normal shader-store seed replay did not complete");
    }
    const auto store = root / "store" / "_PipelineCache";
    const auto default_store = store / "PREP00001.shaders";
    require(std::filesystem::is_regular_file(default_store), "the normal run did not save a shader store", store_seed);
    const auto store_bytes = readFile(default_store);
    require(!store_bytes.empty(), "the normal shader store is empty", store_seed);
    const auto normal_driver = (std::filesystem::path("_PipelineCache") / "PREP00001").string();
    const auto stats_driver = (std::filesystem::path("_PipelineCache") / "rt-stats" / "PREP00001").string();
    const bool binaries = store_seed.log.find("Vulkan pipeline binaries: ") != std::string::npos;
    const auto driverSelected = [&](const Replay& result, const std::string& prefix) {
        if (!binaries) return result.log.find("Vulkan pipeline cache: initializing " + prefix) != std::string::npos;
        const auto path = prefix + "_01.00.compute-v1";
        const auto folder = root / "store" / path;
        return result.log.find("Vulkan pipeline binaries: " + path) != std::string::npos &&
               std::filesystem::is_directory(folder) && !std::filesystem::is_empty(folder);
    };
    require(driverSelected(store_seed, normal_driver),
            "the normal run did not select and populate its Vulkan pipeline cache", store_seed);
    const auto normal_store_files = cacheFiles(store);

    setVariable("KYTY_RT_STATS", "1");
    const auto store_stats = run("store", "stats", false);
    require(store_stats.completed && store_stats.dump == store_seed.dump &&
                store_stats.log.find("native ray tracing on") != std::string::npos &&
                cacheFiles(store) == normal_store_files &&
                std::filesystem::is_regular_file(store / "rt-stats" / "PREP00001.shaders") &&
                !readFile(store / "rt-stats" / "PREP00001.shaders").empty() &&
                driverSelected(store_stats, stats_driver) &&
                count(store_stats.log, BuildLine) != 0,
            "the statistics run changed the normal shader or Vulkan pipeline cache", store_stats);

    setVariable("KYTY_RT_STATS", "0");
    const auto store_warm = run("store", "normal-warm", false);
    require(store_warm.completed && store_warm.dump == store_seed.dump &&
                store_warm.log.find("Shader cache: loaded ") != std::string::npos &&
                store_warm.log.find("Shader cache: loaded 0 programs") == std::string::npos &&
                store_warm.log.find("Shader cache: replacing ") == std::string::npos &&
                (!binaries || store_warm.log.find("[kyty-pipeline-compile] kind=compute") == std::string::npos),
            "the normal shader store did not load warm after the statistics run", store_warm);

    setVariable("ANYPS5_NO_SHADER_CACHE", "1");
    setVariable("KYTY_PIPELINE_MANIFEST", "1");
    setVariable("KYTY_RECORD_PIPELINE_MANIFEST", "1");
    const auto cache = root / "manifest" / "_PipelineCache";
    const auto normal_use = cache / "PREP00001_01.00.use";
    const auto stats_use = cache / "rt-stats" / "PREP00001_01.00.use";
    writeFile(normal_use, "# kyty shader use order v1\nS\n1111111111111111\n");
    const auto manifest_seed = run("manifest", "normal-seed", false);
    require(manifest_seed.completed &&
                loadedUseOrder(manifest_seed, std::filesystem::path("_PipelineCache") / normal_use.filename()),
            "the normal manifest run did not read its use order", manifest_seed);
    const auto default_manifest = cache / "PREP00001_01.00.kpm";
    const auto default_code = cache / "PREP00001_01.00.code";
    require(std::filesystem::is_regular_file(default_manifest) && std::filesystem::is_regular_file(default_code),
            "the normal run did not save its pipeline manifest and code", manifest_seed);
    const auto manifest_bytes = readFile(default_manifest);
    const auto normal_manifest_files = cacheFiles(cache);
    const auto code_bytes = readFile(default_code);

    writeFile(stats_use, "# kyty shader use order v1\nS\n2222222222222222\n");
    setVariable("KYTY_RT_STATS", "1");
    const auto manifest_stats = run("manifest", "stats", false);
    require(manifest_stats.completed && manifest_stats.dump == manifest_seed.dump &&
                cacheFiles(cache) == normal_manifest_files &&
                loadedUseOrder(manifest_stats, std::filesystem::path("_PipelineCache") / "rt-stats" / stats_use.filename()) &&
                manifest_stats.log.find("Vulkan pipeline cache: initializing " + stats_driver) != std::string::npos &&
                readFile(default_manifest) == manifest_bytes && readFile(default_code) == code_bytes &&
                std::filesystem::is_regular_file(cache / "rt-stats" / "PREP00001_01.00.kpm") &&
                std::filesystem::is_regular_file(cache / "rt-stats" / "PREP00001_01.00.code"),
            "the statistics run changed the normal pipeline manifest or code store", manifest_stats);

    setVariable("KYTY_RT_STATS", "0");
    const auto manifest_warm = run("manifest", "normal-warm", true);
    require(manifest_warm.completed && manifest_warm.dump == manifest_seed.dump &&
                manifest_warm.log.find("Pipeline manifest: 1 modules, 0 pipelines in ") != std::string::npos &&
                manifest_warm.log.find("Pipeline manifest: wrote ") == std::string::npos &&
                readFile(default_manifest) == manifest_bytes,
            "the normal pipeline manifest did not load warm after the statistics run", manifest_warm);

    if (std::getenv("APS5_REPLAY_KEEP_ARTIFACTS") == nullptr) {
        std::filesystem::remove_all(root);
    } else {
        std::cout << "RT statistics cache replay files: " << root << '\n';
    }
    std::cout << "kyty_shim_rt_stats_cache_isolation: ok (normal shader store and manifest stayed warm)\n";
    return 0;
}

struct DirectReplay {
    int         status = 0;
    std::string log;
};

std::string hashFrom(const std::string& log) {
    const auto at = log.find("\"output_hashes\":[");
    if (at == std::string::npos) return {};
    const auto hashAt = log.find("\"hash\":\"", at);
    if (hashAt == std::string::npos) return {};
    const auto begin = hashAt + 8;
    const auto end   = log.find('"', begin);
    return end == std::string::npos ? std::string {} : log.substr(begin, end - begin);
}

DirectReplay replayDirect(const std::filesystem::path& tool, const std::filesystem::path& capture,
                          std::string_view extra) {
    const auto log = capture / "replay.log";
    const auto command = quote(tool) + " " + quote(capture) +
                         " --strict --no-synthesize --repeat 1 --cold-pipelines --output-hash " +
                         std::to_string(Output) + ":64 " + std::string(extra) + " > " + quote(log) + " 2>&1";
    std::fflush(nullptr);
#ifdef _WIN32
    const int status = std::system(('"' + command + '"').c_str());
#else
    const int status = std::system(command.c_str());
#endif
    return {status, readFile(log)};
}

int captureRecords(const std::filesystem::path& tool, const std::filesystem::path& root) {
    using AgcDriver::FrameCallKind;
    const auto directory = root / "capture-records";
    const auto capture = directory / "capture";
    std::filesystem::create_directories(directory);
    {
        AgcDriver::FrameCaptureWriter writer(capture);
        const std::vector<std::byte> page(0x1000, std::byte{0x5a});
        writer.WriteRange(GuestBase, page.size(), AgcDriver::FrameRangeKind::Watched, 3,
                          AgcDriver::FrameRangeAccess::Readable | AgcDriver::FrameRangeAccess::Writable);
        writer.WriteSnapshot(GuestBase, page);
        writer.WriteReference(0, Output, std::span<const std::byte>(page).first(16));
        std::uint64_t ordinal = 0;
        const auto emit = [&](AgcDriver::FrameCall call) {
            call.ordinal = ++ordinal;
            call.thread = 1;
            writer.WriteCall(call);
        };
        emit({.kind = FrameCallKind::FrameStart, .values = {1}});
        AgcDriver::FrameCall bind;
        bind.kind = FrameCallKind::SparseBind;
        bind.address = GuestBase;
        bind.size = page.size();
        bind.queue = 2;
        bind.values = {static_cast<std::uint64_t>(AgcDriver::FrameSparseResourceKind::GuestRange), 9, GuestBase,
                       page.size(), 4096, 3, 0, 1, 2,
                       AgcDriver::FrameSparseBindFlags::Bind | AgcDriver::FrameSparseBindFlags::RendererObserved |
                           AgcDriver::FrameSparseBindFlags::GuestRange | AgcDriver::FrameSparseBindFlags::VirtualPages,
                       0};
        emit(bind);
        AgcDriver::FrameCall captureCall;
        captureCall.kind = FrameCallKind::ShaderCapture;
        captureCall.values = {2, 0, 0x817d9d2f8e73938dull, 7, 64, 64, 0,
                              4, 2, 1,
                              8, 1, 1,
                              16, 1, 1,
                              GuestBase + 0x800, 5, 2, 1, 0,
                              2, 1, 0, 0, 0,
                              12, 3,
                              AgcDriver::FrameIndirectFlags::SourceAddress | AgcDriver::FrameIndirectFlags::CapturedBytes};
        captureCall.values.push_back(5);
        captureCall.values.push_back(2);
        captureCall.values.push_back(1);
        emit(captureCall);
        AgcDriver::FrameCall remap;
        remap.kind = FrameCallKind::SparseBind;
        remap.values = {0, 0, GuestBase, page.size(), 4096, 4, 0, 1, 0,
                        AgcDriver::FrameSparseBindFlags::RemapBoundary | AgcDriver::FrameSparseBindFlags::GuestRange, 1};
        emit(remap);
        AgcDriver::FrameCall memory;
        memory.kind = FrameCallKind::Memory;
        memory.flags = AgcDriver::FrameMemoryFlags::RemapSnapshot;
        memory.values = {2, 0};
        emit(memory);
        emit({.kind = FrameCallKind::DisplayBuffer,
              .address = Output,
              .values = {0, 0x8000000022000000ull, 2, 2, 0, 0, 0, 0, 0}});
        emit({.kind = FrameCallKind::End, .values = {}});
        writer.Finish("{\"magic\":\"aps5-frame-capture 1\",\"calls_format\":4,\"source\":\"synthetic\","
                      "\"device\":\"synthetic RADV\",\"device_identity\":{\"vendor_id\":4098,\"device_id\":26591,"
                      "\"driver_version\":33562624,\"driver_id\":3,\"api_version\":4206592,\"queue_family\":1,"
                      "\"device_type\":2,\"subgroup_size\":64,\"capabilities\":27,"
                      "\"pipeline_cache_uuid\":\"000102030405060708090a0b0c0d0e0f\","
                      "\"name\":\"synthetic RADV\",\"driver_name\":\"radv\",\"driver_info\":\"synthetic\"},"
                      "\"expected\":{\"references\":[{\"index\":0,\"address\":131072,\"width\":2,\"height\":2,"
                      "\"bytes\":16,\"hash\":\"0000000000000000\"}]},\"remaps\":1}\n");
    }
    const auto log = directory / "report.log";
    const auto command = quote(tool) + " " + quote(capture) + " --capture-report > " + quote(log) + " 2>&1";
    std::fflush(nullptr);
#ifdef _WIN32
    const int status = std::system(('"' + command + '"').c_str());
#else
    const int status = std::system(command.c_str());
#endif
    const auto report = readFile(log);
    if (status != 0 || report.find("\"sparse_binds\":2") == std::string::npos ||
        report.find("\"remap_boundaries\":1") == std::string::npos ||
        report.find("\"vendor_id\":4098") == std::string::npos ||
        report.find("\"args_bytes\":12") == std::string::npos ||
        report.find("\"args_words\":3") == std::string::npos ||
        report.find("\"renderer_observed\":true") == std::string::npos) {
        std::cerr << "capture record replay files: " << directory << '\n' << report << '\n';
        throw std::runtime_error("the capture report omitted sparse, remap, device or indirect records");
    }
    if (std::getenv("APS5_REPLAY_KEEP_ARTIFACTS") == nullptr) std::filesystem::remove_all(root);
    std::cout << "kyty_shim_frame_capture_records: ok (sparse bind/unbind, remap boundary, device identity, indirect arguments, reference manifest)\n";
    return 0;
}

int remapReplay(const std::filesystem::path& tool, const std::filesystem::path& root) {
    using AgcDriver::FrameCallKind;
    const auto directory = root / "remap-replay";
    const auto capture = directory / "capture";
    std::filesystem::create_directories(directory);
    constexpr std::uint64_t RangeA = GuestBase;
    constexpr std::uint64_t RangeB = GuestBase + 0x30000;
    constexpr std::uint64_t RangeC = GuestBase + 0x60000;
    std::vector<std::byte> first(0x4000, std::byte{0x5a});
    std::vector<std::byte> second(0x4000);
    std::vector<std::byte> third(0x4000);
    for (std::size_t index = 0; index < second.size(); ++index) {
        second[index] = static_cast<std::byte>((index * 37u + 11u) & 0xffu);
        third[index] = static_cast<std::byte>((index * 73u + 29u) & 0xffu);
    }
    const auto hashOf = [](std::span<const std::byte> bytes) {
        char text[32];
        std::snprintf(text, sizeof(text), "%016llx",
                      static_cast<unsigned long long>(AgcDriver::FrameContentHash(bytes)));
        return std::string(text);
    };
    std::array<std::byte, 16> delta {};
    for (std::size_t index = 0; index < delta.size(); ++index) delta[index] = static_cast<std::byte>(0xa0u + index);
    const auto firstHash = hashOf(std::span<const std::byte>(first).first(16));
    const auto secondHash = hashOf(delta);
    const auto secondTailHash = hashOf(std::span<const std::byte>(second).subspan(16, 16));
    const auto thirdHash = hashOf(std::span<const std::byte>(third).first(16));
    {
        AgcDriver::FrameCaptureWriter writer(capture);
        const auto range = [&](std::uint64_t address, const std::vector<std::byte>& page, std::uint64_t group) {
            writer.WriteRange(address, page.size(), AgcDriver::FrameRangeKind::Watched, 3,
                              AgcDriver::FrameRangeAccess::Readable | AgcDriver::FrameRangeAccess::Writable, group);
        };
        range(RangeA, first, 0);
        range(RangeB, second, 1);
        range(RangeC, third, 2);
        writer.WriteSnapshot(0, RangeA, first);
        writer.WriteSnapshot(1, RangeB, second);
        writer.WriteSnapshot(2, RangeC, third);
        std::uint64_t ordinal = 0;
        const auto emit = [&](AgcDriver::FrameCall call) {
            call.ordinal = ++ordinal;
            call.thread = 1;
            writer.WriteCall(call);
        };
        emit({.kind = FrameCallKind::FrameStart, .values = {0}});
        AgcDriver::FrameCall memory;
        memory.kind = FrameCallKind::Memory;
        memory.values = {0, 0};
        emit(memory);
        const auto boundary = [&](std::uint64_t group, std::uint64_t superseded, std::uint64_t address,
                                  const std::vector<std::byte>& page) {
            AgcDriver::FrameCall remap;
            remap.kind = FrameCallKind::SparseBind;
            remap.address = address;
            remap.size = page.size();
            remap.values = {static_cast<std::uint64_t>(AgcDriver::FrameSparseResourceKind::GuestRange), group,
                            address, page.size(), 4096, group, 0, 1, 0,
                            AgcDriver::FrameSparseBindFlags::RemapBoundary | AgcDriver::FrameSparseBindFlags::GuestRange,
                            superseded};
            emit(remap);
            AgcDriver::FrameCall snapshot;
            snapshot.kind = FrameCallKind::Memory;
            snapshot.flags = AgcDriver::FrameMemoryFlags::RemapSnapshot;
            snapshot.values = {group, 0};
            emit(snapshot);
        };
        boundary(1, 0, RangeB, second);
        writer.WriteDelta(1, 0, RangeB, delta);
        boundary(2, 1, RangeC, third);
        emit({.kind = FrameCallKind::End, .values = {}});
        writer.Finish("{\"magic\":\"aps5-frame-capture 1\",\"calls_format\":4,\"source\":\"synthetic\","
                      "\"arena_base\":65536,\"arena_bytes\":1082331693056,\"remaps\":2,"
                      "\"memory_complete\":true,\"expected\":{\"references\":[]}}\n");
    }
    const auto log = capture / "replay.log";
    const auto command = quote(tool) + " " + quote(capture) +
                         " --strict --no-synthesize --repeat 1 --cold-pipelines"
                         " --output-hash " + std::to_string(RangeA) + ":16"
                         " --output-hash " + std::to_string(RangeB) + ":16"
                         " --output-hash " + std::to_string(RangeB + 16) + ":16"
                         " --output-hash " + std::to_string(RangeC) + ":16 > " + quote(log) + " 2>&1";
    std::fflush(nullptr);
#ifdef _WIN32
    const int status = std::system(('"' + command + '"').c_str());
#else
    const int status = std::system(command.c_str());
#endif
    const auto result = readFile(log);
    if (result.find("no mirror") != std::string::npos || result.find("sparse address space") != std::string::npos ||
        result.find("cannot run on this GPU") != std::string::npos) {
        std::cout << "kyty_shim_remap_replay: skipped (no usable sparse mirror)\n";
        return 77;
    }
    const auto addressHash = [](std::uint64_t address, const std::string& hash) {
        char text[160];
        std::snprintf(text, sizeof(text), "\"address\":\"%llx\",\"bytes\":16,\"hash\":\"%s\"",
                      static_cast<unsigned long long>(address), hash.c_str());
        return std::string(text);
    };
    if (status != 0 || result.find(addressHash(RangeA, firstHash)) == std::string::npos ||
        result.find(addressHash(RangeB, secondHash)) == std::string::npos ||
        result.find(addressHash(RangeB + 16, secondTailHash)) == std::string::npos ||
        result.find(addressHash(RangeC, thirdHash)) == std::string::npos ||
        result.find("\"remap_boundaries\":2") == std::string::npos) {
        std::cerr << "remap replay files: " << directory << '\n' << result << '\n';
        throw std::runtime_error("the group-tagged remap replay did not restore every boundary snapshot");
    }
    // A boundary group whose new backing is all zero has no Snapshot chunk.
    // The Range chunk must still be cleared, otherwise the previous group's
    // bytes survive at the same address.
    {
        const auto zeroDirectory = directory / "zero-page" / "capture";
        std::filesystem::create_directories(zeroDirectory.parent_path());
        std::vector<std::byte> zeros(0x4000, std::byte{0});
        AgcDriver::FrameCaptureWriter writer(zeroDirectory);
        writer.WriteRange(RangeA, first.size(), AgcDriver::FrameRangeKind::Watched, 3,
                          AgcDriver::FrameRangeAccess::Readable | AgcDriver::FrameRangeAccess::Writable, 0);
        writer.WriteRange(RangeA, first.size(), AgcDriver::FrameRangeKind::Watched, 3,
                          AgcDriver::FrameRangeAccess::Readable | AgcDriver::FrameRangeAccess::Writable, 1);
        writer.WriteSnapshot(0, RangeA, first);
        writer.WriteSnapshot(1, RangeA, zeros);
        std::uint64_t ordinal = 0;
        const auto emit = [&](AgcDriver::FrameCall call) {
            call.ordinal = ++ordinal;
            call.thread = 1;
            writer.WriteCall(call);
        };
        emit({.kind = FrameCallKind::FrameStart, .values = {0}});
        AgcDriver::FrameCall memory;
        memory.kind = FrameCallKind::Memory;
        memory.values = {0, 0};
        emit(memory);
        AgcDriver::FrameCall remap;
        remap.kind = FrameCallKind::SparseBind;
        remap.address = RangeA;
        remap.size = zeros.size();
        remap.values = {static_cast<std::uint64_t>(AgcDriver::FrameSparseResourceKind::GuestRange), 1,
                        RangeA, zeros.size(), 4096, 1, 0, 1, 0,
                        AgcDriver::FrameSparseBindFlags::RemapBoundary | AgcDriver::FrameSparseBindFlags::GuestRange,
                        0};
        emit(remap);
        AgcDriver::FrameCall boundary;
        boundary.kind = FrameCallKind::Memory;
        boundary.flags = AgcDriver::FrameMemoryFlags::RemapSnapshot;
        boundary.values = {1, 0};
        emit(boundary);
        emit({.kind = FrameCallKind::End, .values = {}});
        writer.Finish("{\"magic\":\"aps5-frame-capture 1\",\"calls_format\":4,\"source\":\"synthetic\","
                      "\"arena_base\":65536,\"arena_bytes\":1082331693056,\"remaps\":1,"
                      "\"memory_complete\":true,\"expected\":{\"references\":[]}}\n");
        const auto zeroLog = zeroDirectory / "replay.log";
        const auto zeroCommand = quote(tool) + " " + quote(zeroDirectory) +
                                 " --strict --no-synthesize --repeat 1 --cold-pipelines --output-hash " +
                                 std::to_string(RangeA) + ":16 > " + quote(zeroLog) + " 2>&1";
        const int zeroStatus = std::system(zeroCommand.c_str());
        const auto zeroResult = readFile(zeroLog);
        const auto zeroExpected = addressHash(RangeA, hashOf(std::span<const std::byte>(zeros).first(16)));
        if (zeroStatus != 0 || zeroResult.find(zeroExpected) == std::string::npos ||
            zeroResult.find("\"remap_boundaries\":1") == std::string::npos) {
            std::cerr << "zero-page remap files: " << zeroDirectory << '\n' << zeroResult << '\n';
            throw std::runtime_error("an all-zero boundary group retained the previous bytes");
        }
    }

    // A duplicate boundary group must be refused in strict mode, not replayed
    // as if the second epoch were continuous with the first.
    {
        const auto duplicate = directory / "duplicate-group" / "capture";
        std::filesystem::create_directories(duplicate.parent_path());
        AgcDriver::FrameCaptureWriter writer(duplicate);
        writer.WriteRange(RangeA, first.size(), AgcDriver::FrameRangeKind::Watched, 3,
                          AgcDriver::FrameRangeAccess::Readable | AgcDriver::FrameRangeAccess::Writable, 0);
        writer.WriteRange(RangeB, second.size(), AgcDriver::FrameRangeKind::Watched, 3,
                          AgcDriver::FrameRangeAccess::Readable | AgcDriver::FrameRangeAccess::Writable, 1);
        writer.WriteSnapshot(0, RangeA, first);
        writer.WriteSnapshot(1, RangeB, second);
        std::uint64_t ordinal = 0;
        const auto emit = [&](AgcDriver::FrameCall call) {
            call.ordinal = ++ordinal;
            call.thread = 1;
            writer.WriteCall(call);
        };
        emit({.kind = FrameCallKind::FrameStart, .values = {0}});
        AgcDriver::FrameCall memory;
        memory.kind = FrameCallKind::Memory;
        memory.values = {0, 0};
        emit(memory);
        for (int pass = 0; pass < 2; ++pass) {
            AgcDriver::FrameCall remap;
            remap.kind = FrameCallKind::SparseBind;
            remap.address = RangeB;
            remap.size = second.size();
            remap.values = {static_cast<std::uint64_t>(AgcDriver::FrameSparseResourceKind::GuestRange), 1,
                            RangeB, second.size(), 4096, 1, 0, 1, 0,
                            AgcDriver::FrameSparseBindFlags::RemapBoundary | AgcDriver::FrameSparseBindFlags::GuestRange,
                            static_cast<std::uint64_t>(pass)};
            emit(remap);
            AgcDriver::FrameCall boundary;
            boundary.kind = FrameCallKind::Memory;
            boundary.flags = AgcDriver::FrameMemoryFlags::RemapSnapshot;
            boundary.values = {1, 0};
            emit(boundary);
        }
        emit({.kind = FrameCallKind::End, .values = {}});
        writer.Finish("{\"magic\":\"aps5-frame-capture 1\",\"calls_format\":4,\"source\":\"synthetic\","
                      "\"arena_base\":65536,\"arena_bytes\":1082331693056,\"remaps\":2,"
                      "\"memory_complete\":true,\"expected\":{\"references\":[]}}\n");
        const auto badLog = duplicate / "replay.log";
        const auto badCommand = quote(tool) + " " + quote(duplicate) +
                                " --strict --no-synthesize --repeat 1 --cold-pipelines > " + quote(badLog) + " 2>&1";
        const int badStatus = std::system(badCommand.c_str());
        const auto badResult = readFile(badLog);
        if (badStatus == 0 || badResult.find("refusing to fabricate continuity") == std::string::npos) {
            std::cerr << "duplicate remap replay files: " << duplicate << '\n' << badResult << '\n';
            throw std::runtime_error("a duplicate remap group was not refused");
        }
    }
    if (std::getenv("APS5_REPLAY_KEEP_ARTIFACTS") == nullptr) std::filesystem::remove_all(root);
    std::cout << "kyty_shim_remap_replay: ok (two boundaries, every post-remap group restored; duplicate refused)\n";
    return 0;
}


int shaderDifferential(const std::filesystem::path& tool, const std::filesystem::path& root) {
    setVariable("KYTY_GUEST_MIRROR", "0");
    const auto directory = root / "shader-differential";
    std::filesystem::create_directories(directory);
    const auto buffer = std::array<std::uint32_t, 4>{static_cast<std::uint32_t>(Output),
                                                      static_cast<std::uint32_t>(Output >> 32u), 16u,
                                                      0xfacu | (Format32UInt << 12u) | (1u << 24u) | (3u << 28u)};
    const auto uint_c = tsharp(UintC);
    std::array<std::uint32_t, 16> user {};
    std::ranges::copy(uint_c, user.begin());
    std::ranges::copy(buffer, user.begin() + 8);
    makeDirectCapture(directory / "capture", DirectLoad, user, {}, {}, true);
    makeDirectCapture(directory / "capture-mutated", DirectLoad, user, {}, {}, true, 0x9e3779b9u);

    const auto reportLog = directory / "capture-report.log";
    const auto reportCommand = quote(tool) + " " + quote(directory / "capture") + " --capture-report > " +
                               quote(reportLog) + " 2>&1";
    if (std::system(reportCommand.c_str()) != 0) {
        std::cerr << "capture report replay files: " << directory << '\n' << readFile(reportLog) << '\n';
        throw std::runtime_error("the capture report did not complete");
    }
    const auto report = readFile(reportLog);
    if (report.find("\"shader_captures\":[{\"ordinal\"") == std::string::npos ||
        report.find("\"descriptor_states\":1") == std::string::npos ||
        report.find("\"pipeline_keys\":1") == std::string::npos) {
        std::cerr << "capture report replay files: " << directory << '\n' << report << '\n';
        throw std::runtime_error("the capture report omitted the shader, pipeline or descriptor records");
    }

    std::vector<std::uint32_t> twin(DirectLoad.begin(), DirectLoad.end());
    writeFile(directory / "twin.bin", std::string_view(reinterpret_cast<const char*>(twin.data()), twin.size() * 4u));
    char hashText[32];
    std::snprintf(hashText, sizeof(hashText), "%016llx", static_cast<unsigned long long>(fnvHash(DirectLoad)));

    const auto baseline = replayDirect(tool, directory / "capture", {});
    if (baseline.status != 0 || hashFrom(baseline.log).empty()) {
        std::cerr << "shader differential replay files: " << directory << '\n' << baseline.log << '\n';
        if (vulkanUnavailable(Replay {.status = baseline.status, .log = baseline.log})) return 77;
        throw std::runtime_error("the baseline direct-dispatch replay did not produce an output hash");
    }
    const auto baselineHash = hashFrom(baseline.log);

    const auto twinRun = replayDirect(tool, directory / "capture",
                                      "--shader-replace \"" + std::string(hashText) + ":" + (directory / "twin.bin").string() + "\"");
    if (twinRun.status != 0 || hashFrom(twinRun.log) != baselineHash) {
        std::cerr << "shader differential replay files: " << directory << '\n' << twinRun.log << '\n';
        throw std::runtime_error("replaying an identical replacement shader changed the output");
    }

    const auto mutatedRun = replayDirect(tool, directory / "capture-mutated", {});
    const auto mutatedHash = hashFrom(mutatedRun.log);
    if (mutatedRun.status != 0 || mutatedHash.empty() || mutatedHash == baselineHash) {
        std::cerr << "shader differential replay files: " << directory << '\n' << mutatedRun.log << '\n';
        throw std::runtime_error("a changed input did not change the differential output hash");
    }

    std::cout << "kyty_shim_shader_differential: ok (capture report, identical twin output, changed input detected)\n";
    return 0;
}

}

int main(int argc, char** argv) {
    try {
        if (argc == 4 && std::strcmp(argv[2], "--direct-captures") == 0) return directCaptures(argv[3]);
        if (argc != 2 && (argc != 3 || (std::strcmp(argv[2], "--prepared") != 0 &&
                                          std::strcmp(argv[2], "--rt-stats-cache") != 0 &&
                                          std::strcmp(argv[2], "--warmup-release") != 0 &&
                                          std::strcmp(argv[2], "--heap-images") != 0 &&
                                          std::strcmp(argv[2], "--heap-forms") != 0 &&
                                          std::strcmp(argv[2], "--capture-records") != 0 &&
                                          std::strcmp(argv[2], "--remap-replay") != 0 &&
                                          std::strcmp(argv[2], "--shader-differential") != 0))) {
            throw std::runtime_error("usage: kyty_shim_generic_compute_replay_tests <agc_frame_replay> "
                                     "[--prepared|--rt-stats-cache|--warmup-release|--heap-images|--heap-forms|--capture-records|--remap-replay|--shader-differential]");
        }
        const std::filesystem::path tool = argv[1];
        const auto root = std::filesystem::temp_directory_path() /
                          ("kyty-generic-compute-replay-" +
                           std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(root);
        if (argc == 3) {
            if (std::strcmp(argv[2], "--heap-images") == 0) return heap_images::run(tool, root);
            if (std::strcmp(argv[2], "--heap-forms") == 0) return heap_images::forms(tool, root);
            if (std::strcmp(argv[2], "--prepared") == 0) return prepared(tool, root);
            if (std::strcmp(argv[2], "--warmup-release") == 0) return warmupRelease(tool, root);
            if (std::strcmp(argv[2], "--capture-records") == 0) return captureRecords(tool, root);
            if (std::strcmp(argv[2], "--remap-replay") == 0) return remapReplay(tool, root);
            if (std::strcmp(argv[2], "--shader-differential") == 0) return shaderDifferential(tool, root);
            return rtStatsCache(tool, root);
        }
        const bool vulkan_required = std::getenv("ANYPS5_REQUIRE_VULKAN") != nullptr;
        setVariable("KYTY_SHADER_VARIANT_LOG", "1");
        const auto expected = replay(tool, root, "specialized", "0");
        if (!expected.completed) {
            std::cerr << "specialized replay did not complete" << (vulkan_required ? "" : "; skipping (no usable Vulkan device?)")
                      << '\n';
            printTail(expected.log);
            return vulkan_required ? 1 : 77;
        }
        const auto result = replay(tool, root, "generic", "1");
        const auto builds = count(result.log, BuildLine);
        const auto serves = count(result.log, ServeLine);
        const auto widens = count(result.log, WidenLine);
        std::string failure;
        if (!result.completed) {
            failure = "the replay with generic variants failed";
        } else if (result.frame != expected.frame) {
            failure = "a dispatch run on a generic variant wrote other bytes than its specialized module";
        } else if (count(expected.log, BuildLine) != 4 || count(expected.log, ServeLine) != 0) {
            failure = "with generic variants off, the four shapes should build four modules and serve none (" +
                      std::to_string(count(expected.log, BuildLine)) + " builds)";
        } else if (builds != 2 || serves != 2 || widens != 1) {
            failure = "the plain tables and the mixed table should run on built modules, and the first Uint table "
                      "should build the widened shape (" + std::to_string(builds) + " builds, " +
                      std::to_string(serves) + " serves, " + std::to_string(widens) + " widened)";
        }
        if (!failure.empty()) {
            std::cerr << failure << '\n';
            printTail(result.log);
            return 1;
        }
        std::filesystem::remove_all(root);
        std::cout << "kyty_shim_generic_compute_replay: ok (" << builds
                  << " builds, " << serves << " serves, " << widens << " widened)\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
