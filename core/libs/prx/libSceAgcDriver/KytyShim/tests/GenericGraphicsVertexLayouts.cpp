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
constexpr std::uint64_t PixelHeader = GuestBase + 0x400;
constexpr std::uint64_t VertexCode = GuestBase + 0x800;
constexpr std::uint64_t PixelCode = GuestBase + 0xc00;
constexpr std::uint64_t Commands = GuestBase + 0x1000;
constexpr std::uint64_t Depth = GuestBase + Block;
constexpr std::uint64_t Color = GuestBase + 6 * Block;
constexpr std::uint64_t Data = GuestBase + 12 * Block;
constexpr std::uint64_t GuestBytes = 14 * Block;
constexpr std::uint32_t Width = 64;
constexpr std::uint32_t Height = 4;
constexpr std::uint32_t Vertices = 3;
constexpr std::uint32_t OutStride = 32;
constexpr std::uint32_t OutBytes = Vertices * OutStride;
constexpr std::uint32_t SwizzleXyzw = 0xfac;
constexpr std::uint32_t Out32x4UInt = 75;
constexpr std::string_view BuildLine = "[kyty-variant] build stage=";
constexpr std::string_view VertexBuildLine = "[kyty-variant] build stage=VS ";
constexpr std::string_view PipelineLine = "[kyty-startup] runtime_pipeline";
constexpr std::string_view FirstDraw = "[kyty-startup] first_draw";
constexpr std::string_view DefectLine = "[kyty-defect] graphics-compile";

constexpr std::array<std::uint32_t, 87> VertexWords{
    0xf4040404, 0xfa000000, 0xbe9c03ff, 0x022c0204, 0xbe9d03ff, 0x0fac03ac, 0x7e000d05, 0x080200f4, 0x10020300,
    0x100202f4, 0x060202f3, 0x060400f3, 0x10040500, 0x060404f3, 0xbf8cc07f, 0x8f208410, 0x8720ff20, 0x000001f0,
    0xf4080505, 0x40000000, 0x93a1ff10, 0x00070007, 0x93a2ff10, 0x00020005, 0x8f228422, 0x8822ff22, 0x000c0000,
    0x94a4221c, 0x8f238c21, 0xbf8cc07f, 0x8726ff17, 0xfff80000, 0x88262326, 0x88262426, 0xbf068021, 0x85172617,
    0x93a7ff10, 0x000c000e, 0x93a8ff10, 0x0001001a, 0xbf068028, 0x85aa807e, 0xd501000a, 0x00aa0b08, 0xe00c2000,
    0x27050b0a, 0x8f2c8411, 0x872cff2c, 0x000001f0, 0xf4080605, 0x58000000, 0x93adff11, 0x00070007, 0x93aeff11,
    0x00020005, 0x8f2e842e, 0x882eff2e, 0x000c0000, 0x94b02e1c, 0x8f2f8c2d, 0xbf8cc07f, 0x8732ff1b, 0xfff80000,
    0x88322f32, 0x88323032, 0xbf06802d, 0x851b321b, 0x93b3ff11, 0x000c000e, 0x93b4ff11, 0x0001001a, 0xbf068034,
    0x85b6807e, 0xd501000a, 0x00da0b08, 0xe00c2000, 0x33060f0a, 0xbf8c3f70, 0xe01c2000, 0x80030b05, 0xe01c2010,
    0x80030f05, 0x7e060280, 0x7e0802f2, 0xf80008cf, 0x04030201, 0xbf810000,
};

constexpr std::array<std::uint32_t, 4> PixelWords{0x7e0002f2, 0xf800180f, 0x00000000, 0xbf810000};

struct Attribute {
    std::uint32_t slot = 0;
    std::uint32_t format = 0;
    std::uint32_t channels = 4;
    std::uint32_t offset = 0;
    bool instance = false;
};

struct Binding {
    std::uint32_t stride = 0;
    std::uint32_t records = 0;
};

struct Layout {
    std::array<Attribute, 2> attributes;
    std::array<Binding, 3> bindings;
};

