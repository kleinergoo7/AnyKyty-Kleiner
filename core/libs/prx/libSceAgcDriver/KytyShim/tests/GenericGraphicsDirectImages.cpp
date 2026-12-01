#include "prx/libSceAgcDriver/Execution/include/FrameCapture.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

constexpr std::uint64_t GuestBase = 0x200800000;
constexpr std::uint64_t Block = 0x10000;
constexpr std::uint64_t VertexHeader = GuestBase + 0x100;
constexpr std::uint64_t PixelHeader = GuestBase + 0x300;
constexpr std::uint64_t VertexCode = GuestBase + 0x800;
constexpr std::uint64_t PixelCode = GuestBase + 0x900;
constexpr std::uint64_t Commands = GuestBase + 0x1000;
constexpr std::uint64_t Depth = GuestBase + Block;
constexpr std::uint64_t Color = GuestBase + 6 * Block;
constexpr std::uint64_t Texels = GuestBase + 12 * Block;
constexpr std::uint64_t Output = Texels + 0x1000;
constexpr std::uint64_t GuestBytes = 14 * Block;
constexpr std::uint32_t OutBytes = 16;
constexpr std::uint32_t Width = 64;
constexpr std::uint32_t Height = 4;
constexpr std::uint32_t TextureWidth = 16;
constexpr std::uint32_t Image2D = 9;
constexpr std::uint32_t Format32UInt = 20;
constexpr std::uint32_t Rgba8UNorm = 56;
constexpr std::uint32_t Rgba8UInt = 60;
constexpr std::uint32_t Rgba8SInt = 61;
constexpr std::uint32_t Rgba8Srgb = 130;
constexpr std::uint32_t Rgba16UScaled = 67;
constexpr std::uint32_t R32Float = 22;
constexpr std::uint32_t ClampSampler = 0x12;
constexpr std::uint32_t SkipDegamma = 1u << 31u;
constexpr std::uint32_t CompareEqual = 2u << 12u;
constexpr std::array<std::uint8_t, 4> Texel{0xc0, 0x40, 0x80, 0xff};
constexpr std::string_view BuildLine = "[kyty-variant] build stage=";
constexpr std::string_view PipelineLine = "[kyty-startup] runtime_pipeline";
constexpr std::string_view FirstDraw = "[kyty-startup] first_draw";
constexpr std::string_view ExactPath = "takes the exact path";

constexpr std::array<std::uint32_t, 13> PlainVertex{
    0x7e000d05, 0x080200f4, 0x10020300, 0x100202f4, 0x060202f3, 0x060400f3, 0x10040500,
    0x060404f3, 0x7e060280, 0x7e0802f2, 0xf80008cf, 0x04030201, 0xbf810000,
};

constexpr std::array<std::uint32_t, 21> SampleVertex{
    0x7e000d05, 0x080200f4, 0x10020300, 0x100202f4, 0x060202f3, 0x060400f3, 0x10040500,
    0x060404f3, 0x7e0c02f0, 0x7e0e02f0, 0xf09c0f08, 0x00820806, 0xbf8c3f70, 0x7e180280,
    0xe0781000, 0x8005080c, 0x7e060280, 0x7e0802f2, 0xf80008cf, 0x04030201, 0xbf810000,
};

constexpr std::array<std::uint32_t, 12> SamplePixel{
    0x7e0402f0, 0x7e0602f0, 0xf0800f08, 0x00400402, 0xbf8c3f70, 0x7e100280,
    0xe0781000, 0x80030408, 0x7e1202f2, 0xf800180f, 0x09090909, 0xbf810000,
};

constexpr std::array<std::uint32_t, 13> ComparePixel{
    0x7e0202f2, 0x7e0402f0, 0x7e0602f0, 0xf0bc0108, 0x00400401, 0xbf8c3f70, 0x7e100280,
    0xe0701000, 0x80030408, 0x7e1202f2, 0xf800180f, 0x09090909, 0xbf810000,
};

constexpr std::array<std::uint32_t, 4> ConstPixel{0x7e1202f2, 0xf800180f, 0x09090909, 0xbf810000};

enum class Stage { Pixel, Vertex, Compare };

struct Kind {
    const char* name;
    std::uint32_t format;
    std::uint32_t sampler;
    float depth = 0.0f;
};

