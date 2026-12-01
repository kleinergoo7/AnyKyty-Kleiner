#include "prx/libSceAgcDriver/Execution/include/FrameCapture.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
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
constexpr std::uint64_t Arguments = GuestBase + 0x2000;
constexpr std::uint64_t Depth = GuestBase + Block;
constexpr std::uint64_t Color = GuestBase + 6 * Block;
constexpr std::uint64_t VertexIn = GuestBase + 12 * Block;
constexpr std::uint64_t VertexOut = VertexIn + 0x400;
constexpr std::uint64_t PixelIn = VertexIn + 0x800;
constexpr std::uint64_t PixelOut = VertexIn + 0xc00;
constexpr std::uint64_t GuestBytes = 14 * Block;
constexpr std::uint32_t OutBytes = 64;
constexpr std::uint32_t Width = 64;
constexpr std::uint32_t Height = 4;
constexpr std::uint32_t Vertices = 3;
constexpr std::uint32_t FirstVertex = 5;
constexpr std::uint32_t SwizzleXyzw = 0xfac;
constexpr std::uint32_t Format32UInt = 20;
constexpr std::uint32_t Format32x4Float = 77;
constexpr std::uint32_t NoRegister = 0x280;
constexpr std::uint32_t ClipControl = 0x80000;
constexpr std::uint32_t DepthClipDisabled = 3u << 26u;
constexpr std::uint32_t ModeControl = 0x240;
constexpr std::uint32_t ProvokingLast = 1u << 19u;
constexpr std::uint32_t ColorInfo = 0x28628;
constexpr std::uint32_t ReversedAlternateSwap = 3u << 11u;
constexpr std::string_view BuildLine = "[kyty-variant] build stage=";
constexpr std::string_view PipelineLine = "[kyty-startup] runtime_pipeline";
constexpr std::string_view FirstDraw = "[kyty-startup] first_draw";
constexpr std::string_view DefectLine = "[kyty-defect] graphics-compile";

constexpr std::array<std::uint32_t, 21> VertexWords{
    0x7e000d05, 0x080200f4, 0x10020300, 0x100202f4, 0x060202f3, 0x060400f3, 0x10040500,
    0x060404f3, 0x4c140a82, 0xe00c2000, 0x8002060a, 0xbf8c3f70, 0xe01c2000, 0x80030605,
    0x7e060280, 0x7e0802f2, 0xf800020f, 0x00000000, 0xf80008cf, 0x04030201, 0xbf810000,
};

constexpr std::array<std::uint32_t, 10> PixelWords{
    0xc8080000, 0xc8090001, 0xc80e0402, 0x7e080280, 0xe0702000,
    0x80010304, 0x7e0a02f2, 0xf800180f, 0x05040302, 0xbf810000,
};

constexpr std::array<std::uint32_t, Vertices> InputVertex{0x11111111, 0x22222222, 0x33333333};