constexpr Layout LayoutA{{{{0, 75, 4, 0, false}, {1, 27, 2, 4, true}}}, {{{16, Vertices}, {8, 1}, {4, 0}}}};
constexpr Layout LayoutB{{{{2, 56, 3, 4, false}, {0, 11, 1, 2, false}}}, {{{6, Vertices}, {4, 0}, {12, 2}}}};

struct Region {
    std::uint64_t attributes = 0;
    std::uint64_t buffers = 0;
    std::uint64_t data = 0;
    std::uint64_t out = 0;
};

constexpr Region RegionA{Data, Data + 0x100, Data + 0x200, Data + 0x1000};
constexpr Region RegionB{Data + 0x2000, Data + 0x2100, Data + 0x2200, Data + 0x3000};
constexpr std::uint64_t SlotBytes = 0x100;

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

std::uint32_t attributeWord(const Attribute& attribute) {
    return attribute.slot | (((attribute.format << 2u) | (attribute.channels - 1u)) << 5u) | (attribute.offset << 14u) |
           (static_cast<std::uint32_t>(attribute.instance) << 26u);
}

void append(std::vector<std::uint32_t>& words, std::uint32_t opcode, std::initializer_list<std::uint32_t> payload) {
    words.push_back(0xc0000000u | (static_cast<std::uint32_t>(payload.size() - 1) << 16u) | (opcode << 8u));
    words.insert(words.end(), payload);
}

void appendDraw(std::vector<std::uint32_t>& words, const Region& region) {
    std::array<std::uint32_t, 8> user{};
    user[0] = static_cast<std::uint32_t>(region.attributes);
    user[1] = static_cast<std::uint32_t>(region.attributes >> 32u);
    user[2] = static_cast<std::uint32_t>(region.buffers);
    user[3] = static_cast<std::uint32_t>(region.buffers >> 32u);
    const auto out = buffer(region.out, OutStride, Vertices, Out32x4UInt);
    std::copy(out.begin(), out.end(), user.begin() + 4);
    for (std::uint32_t i = 0; i < user.size(); ++i) append(words, 0x76, {0x08c + i, user[i]});
    append(words, 0x2d, {Vertices, 2});
}