std::uint32_t low(std::uint64_t address) {
    return static_cast<std::uint32_t>(address >> 8u);
}

std::uint32_t high(std::uint64_t address) {
    return static_cast<std::uint32_t>(address >> 40u);
}

std::uint32_t bits(float value) {
    return std::bit_cast<std::uint32_t>(value);
}

void append(std::vector<std::uint32_t>& words, std::uint32_t opcode, std::initializer_list<std::uint32_t> payload) {
    words.push_back(0xc0000000u | (static_cast<std::uint32_t>(payload.size() - 1) << 16u) | (opcode << 8u));
    words.insert(words.end(), payload);
}

std::array<std::uint32_t, 16> userData(const Kind& kind) {
    const auto base = Texels >> 8u;
    std::array<std::uint32_t, 16> words{
        static_cast<std::uint32_t>(base),
        static_cast<std::uint32_t>((base >> 32u) & 0xffu) | (kind.format << 20u) | (((TextureWidth - 1u) & 3u) << 30u),
        (TextureWidth - 1u) >> 2u,
        (kind.format == R32Float ? 0x204u : 0xfacu) | (Image2D << 28u),
        0u, 0u, 0u, 0u,
        kind.sampler, 0u, 0u, 0u,
        static_cast<std::uint32_t>(Output),
        static_cast<std::uint32_t>((Output >> 32u) & 0xffffu),
        OutBytes,
        0xfacu | (Format32UInt << 12u) | (1u << 24u) | (3u << 28u),
    };
    return words;
}