struct Draw {
    bool indirect = false;
    bool provoking_last = false;
    bool depth_clip_disabled = false;
    bool reversed_swap = false;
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

std::array<std::uint32_t, 4> buffer(std::uint64_t base, std::uint32_t stride, std::uint32_t records, std::uint32_t format) {
    return {static_cast<std::uint32_t>(base), static_cast<std::uint32_t>((base >> 32u) & 0xffffu) | (stride << 16u), records,
            SwizzleXyzw | (format << 12u) | (1u << 24u)};
}

void append(std::vector<std::uint32_t>& words, std::uint32_t opcode, std::initializer_list<std::uint32_t> payload) {
    words.push_back(0xc0000000u | (static_cast<std::uint32_t>(payload.size() - 1) << 16u) | (opcode << 8u));
    words.insert(words.end(), payload);
}

std::vector<std::uint32_t> drawWords(const Draw& draw) {
    std::vector<std::uint32_t> words;
    const std::pair<std::uint32_t, std::uint32_t> context[]{
        {0x2d5, 0x2000},
        {0x1b3, 0x2}, {0x1b4, 0x2}, {0x1b6, 2}, {0x191, 0x0}, {0x192, 0x400}, {0x207, 0}, {0x200, 0x72}, {0x203, 0},
        {0x2dc, 0xaa00}, {0x2f8, 0}, {0x293, 0},
        {0x80, 0}, {0x8d, 0}, {0x83, 0xffff},
        {0x2f9, 0x2d}, {0x313, 0x6000}, {0x30e, 0xffffffff}, {0x30f, 0xffffffff},
        {0x206, 0x43f}, {0x204, ClipControl | (draw.depth_clip_disabled ? DepthClipDisabled : 0u)},
        {0x205, ModeControl | (draw.provoking_last ? ProvokingLast : 0u)},
        {0x8e, 0xf}, {0x8f, 0xf}, {0x202, 0xcc0010},
        {0x1c4, 0}, {0x1c5, 9}, {0x1c3, 4}, {0x31c, ColorInfo | (draw.reversed_swap ? ReversedAlternateSwap : 0u)},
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
    const std::pair<std::uint32_t, std::uint32_t> shader[]{
        {0xc8, low(VertexCode)}, {0xc9, high(VertexCode)}, {0x8b, 8u << 1u},
        {0x008, low(PixelCode)}, {0x009, high(PixelCode)}, {0x00a, 0}, {0x00b, 16u << 1u},
    };
    std::array<std::uint32_t, 8> vertex{};
    const auto vertex_in = buffer(VertexIn, 4, Vertices, Format32UInt);
    const auto vertex_out = buffer(VertexOut, 4, Vertices, Format32UInt);
    std::copy(vertex_in.begin(), vertex_in.end(), vertex.begin());
    std::copy(vertex_out.begin(), vertex_out.end(), vertex.begin() + 4);
    std::array<std::uint32_t, 16> pixel{};
    const auto pixel_in = buffer(PixelIn, 16, 2, Format32x4Float);
    const auto pixel_out = buffer(PixelOut, 16, 1, Format32x4Float);
    std::copy(pixel_in.begin(), pixel_in.end(), pixel.begin());
    std::copy(pixel_out.begin(), pixel_out.end(), pixel.begin() + 4);
    append(words, 0x79, {0x242, 4});
    for (const auto& [offset, value] : context) append(words, 0x69, {offset, value});
    for (const auto& [offset, value] : shader) append(words, 0x76, {offset, value});
    for (std::uint32_t i = 0; i < pixel.size(); ++i) append(words, 0x76, {0x00c + i, pixel[i]});
    for (std::uint32_t i = 0; i < vertex.size(); ++i) append(words, 0x76, {0x08c + i, vertex[i]});
    if (draw.indirect) {
        append(words, 0x11, {1, static_cast<std::uint32_t>(Arguments), static_cast<std::uint32_t>(Arguments >> 32u) & 0xffffu});
        append(words, 0x24, {0, NoRegister, NoRegister, 2});
    } else {
        append(words, 0x2d, {Vertices, 2});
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

void makeCapture(const std::filesystem::path& path, const Draw& draw) {
    using AgcDriver::FrameCallKind;
    auto memory = std::vector<std::byte>(GuestBytes);
    const auto commands = drawWords(draw);
    writeShader(memory, VertexHeader, VertexCode, 2, VertexWords);
    writeShader(memory, PixelHeader, PixelCode, 1, PixelWords);
    write(memory, Commands, std::span(commands));
    const std::array<std::uint32_t, 4> arguments{Vertices, 1, FirstVertex, 0};
    write(memory, Arguments, std::span(arguments));
    std::vector<std::uint32_t> depth((5 * Block) / sizeof(std::uint32_t), bits(0.75f));
    write(memory, Depth, std::span<const std::uint32_t>(depth));
    write(memory, VertexIn, std::span(InputVertex));
    const std::array<std::uint32_t, 8> pixel_in{bits(0.25f), bits(-3.0f), bits(4.0f), bits(1.5f),
                                                bits(0.5f),  bits(-2.0f), bits(8.0f), bits(0.75f)};
    write(memory, PixelIn, std::span(pixel_in));
    const std::vector<std::byte> pattern(OutBytes, std::byte{0xa5});
    write(memory, VertexOut, std::span(pattern));
    write(memory, PixelOut, std::span(pattern));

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
    std::string frame;
    std::string vertex;
    std::string pixel;
};

std::string dump(std::uint64_t address, const std::filesystem::path& file) {
    std::ostringstream text;
    text << " --dump 0x" << std::hex << address << std::dec << ':' << OutBytes << ':' << quote(file);
    return text.str();
}

Replay replay(const std::filesystem::path& tool, const std::filesystem::path& root, const std::string& scenario,
              const char* phase, const Draw& draw, bool wait_manifest) {
    const auto directory = root / scenario;
    const auto run = directory / phase;
    std::filesystem::create_directories(directory / "app0" / "sce_sys");
    std::filesystem::create_directories(run);
    {
        std::ofstream param(directory / "app0" / "sce_sys" / "param.json", std::ios::binary | std::ios::trunc);
        param << "{\"titleId\":\"GDRW00001\",\"appVersion\":\"01.00\"}\n";
        if (!param) throw std::runtime_error("could not write synthetic title metadata");
    }
    makeCapture(run / "capture", draw);
    const auto log = run / "replay.log";
    const auto frames = run / "frames";
    const auto command = quote(tool) + " " + quote(run / "capture") + " --strict --no-synthesize --repeat 1 --cold-pipelines" +
                         (wait_manifest ? " --wait-manifest" : "") + dump(VertexOut, run / "vertex.bin") +
                         dump(PixelOut, run / "pixel.bin") + " --frames " + quote(frames) + " > " + quote(log) + " 2>&1";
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
    result.log = readFile(log);
    result.frame = readFile(frames / "replay-0.bmp");
    result.vertex = readFile(run / "vertex.bin");
    result.pixel = readFile(run / "pixel.bin");
    result.completed = status == 0 && !result.frame.empty() && result.vertex.size() == OutBytes && result.pixel.size() == OutBytes;
    return result;
}

template <typename T>
T at(const std::string& bytes, std::size_t offset) {
    T value{};
    if (offset + sizeof(T) <= bytes.size()) std::memcpy(&value, bytes.data() + offset, sizeof(T));
    return value;
}

bool copiedVertices(const Replay& result) {
    for (std::uint32_t i = 0; i < Vertices; ++i)
        if (at<std::uint32_t>(result.vertex, i * 4u) != InputVertex[Vertices - 1u - i]) return false;
    for (std::size_t i = Vertices * 4u; i < result.vertex.size(); ++i)
        if (static_cast<unsigned char>(result.vertex[i]) != 0xa5u) return false;
    return true;
}

std::uint32_t flatValue(const Replay& result) {
    return at<std::uint32_t>(result.pixel, 0);
}

bool builtAfterFirstDraw(const Replay& result) {
    const auto first_draw = result.log.find(FirstDraw);
    return first_draw == std::string::npos || result.log.find(BuildLine, first_draw) != std::string::npos;
}

bool compiledAfterFirstDraw(const Replay& result) {
    const auto first_draw = result.log.find(FirstDraw);
    return first_draw == std::string::npos || result.log.find(PipelineLine) != std::string::npos ||
           result.log.find(DefectLine, first_draw) != std::string::npos;
}

void printTail(const std::string& log) {
    constexpr std::size_t TailBytes = 4000;
    std::cerr << (log.size() > TailBytes ? log.substr(log.size() - TailBytes) : log) << '\n';
}

}

int main(int argc, char** argv) {
    try {
        if (argc != 2) throw std::runtime_error("usage: kyty_shim_generic_graphics_draw_fields_tests <agc_frame_replay>");
        const auto tool = std::filesystem::absolute(argv[1]);
        const auto root = std::filesystem::temp_directory_path() /
                          ("kyty-generic-graphics-draw-fields-" +
                           std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(root);
        setVariable("KYTY_PIPELINE_MANIFEST", "1");
        setVariable("KYTY_RECORD_PIPELINE_MANIFEST", "1");
        setVariable("KYTY_SHADER_VARIANT_LOG", "1");
        setVariable("KYTY_ASYNC_PIPELINES", "0");
        setVariable("KYTY_GPU_PIPELINE", "0");
        setVariable("KYTY_PIPELINE_STALL_LOG_MS", "0");
        setVariable("ANYPS5_NO_SHADER_CACHE", "1");
        const auto require = [&](bool condition, const std::string& message, const Replay& result) {
            if (condition) return;
            std::cerr << "generic graphics draw field replay files: " << root << '\n';
            printTail(result.log);
            throw std::runtime_error(message);
        };

        struct Scenario {
            const char* name;
            Draw draw;
            bool same_output;
            bool no_compile;
        };
        const std::array<Scenario, 4> scenarios{{
            {"indirect", {.indirect = true}, true, true},
            {"provoking", {.provoking_last = true}, false, false},
            {"clip", {.depth_clip_disabled = true}, true, true},
            {"swap", {.reversed_swap = true}, false, false},
        }};
        for (const auto& scenario : scenarios) {
            const std::string name = scenario.name;
            const auto seed = replay(tool, root, name, "seed", Draw{}, false);
            if (!seed.completed) {
                const bool required = std::getenv("ANYPS5_REQUIRE_VULKAN") != nullptr;
                std::cerr << name << ": the seed replay did not complete"
                          << (required ? "" : "; skipping (no usable Vulkan device?)") << '\n';
                printTail(seed.log);
                return required ? 1 : 77;
            }
            require(copiedVertices(seed) && flatValue(seed) == bits(0.0f),
                    name + ": the seed draw copies the vertex buffer and reads the flat input of its first vertex", seed);
            const auto control = replay(tool, root, name + "-control", "run", scenario.draw, false);
            require(control.completed && copiedVertices(control), name + ": the control draw completes", control);
            const auto served = replay(tool, root, name, "served", scenario.draw, true);
            require(served.completed && served.log.find("generic_refused") == std::string::npos,
                    name + ": the generic stages recorded by the seed are accepted", served);
            require(!builtAfterFirstDraw(served),
                    name + ": the vertex and pixel modules of the seed serve the other draw value without a new stage",
                    served);
            require(served.vertex == control.vertex && served.pixel == control.pixel && served.frame == control.frame,
                    name + ": the modules of the seed write the same bytes and draw the same frame as modules built "
                           "for the draw",
                    served);
            if (scenario.same_output) {
                require(served.vertex == seed.vertex && served.pixel == seed.pixel && served.frame == seed.frame,
                        name + ": the draw writes what the seed draw wrote", served);
            }
            const bool static_clip = served.log.find("Vulkan dynamic depth clip: false") != std::string::npos;
            if (scenario.no_compile && !(static_clip && name == "clip")) {
                require(!compiledAfterFirstDraw(served),
                        name + ": the draw is served by the pipeline and libraries of the seed", served);
            }
            if (name == "provoking") {
                require(flatValue(served) == bits(2.0f), name + ": the flat input is read from the last vertex", served);
            }
            if (name == "swap") {
                require(served.frame != seed.frame && flatValue(served) == bits(0.0f),
                        name + ": the export follows the component order of the target", served);
            }
            std::cout << "kyty_shim_generic_graphics_draw_fields: " << name << " served by the seed modules\n";
        }

        if (std::getenv("APS5_REPLAY_KEEP_ARTIFACTS") == nullptr) {
            std::filesystem::remove_all(root);
        } else {
            std::cout << "generic graphics draw field replay files: " << root << '\n';
        }
        std::cout << "kyty_shim_generic_graphics_draw_fields: ok\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