std::vector<std::uint32_t> drawWords(std::span<const Region> regions) {
    std::vector<std::uint32_t> words;
    const std::pair<std::uint32_t, std::uint32_t> context[]{
        {0x2d5, 0x2000},
        {0x1b3, 0x2}, {0x1b4, 0x2}, {0x1b6, 0}, {0x207, 0}, {0x200, 0x72}, {0x203, 0},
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
    const std::pair<std::uint32_t, std::uint32_t> shader[]{
        {0xc8, low(VertexCode)}, {0xc9, high(VertexCode)}, {0x8b, 8u << 1u},
        {0x008, low(PixelCode)}, {0x009, high(PixelCode)}, {0x00a, 0}, {0x00b, 0},
    };
    append(words, 0x79, {0x242, 4});
    for (const auto& [offset, value] : context) append(words, 0x69, {offset, value});
    for (const auto& [offset, value] : shader) append(words, 0x76, {offset, value});
    for (const auto& region : regions) appendDraw(words, region);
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

template <typename T>
void writeValue(std::span<std::byte> memory, std::uint64_t address, const T& value) {
    write(memory, address, std::span<const T, 1>(&value, 1));
}

void writeVertexShader(std::span<std::byte> memory) {
    struct Header {
        Shader shader{};
        ShaderUserData user{};
        std::array<std::uint16_t, 11> direct{};
        std::array<ShaderSemantic, 2> semantics{};
    };
    Header header{};
    header.shader.file_header = 0x34333231;
    header.shader.version = 0x18;
    header.shader.header_size = sizeof(Header);
    header.shader.shader_size = static_cast<std::uint32_t>(VertexWords.size() * sizeof(std::uint32_t));
    header.shader.code = reinterpret_cast<const void*>(VertexCode);
    header.shader.type = 2;
    header.shader.user_data = reinterpret_cast<ShaderUserData*>(VertexHeader + offsetof(Header, user));
    header.shader.input_semantics = reinterpret_cast<ShaderSemantic*>(VertexHeader + offsetof(Header, semantics));
    header.shader.num_input_semantics = static_cast<std::uint32_t>(header.semantics.size());
    header.direct.fill(0xffffu);
    header.direct[8] = 2;
    header.direct[10] = 0;
    header.user.direct_resource_offset = reinterpret_cast<std::uint16_t*>(VertexHeader + offsetof(Header, direct));
    header.user.direct_resource_count = static_cast<std::uint16_t>(header.direct.size());
    for (std::uint32_t i = 0; i < header.semantics.size(); ++i) {
        header.semantics[i].semantic = i;
        header.semantics[i].hardware_mapping = 11u + 4u * i;
        header.semantics[i].size_in_elements = 4;
    }
    write(memory, VertexHeader, std::span<const Header>(&header, 1));
    write(memory, VertexCode, std::span(VertexWords));
}

void writePixelShader(std::span<std::byte> memory) {
    struct Header {
        Shader shader{};
        ShaderUserData user{};
        std::array<ShaderRegister, 4> registers{};
    };
    Header header{};
    header.shader.file_header = 0x34333231;
    header.shader.version = 0x18;
    header.shader.header_size = sizeof(Header);
    header.shader.shader_size = static_cast<std::uint32_t>(PixelWords.size() * sizeof(std::uint32_t));
    header.shader.code = reinterpret_cast<const void*>(PixelCode);
    header.shader.type = 1;
    header.shader.user_data = reinterpret_cast<ShaderUserData*>(PixelHeader + offsetof(Header, user));
    header.registers = {{{0x008, low(PixelCode)}, {0x009, high(PixelCode)}, {0x00b, 0}, {0x00a, 0}}};
    header.shader.sh_registers = reinterpret_cast<ShaderRegister*>(PixelHeader + offsetof(Header, registers));
    header.shader.num_sh_registers = static_cast<std::uint8_t>(header.registers.size());
    write(memory, PixelHeader, std::span<const Header>(&header, 1));
    write(memory, PixelCode, std::span(PixelWords));
}

std::uint8_t byteA(std::uint32_t vertex, std::uint32_t component) {
    return static_cast<std::uint8_t>(0x10u * (vertex + 1u) + component);
}

void writeLayout(std::span<std::byte> memory, const Layout& layout, const Region& region) {
    for (std::uint32_t i = 0; i < layout.attributes.size(); ++i) {
        writeValue(memory, region.attributes + 4u * i, attributeWord(layout.attributes[i]));
    }
    for (std::uint32_t slot = 0; slot < layout.bindings.size(); ++slot) {
        const auto base = region.data + slot * SlotBytes;
        const auto sharp = buffer(base, layout.bindings[slot].stride, layout.bindings[slot].records, 0);
        write(memory, region.buffers + 16u * slot, std::span(sharp));
        std::vector<std::byte> fill(SlotBytes, std::byte{0x5a});
        write(memory, base, std::span<const std::byte>(fill));
    }
    for (const auto& attribute : layout.attributes) {
        const auto& binding = layout.bindings[attribute.slot];
        const auto base = region.data + attribute.slot * SlotBytes + attribute.offset;
        const auto elements = attribute.instance ? 1u : Vertices;
        for (std::uint32_t v = 0; v < elements; ++v) {
            const auto at = base + static_cast<std::uint64_t>(v) * binding.stride;
            switch (attribute.format) {
                case 75:
                    for (std::uint32_t c = 0; c < 4; ++c) writeValue(memory, at + 4u * c, 0x1000u + 0x10u * v + c);
                    break;
                case 27:
                    writeValue(memory, at, static_cast<std::uint16_t>(0xabcdu + v));
                    writeValue(memory, at + 2u, static_cast<std::uint16_t>(0x0001u + v));
                    break;
                case 56:
                    for (std::uint32_t c = 0; c < 4; ++c)
                        writeValue(memory, at + c, static_cast<std::uint8_t>((v + c) % 2u == 0u ? 0xffu : 0x00u));
                    break;
                case 11: writeValue(memory, at, static_cast<std::uint16_t>(0x1234u + v)); break;
                default: throw std::runtime_error("fixture format without data");
            }
        }
    }
    const std::vector<std::byte> pattern(OutBytes, std::byte{0xa5});
    write(memory, region.out, std::span<const std::byte>(pattern));
}

std::array<std::uint32_t, Vertices * 8u> expected(const Layout& layout) {
    std::array<std::uint32_t, Vertices * 8u> out{};
    for (std::uint32_t v = 0; v < Vertices; ++v) {
        for (std::uint32_t a = 0; a < layout.attributes.size(); ++a) {
            const auto& attribute = layout.attributes[a];
            const auto index = attribute.instance ? 0u : v;
            const bool inside = index < layout.bindings[attribute.slot].records;
            auto* item = out.data() + v * 8u + a * 4u;
            switch (attribute.format) {
                case 75:
                    for (std::uint32_t c = 0; c < 4; ++c) item[c] = inside ? 0x1000u + 0x10u * index + c : 0u;
                    break;
                case 27:
                    item[0] = inside ? 0xabcdu + index : 0u;
                    item[1] = inside ? 0x0001u + index : 0u;
                    item[3] = 1u;
                    break;
                case 56:
                    for (std::uint32_t c = 0; c < 3; ++c)
                        item[c] = inside && (index + c) % 2u == 0u ? bits(1.0f) : 0u;
                    item[3] = bits(1.0f);
                    break;
                case 11: item[0] = inside ? 0x1234u + index : 0u; item[3] = 1u; break;
                default: break;
            }
        }
    }
    return out;
}

void makeCapture(const std::filesystem::path& path, std::span<const Layout> layouts, std::span<const Region> regions) {
    using AgcDriver::FrameCallKind;
    auto memory = std::vector<std::byte>(GuestBytes);
    const auto commands = drawWords(regions);
    writeVertexShader(memory);
    writePixelShader(memory);
    write(memory, Commands, std::span(commands));
    std::vector<std::uint32_t> depth((5 * Block) / sizeof(std::uint32_t), bits(0.75f));
    write(memory, Depth, std::span<const std::uint32_t>(depth));
    for (std::size_t i = 0; i < layouts.size(); ++i) writeLayout(memory, layouts[i], regions[i]);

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
    std::string a;
    std::string b;
};

std::string dump(std::uint64_t address, const std::filesystem::path& file) {
    std::ostringstream text;
    text << " --dump 0x" << std::hex << address << std::dec << ':' << OutBytes << ':' << quote(file);
    return text.str();
}

Replay replay(const std::filesystem::path& tool, const std::filesystem::path& root, const char* scenario,
              const char* phase, std::span<const Layout> layouts, bool wait_manifest) {
    const auto directory = root / scenario;
    const auto run = directory / phase;
    std::filesystem::create_directories(directory / "app0" / "sce_sys");
    std::filesystem::create_directories(run);
    {
        std::ofstream param(directory / "app0" / "sce_sys" / "param.json", std::ios::binary | std::ios::trunc);
        param << "{\"titleId\":\"GVTX00001\",\"appVersion\":\"01.00\"}\n";
        if (!param) throw std::runtime_error("could not write synthetic title metadata");
    }
    const std::array<Region, 2> regions{RegionA, RegionB};
    makeCapture(run / "capture", layouts, std::span(regions).first(layouts.size()));
    const auto log = run / "replay.log";
    const auto frames = run / "frames";
    auto command = quote(tool) + " " + quote(run / "capture") + " --strict --no-synthesize --repeat 1 --cold-pipelines" +
                   (wait_manifest ? " --wait-manifest" : "") + dump(RegionA.out, run / "a.bin");
    if (layouts.size() > 1) command += dump(RegionB.out, run / "b.bin");
    command += " --frames " + quote(frames) + " > " + quote(log) + " 2>&1";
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
    result.a = readFile(run / "a.bin");
    result.b = layouts.size() > 1 ? readFile(run / "b.bin") : std::string{};
    result.completed = status == 0 && !result.frame.empty() && result.a.size() == OutBytes &&
                       (layouts.size() == 1 || result.b.size() == OutBytes);
    return result;
}

bool matches(const std::string& bytes, const Layout& layout) {
    const auto want = expected(layout);
    return bytes.size() == sizeof(want) && std::memcmp(bytes.data(), want.data(), sizeof(want)) == 0;
}

std::size_t count(const std::string& text, std::string_view needle) {
    std::size_t found = 0;
    for (auto at = text.find(needle); at != std::string::npos; at = text.find(needle, at + needle.size())) ++found;
    return found;
}

void printTail(const std::string& log) {
    constexpr std::size_t TailBytes = 4000;
    std::cerr << (log.size() > TailBytes ? log.substr(log.size() - TailBytes) : log) << '\n';
}

}

int main(int argc, char** argv) {
    try {
        if (argc != 2) throw std::runtime_error("usage: kyty_shim_generic_graphics_vertex_layouts_tests <agc_frame_replay>");
        const auto tool = std::filesystem::absolute(argv[1]);
        const auto root = std::filesystem::temp_directory_path() /
                          ("kyty-generic-graphics-vertex-layouts-" +
                           std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(root);
        setVariable("KYTY_PIPELINE_MANIFEST", "1");
        setVariable("KYTY_RECORD_PIPELINE_MANIFEST", "1");
        setVariable("KYTY_SHADER_VARIANT_LOG", "1");
        setVariable("KYTY_ASYNC_PIPELINES", "0");
        setVariable("KYTY_GPU_PIPELINE", "0");
        setVariable("KYTY_PIPELINE_STALL_LOG_MS", "0");
        setVariable("ANYPS5_NO_SHADER_CACHE", "1");
        const auto require = [&](bool condition, const char* message, const Replay& result) {
            if (condition) return;
            std::cerr << "generic graphics vertex layout replay files: " << root << '\n';
            printTail(result.log);
            throw std::runtime_error(message);
        };

        const std::array<Layout, 1> seed_layouts{LayoutA};
        const std::array<Layout, 2> both{LayoutA, LayoutB};
        const auto seed = replay(tool, root, "layouts", "seed", seed_layouts, false);
        if (!seed.completed) {
            const bool required = std::getenv("ANYPS5_REQUIRE_VULKAN") != nullptr;
            std::cerr << "the seed replay did not complete" << (required ? "" : "; skipping (no usable Vulkan device?)") << '\n';
            printTail(seed.log);
            return required ? 1 : 77;
        }
        require(matches(seed.a, LayoutA),
                "the embedded fetch must read each attribute through the V# and format its attribute word selects", seed);
        const auto manifest = root / "layouts" / "_PipelineCache" / "GVTX00001_01.00.kpm";
        const auto recorded = readFile(manifest);
        require(!recorded.empty() && recorded.find(" dyn") != std::string::npos &&
                    recorded.find("attr=") == std::string::npos && recorded.find(" va=") == std::string::npos,
                "the seed must record the vertex stage without a vertex layout", seed);

        const auto control = replay(tool, root, "control", "run", both, false);
        require(control.completed && matches(control.a, LayoutA) && matches(control.b, LayoutB),
                "the exact stages must read both layouts, with out-of-bounds vertices read as zero and selectors applied",
                control);

        const auto served = replay(tool, root, "layouts", "live", both, true);
        const auto first_draw = served.log.find(FirstDraw);
        require(served.completed && served.log.find("generic_refused") == std::string::npos,
                "the generic form of a vertex stage with an embedded fetch must not be refused", served);
        require(matches(served.a, LayoutA) && matches(served.b, LayoutB),
                "the generic vertex stage must read both layouts with the formats, strides and offsets of the draw", served);
        require(served.a == control.a && served.b == control.b && served.frame == control.frame,
                "the generic forms must write the same bytes and draw the same frame as the exact stages", served);
        require(count(served.log, VertexBuildLine) == 1u,
                "one vertex module must serve both vertex layouts", served);
        require(first_draw != std::string::npos && served.log.find(BuildLine, first_draw) == std::string::npos &&
                    served.log.find(PipelineLine) == std::string::npos &&
                    served.log.find(DefectLine, first_draw) == std::string::npos,
                "a draw with an unseen vertex layout must be served without building a stage or a pipeline", served);

        if (std::getenv("APS5_REPLAY_KEEP_ARTIFACTS") == nullptr) {
            std::filesystem::remove_all(root);
        } else {
            std::cout << "generic graphics vertex layout replay files: " << root << '\n';
        }
        std::cout << "kyty_shim_generic_graphics_vertex_layouts: ok\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