std::vector<std::uint32_t> drawWords(Stage stage, const Kind& kind) {
    std::vector<std::uint32_t> words;
    const std::pair<std::uint32_t, std::uint32_t> context[]{
        {0x2d5, 0x2000},
        {0x1b3, 0x302}, {0x1b4, 0x302}, {0x1b6, 0}, {0x207, 0}, {0x200, 0x72}, {0x203, 0},
        {0x2dc, 0xaa00}, {0x2f8, 0}, {0x293, 0},
        {0x80, 0}, {0x8d, 0}, {0x83, 0xffff},
        {0x2f9, 0x2d}, {0x313, 0x6000}, {0x30e, 0xffffffff}, {0x30f, 0xffffffff},
        {0x206, 0x43f}, {0x204, 0x80000}, {0x205, 0x240},
        {0x8e, 0xf}, {0x8f, 0xf}, {0x202, 0xcc0010},
        {0x1c4, 0}, {0x1c5, 9}, {0x1c3, 4}, {0x31c, 0x28628},
        {0x31b, 0}, {0x31d, 0}, {0x3b0, ((Width - 1u) << 14u) | (Height - 1u)},
        {0x3b8, 0x906c000}, {0x1e0, 0},
        {0xc, 0}, {0xd, (Height << 16u) | Width},
        {0x81, 0x80000000}, {0x82, (Height << 16u) | Width},
        {0x90, 0x80000000}, {0x91, (Height << 16u) | Width},
        {0x94, 0x80000000}, {0x95, (Height << 16u) | Width},
        {0x10f, bits(Width / 2.0f)}, {0x110, bits(Width / 2.0f)},
        {0x111, bits(-(Height / 2.0f))}, {0x112, bits(Height / 2.0f)},
        {0x113, bits(0.5f)}, {0x114, bits(0.25f)},
        {0xb4, 0}, {0xb5, bits(1.0f)},
        {0x2fe, 0}, {0x302, 0}, {0x306, 0}, {0x30a, 0},
        {0x318, low(Color)}, {0x390, high(Color)}, {0x292, 2},
        {0x000, 0}, {0x002, 0}, {0x007, ((Height - 1u) << 16u) | (Width - 1u)},
        {0x008, 0}, {0x009, bits(1.0f)}, {0x00a, 0}, {0x00b, 0},
        {0x010, 3}, {0x011, 0},
        {0x012, low(Depth)}, {0x014, low(Depth)}, {0x01a, high(Depth)}, {0x01c, high(Depth)},
        {0x013, 0}, {0x015, 0}, {0x01b, 0}, {0x01d, 0},
    };
    const std::uint32_t vertex_user = stage == Stage::Vertex ? 16u : 1u;
    const std::pair<std::uint32_t, std::uint32_t> shader[]{
        {0xc8, low(VertexCode)}, {0xc9, high(VertexCode)}, {0x8b, vertex_user << 1u},
        {0x008, low(PixelCode)}, {0x009, high(PixelCode)}, {0x00a, 0}, {0x00b, 16u << 1u},
    };
    const auto user = userData(kind);
    append(words, 0x79, {0x242, 4});
    for (const auto& [offset, value] : context) append(words, 0x69, {offset, value});
    for (const auto& [offset, value] : shader) append(words, 0x76, {offset, value});
    for (std::uint32_t i = 0; i < user.size(); ++i) {
        append(words, 0x76, {0x00c + i, stage == Stage::Vertex ? 0u : user[i]});
        if (stage == Stage::Vertex || i == 0u) append(words, 0x76, {0x08c + i, stage == Stage::Vertex ? user[i] : 0u});
    }
    append(words, 0x2d, {3, 2});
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

void writeShader(std::span<std::byte> memory, std::uint64_t address, std::uint64_t code, std::uint8_t type,
                 std::span<const std::uint32_t> words) {
    struct Header {
        Shader shader{};
        ShaderUserData user{};
        std::array<ShaderRegister, 4> registers{};
    };
    Header header{};
    header.shader.file_header = 0x34333231;
    header.shader.version = 0x18;
    header.shader.header_size = sizeof(Header);
    header.shader.shader_size = static_cast<std::uint32_t>(words.size_bytes());
    header.shader.code = reinterpret_cast<const void*>(code);
    header.shader.type = type;
    header.shader.user_data = reinterpret_cast<ShaderUserData*>(address + offsetof(Header, user));
    if (type == 1) {
        header.registers = {{{0x008, low(code)}, {0x009, high(code)}, {0x00b, 16u << 1u}, {0x00a, 0}}};
        header.shader.sh_registers = reinterpret_cast<ShaderRegister*>(address + offsetof(Header, registers));
        header.shader.num_sh_registers = static_cast<std::uint8_t>(header.registers.size());
    }
    write(memory, address, std::span<const Header>(&header, 1));
    write(memory, code, words);
}

void writeTexels(std::span<std::byte> memory, const Kind& kind) {
    if (kind.format == R32Float) {
        std::array<float, TextureWidth> texels{};
        texels.fill(kind.depth);
        write(memory, Texels, std::span<const float>(texels));
    } else if (kind.format == Rgba16UScaled) {
        std::array<std::uint16_t, TextureWidth * 4u> texels{};
        for (std::uint32_t i = 0; i < texels.size(); ++i) texels[i] = Texel[i % 4u];
        write(memory, Texels, std::span<const std::uint16_t>(texels));
    } else {
        std::array<std::uint8_t, TextureWidth * 4u> texels{};
        for (std::uint32_t i = 0; i < texels.size(); ++i) texels[i] = Texel[i % 4u];
        write(memory, Texels, std::span<const std::uint8_t>(texels));
    }
}

void makeCapture(const std::filesystem::path& path, Stage stage, const Kind& kind) {
    using AgcDriver::FrameCallKind;
    auto memory = std::vector<std::byte>(GuestBytes);
    const auto commands = drawWords(stage, kind);
    if (stage == Stage::Vertex) {
        writeShader(memory, VertexHeader, VertexCode, 2, SampleVertex);
        writeShader(memory, PixelHeader, PixelCode, 1, ConstPixel);
    } else {
        writeShader(memory, VertexHeader, VertexCode, 2, PlainVertex);
        writeShader(memory, PixelHeader, PixelCode, 1, stage == Stage::Pixel ? std::span<const std::uint32_t>(SamplePixel)
                                                                             : std::span<const std::uint32_t>(ComparePixel));
    }
    write(memory, Commands, std::span(commands));
    std::vector<std::uint32_t> depth((5 * Block) / sizeof(std::uint32_t), bits(0.75f));
    write(memory, Depth, std::span<const std::uint32_t>(depth));
    writeTexels(memory, kind);
    const std::vector<std::byte> pattern(OutBytes, std::byte{0xa5});
    write(memory, Output, std::span(pattern));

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
    emit({.kind = FrameCallKind::RegisterShader, .address = VertexHeader});
    emit({.kind = FrameCallKind::RegisterShader, .address = PixelHeader});
    emit({.kind = FrameCallKind::RegisterVideoOutput, .values = {7}});
    emit({.kind = FrameCallKind::DisplayBuffer, .address = Color,
          .values = {0, 0x8000000022000000ull, Width, Height, 0, 0, 0, 0, 0}});
    emit({.kind = FrameCallKind::FrameStart, .values = {1}});
    emit({.kind = FrameCallKind::Submit, .address = Commands, .size = commands.size()});
    emit({.kind = FrameCallKind::Flip, .accepted = 1, .cpuFlip = true, .values = {7, UINT64_MAX, 1, 0}});
    emit({.kind = FrameCallKind::End, .accepted = 2});
    writer.Finish("{\"magic\":\"aps5-frame-capture 1\",\"arena_base\":65536,\"arena_bytes\":1082331693056,"
                  "\"start_boundary\":1,\"frames\":1,\"calls\":2,\"prologue_calls\":4,\"ranges\":1,"
                  "\"snapshot_bytes\":" + std::to_string(snapshot) +
                  ",\"unreadable_bytes\":0,\"host_only_sample_bytes\":0,\"warnings\":[]}\n");
}

std::string readFile(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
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
    std::string log;
    std::string out;
};

Replay replay(const std::filesystem::path& tool, const std::filesystem::path& root, const std::string& scenario,
              const std::string& phase, Stage stage, const Kind& kind, bool wait_manifest, bool ahead = false) {
    const auto directory = root / scenario;
    const auto run = directory / phase;
    std::filesystem::create_directories(directory / "app0" / "sce_sys");
    std::filesystem::create_directories(run);
    {
        std::ofstream param(directory / "app0" / "sce_sys" / "param.json", std::ios::binary | std::ios::trunc);
        param << "{\"titleId\":\"GDIRECT01\",\"appVersion\":\"01.00\"}\n";
        if (!param) throw std::runtime_error("could not write synthetic title metadata");
    }
    makeCapture(run / "capture", stage, kind);
    const auto log = run / "replay.log";
    const auto frames = run / "frames";
    std::ostringstream dump;
    dump << " --dump 0x" << std::hex << Output << std::dec << ':' << OutBytes << ':' << quote(run / "out.bin");
    const auto command = quote(tool) + " " + quote(run / "capture") + " --strict --no-synthesize --repeat 1 --cold-pipelines" +
                         (wait_manifest ? " --wait-manifest" : "") + dump.str() + " --frames " + quote(frames) + " > " +
                         quote(log) + " 2>&1";
    const auto previous = std::filesystem::current_path();
    std::filesystem::current_path(directory);
    setVariable("KYTY_GPU_PIPELINE", ahead ? "1" : "0");
    std::fflush(nullptr);
#ifdef _WIN32
    const int status = std::system(('"' + command + '"').c_str());
#else
    const int status = std::system(command.c_str());
#endif
    setVariable("KYTY_GPU_PIPELINE", "0");
    std::filesystem::current_path(previous);
    Replay result;
    result.log = readFile(log);
    result.out = readFile(run / "out.bin");
    result.completed = status == 0 && result.out.size() == OutBytes;
    return result;
}

float srgbToLinear(std::uint8_t value) {
    const float c = static_cast<float>(value) / 255.0f;
    return c <= 0.04045f ? c / 12.92f : static_cast<float>(std::pow((c + 0.055) / 1.055, 2.4));
}

std::array<std::uint32_t, 4> expected(Stage stage, const Kind& kind) {
    std::array<std::uint32_t, 4> words{};
    if (stage == Stage::Compare) {
        words[0] = bits(kind.depth == 1.0f ? 1.0f : 0.0f);
        words[1] = words[2] = words[3] = 0xa5a5a5a5u;
        return words;
    }
    for (std::uint32_t i = 0; i < 4u; ++i) {
        const auto unorm = static_cast<float>(Texel[i]) / 255.0f;
        switch (kind.format) {
            case Rgba8UInt: words[i] = Texel[i]; break;
            case Rgba8SInt: words[i] = static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int8_t>(Texel[i]))); break;
            case Rgba16UScaled: words[i] = bits(static_cast<float>(Texel[i])); break;
            case Rgba8Srgb: words[i] = bits(i == 3u || (kind.sampler & SkipDegamma) != 0u ? unorm : srgbToLinear(Texel[i])); break;
            default: words[i] = bits(unorm); break;
        }
    }
    return words;
}

bool matches(const std::string& out, const std::array<std::uint32_t, 4>& want, bool integer, std::string& seen) {
    std::ostringstream text;
    bool ok = out.size() == OutBytes;
    for (std::uint32_t i = 0; i < 4u && out.size() == OutBytes; ++i) {
        std::uint32_t got = 0;
        std::memcpy(&got, out.data() + i * 4u, sizeof(got));
        text << (i != 0u ? "," : "") << "0x" << std::hex << got << std::dec;
        if (integer || want[i] == 0xa5a5a5a5u) {
            ok = ok && got == want[i];
        } else {
            const float value = std::bit_cast<float>(got);
            const float target = std::bit_cast<float>(want[i]);
            ok = ok && std::fabs(value - target) <= std::max(1e-5f, std::fabs(target) * 0.01f);
        }
    }
    seen = text.str();
    return ok;
}

bool heapBuild(const std::string& log, std::string_view stage, std::size_t before) {
    const std::string wanted = std::string(BuildLine) + std::string(stage) + " ";
    for (auto at = log.find(wanted); at != std::string::npos && at < before; at = log.find(wanted, at + 1u)) {
        const auto end = log.find('\n', at);
        const auto line = log.substr(at, end == std::string::npos ? std::string::npos : end - at);
        const auto heap = line.find(" heap_images=");
        if (heap != std::string::npos && line.compare(heap + 13u, 2u, "0 ") != 0) return true;
    }
    return false;
}

void printTail(const std::string& log) {
    constexpr std::size_t TailBytes = 4000;
    std::cerr << (log.size() > TailBytes ? log.substr(log.size() - TailBytes) : log) << '\n';
}

}

int main(int argc, char** argv) {
    try {
        if (argc != 2) throw std::runtime_error("usage: kyty_shim_generic_graphics_direct_images_tests <agc_frame_replay>");
        const auto tool = std::filesystem::absolute(argv[1]);
        const auto root = std::filesystem::temp_directory_path() /
                          ("kyty-generic-graphics-direct-images-" +
                           std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(root);
        setVariable("KYTY_PIPELINE_MANIFEST", "1");
        setVariable("KYTY_RECORD_PIPELINE_MANIFEST", "1");
        setVariable("KYTY_SHADER_VARIANT_LOG", "1");
        setVariable("KYTY_ASYNC_PIPELINES", "0");
        setVariable("KYTY_GPU_PIPELINE", "0");
        setVariable("KYTY_PIPELINE_STALL_LOG_MS", "0");
        setVariable("ANYPS5_NO_SHADER_CACHE", "1");
        std::string failure;
        Replay failed;
        const auto require = [&](bool condition, const std::string& message, const Replay& result) {
            if (condition || !failure.empty()) return condition;
            failure = message;
            failed = result;
            return false;
        };

        const Kind seed_float{"float", Rgba8UNorm, ClampSampler};
        const std::array<Kind, 5> kinds{{
            {"uint", Rgba8UInt, ClampSampler},
            {"sint", Rgba8SInt, ClampSampler},
            {"srgb", Rgba8Srgb, ClampSampler},
            {"srgb-raw", Rgba8Srgb, ClampSampler | SkipDegamma},
            {"no-host-view", Rgba16UScaled, ClampSampler},
        }};
        struct Case {
            Stage stage;
            const char* name;
            const char* log_stage;
        };
        const std::array<Case, 2> cases{{{Stage::Pixel, "pixel", "PS"}, {Stage::Vertex, "vertex", "VS"}}};
        std::uint32_t served_kinds = 0;
        for (const auto& item : cases) {
            const auto seed = replay(tool, root, item.name, "seed", item.stage, seed_float, false);
            if (!seed.completed) {
                const bool required = std::getenv("ANYPS5_REQUIRE_VULKAN") != nullptr;
                std::cerr << "the seed replay did not complete" << (required ? "" : "; skipping (no usable Vulkan device?)")
                          << '\n';
                printTail(seed.log);
                return required ? 1 : 77;
            }
            std::string seen;
            require(matches(seed.out, expected(item.stage, seed_float), false, seen),
                    std::string(item.name) + ": the exact stage must read the float texel, read " + seen, seed);
            require(std::filesystem::is_regular_file(root / item.name / "_PipelineCache" / "GDIRECT01_01.00.kpm"),
                    std::string(item.name) + ": the seed must record its pipeline", seed);
            for (const auto& kind : kinds) {
                const bool integer = kind.format == Rgba8UInt || kind.format == Rgba8SInt;
                const auto want = expected(item.stage, kind);
                const auto control = replay(tool, root, std::string(item.name) + "-" + kind.name, "control", item.stage, kind, false);
                require(control.completed && matches(control.out, want, integer, seen),
                        std::string(item.name) + " " + kind.name + ": the exact stage read " + seen, control);
                const auto served = replay(tool, root, item.name, kind.name, item.stage, kind, true);
                const auto first_draw = served.log.find(FirstDraw);
                require(served.completed && matches(served.out, want, integer, seen),
                        std::string(item.name) + " " + kind.name + ": the generic stage read " + seen, served);
                require(first_draw != std::string::npos && heapBuild(served.log, item.log_stage, first_draw),
                        std::string(item.name) + " " + kind.name +
                            ": the generic stage prepared at startup must read its direct image through the heap",
                        served);
                if (kind.format == Rgba16UScaled) {
                    require(served.log.find(ExactPath) != std::string::npos,
                            std::string(item.name) + ": a T# with no host view must take the exact path", served);
                    continue;
                }
                require(served.log.find(ExactPath) == std::string::npos && served.log.find(BuildLine, first_draw) == std::string::npos &&
                            served.log.find(PipelineLine) == std::string::npos,
                        std::string(item.name) + " " + kind.name +
                            ": the direct image must be served by the generic heap form without building a stage or a pipeline",
                        served);
                const auto ahead = replay(tool, root, item.name, std::string(kind.name) + "-ahead", item.stage, kind, true, true);
                const auto ahead_first = ahead.log.find(FirstDraw);
                require(ahead.completed && matches(ahead.out, want, integer, seen) && ahead_first != std::string::npos &&
                            ahead.log.find(ExactPath) == std::string::npos &&
                            ahead.log.find(BuildLine, ahead_first) == std::string::npos,
                        std::string(item.name) + " " + kind.name +
                            ": resolved ahead by the operation pipeline, with its heap slots taken at the draw, the generic "
                            "stage read " + seen,
                        ahead);
                ++served_kinds;
            }
        }

        const Kind depth_seed{"depth-seed", R32Float, ClampSampler | CompareEqual, 1.0f};
        const Kind depth_live{"depth", R32Float, ClampSampler | CompareEqual, 0.25f};
        const auto compare_seed = replay(tool, root, "compare", "seed", Stage::Compare, depth_seed, false);
        std::string seen;
        require(compare_seed.completed && matches(compare_seed.out, expected(Stage::Compare, depth_seed), false, seen),
                "compare: the exact stage must pass the depth comparison, read " + seen, compare_seed);
        const auto compare_control = replay(tool, root, "compare-control", "control", Stage::Compare, depth_live, false);
        require(compare_control.completed && matches(compare_control.out, expected(Stage::Compare, depth_live), false, seen),
                "compare: the exact stage must fail the depth comparison, read " + seen, compare_control);
        const auto compare = replay(tool, root, "compare", "live", Stage::Compare, depth_live, true);
        const auto compare_first = compare.log.find(FirstDraw);
        require(compare.completed && matches(compare.out, expected(Stage::Compare, depth_live), false, seen),
                "compare: the generic stage must fail the depth comparison, read " + seen, compare);
        require(compare_first != std::string::npos && heapBuild(compare.log, "PS", compare_first) &&
                    compare.log.find(BuildLine, compare_first) == std::string::npos &&
                    compare.log.find(ExactPath) == std::string::npos,
                "compare: the depth texture must be compared through the heap by the generic stage prepared at startup",
                compare);

        if (!failure.empty()) {
            std::cerr << "generic graphics direct image replay files: " << root << '\n';
            printTail(failed.log);
            std::cerr << failure << '\n';
            return 1;
        }
        if (std::getenv("APS5_REPLAY_KEEP_ARTIFACTS") == nullptr) {
            std::filesystem::remove_all(root);
        } else {
            std::cout << "generic graphics direct image replay files: " << root << '\n';
        }
        std::cout << "kyty_shim_generic_graphics_direct_images: ok (" << served_kinds
                  << " direct VS and PS images of other kinds than the seed served through the heap, also resolved ahead; "
                     "depth compare through the heap; a T# with no host view on the exact path)\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
