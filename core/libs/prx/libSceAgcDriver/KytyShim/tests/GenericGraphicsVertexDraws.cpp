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
constexpr std::uint64_t PixelHeader = GuestBase + 0x400;
constexpr std::uint64_t PixelCode = GuestBase + 0xc00;
constexpr std::uint64_t Commands = GuestBase + 0x1000;
constexpr std::uint64_t VertexCode = GuestBase + 0x3000;
constexpr std::uint64_t Depth = GuestBase + Block;
constexpr std::uint64_t Color = GuestBase + 6 * Block;
constexpr std::uint64_t Data = GuestBase + 12 * Block;
constexpr std::uint64_t GuestBytes = 14 * Block;
constexpr std::uint64_t RegionBytes = 0x1000;
constexpr std::uint64_t AttributeTable = 0x000;
constexpr std::uint64_t BufferTable = 0x100;
constexpr std::uint64_t Arguments = 0x200;
constexpr std::uint64_t VertexData = 0x400;
constexpr std::uint64_t SlotBytes = 0x100;
constexpr std::uint64_t Output = 0xa00;
constexpr std::uint32_t Width = 64;
constexpr std::uint32_t Height = 4;
constexpr std::uint32_t Vertices = 3;
constexpr std::uint32_t Instances = 2;
constexpr std::uint32_t Elements = 16;
constexpr std::uint32_t AttributeCount = 6;
constexpr std::uint32_t OutStride = 16 * AttributeCount;
constexpr std::uint32_t OutRecords = Vertices * Instances;
constexpr std::uint32_t OutBytes = OutStride * OutRecords;
constexpr std::uint32_t SwizzleXyzw = 0xfac;
constexpr std::uint32_t Out32x4UInt = 75;
constexpr std::uint32_t RawBounds = 3;
constexpr std::uint32_t UserData = 12;
constexpr std::uint32_t VertexOffsetUser = 8;
constexpr std::uint32_t InstanceOffsetUser = 9;
constexpr std::uint32_t DrawIndexUser = 10;
constexpr std::uint32_t UserDataGs = 0x8c;
constexpr std::uint32_t AutoIndex = 2;
constexpr std::string_view BuildLine = "[kyty-variant] build stage=";
constexpr std::string_view FirstDraw = "[kyty-startup] first_draw";
constexpr std::string_view DefectLine = "[kyty-defect] graphics-compile";

constexpr std::array<std::uint32_t, 285> VertexWords{
    0xbe9e03ff, 0x022c0204, 0xbe9f03ff, 0x0fac03ac, 0x7e000d05, 0x080200f4, 0x10020300, 0x100202f4, 0x060202f3,
    0x060400f3, 0x10040500, 0x060404f3, 0xd5690009, 0x00002708, 0x4a120b09, 0xf4040504, 0xfa000000, 0xbf8cc07f,
    0x8f168414, 0x8716ff16, 0x000001f0, 0xf4080605, 0x2c000000, 0x9397ff14, 0x00070007, 0x939cff14, 0x00020005,
    0x8f1c841c, 0x881cff1c, 0x000c0000, 0x94a01c1e, 0x8f1d8c17, 0xbf8cc07f, 0x8722ff1b, 0xfff80000, 0x88221d22,
    0x88222022, 0xbf068017, 0x851b221b, 0x93a3ff14, 0x000c000e, 0x93a4ff14, 0x0001001a, 0x4a140a10, 0xd56a0006,
    0x00002b08, 0xbf068015, 0x85a6807e, 0xd5010006, 0x009a1106, 0x4a0c0c11, 0xbf068024, 0x85a6807e, 0xd501000a,
    0x009a1506, 0xe00c2000, 0x23060b0a, 0xf4040504, 0xfa000008, 0xbf8cc07f, 0x8f168414, 0x8716ff16, 0x000001f0,
    0xf4080605, 0x2c000000, 0x9397ff14, 0x00070007, 0x939cff14, 0x00020005, 0x8f1c841c, 0x881cff1c, 0x000c0000,
    0x94a01c1e, 0x8f1d8c17, 0xbf8cc07f, 0x8722ff1b, 0xfff80000, 0x88221d22, 0x88222022, 0xbf068017, 0x851b221b,
    0x93a3ff14, 0x000c000e, 0x93a4ff14, 0x0001001a, 0x4a140a10, 0xd56a0006, 0x00002b08, 0xbf068015, 0x85a6807e,
    0xd5010006, 0x009a1106, 0x4a0c0c11, 0xbf068024, 0x85a6807e, 0xd501000a, 0x009a1506, 0xe00c2000, 0x23060f0a,
    0xf4040504, 0xfa000010, 0xbf8cc07f, 0x8f168414, 0x8716ff16, 0x000001f0, 0xf4080605, 0x2c000000, 0x9397ff14,
    0x00070007, 0x939cff14, 0x00020005, 0x8f1c841c, 0x881cff1c, 0x000c0000, 0x94a01c1e, 0x8f1d8c17, 0xbf8cc07f,
    0x8722ff1b, 0xfff80000, 0x88221d22, 0x88222022, 0xbf068017, 0x851b221b, 0x93a3ff14, 0x000c000e, 0x93a4ff14,
    0x0001001a, 0x4a140a10, 0xd56a0006, 0x00002b08, 0xbf068015, 0x85a6807e, 0xd5010006, 0x009a1106, 0x4a0c0c11,
    0xbf068024, 0x85a6807e, 0xd501000a, 0x009a1506, 0xe00c2000, 0x2306130a, 0xf4040504, 0xfa000018, 0xbf8cc07f,
    0x8f168414, 0x8716ff16, 0x000001f0, 0xf4080605, 0x2c000000, 0x9397ff14, 0x00070007, 0x939cff14, 0x00020005,
    0x8f1c841c, 0x881cff1c, 0x000c0000, 0x94a01c1e, 0x8f1d8c17, 0xbf8cc07f, 0x8722ff1b, 0xfff80000, 0x88221d22,
    0x88222022, 0xbf068017, 0x851b221b, 0x93a3ff14, 0x000c000e, 0x93a4ff14, 0x0001001a, 0x4a140a10, 0xd56a0006,
    0x00002b08, 0xbf068015, 0x85a6807e, 0xd5010006, 0x009a1106, 0x4a0c0c11, 0xbf068024, 0x85a6807e, 0xd501000a,
    0x009a1506, 0xe00c2000, 0x2306170a, 0xf4040504, 0xfa000020, 0xbf8cc07f, 0x8f168414, 0x8716ff16, 0x000001f0,
    0xf4080605, 0x2c000000, 0x9397ff14, 0x00070007, 0x939cff14, 0x00020005, 0x8f1c841c, 0x881cff1c, 0x000c0000,
    0x94a01c1e, 0x8f1d8c17, 0xbf8cc07f, 0x8722ff1b, 0xfff80000, 0x88221d22, 0x88222022, 0xbf068017, 0x851b221b,
    0x93a3ff14, 0x000c000e, 0x93a4ff14, 0x0001001a, 0x4a140a10, 0xd56a0006, 0x00002b08, 0xbf068015, 0x85a6807e,
    0xd5010006, 0x009a1106, 0x4a0c0c11, 0xbf068024, 0x85a6807e, 0xd501000a, 0x009a1506, 0xe00c2000, 0x23061b0a,
    0xf4040504, 0xfa000028, 0xbf8cc07f, 0x8f168414, 0x8716ff16, 0x000001f0, 0xf4080605, 0x2c000000, 0x9397ff14,
    0x00070007, 0x939cff14, 0x00020005, 0x8f1c841c, 0x881cff1c, 0x000c0000, 0x94a01c1e, 0x8f1d8c17, 0xbf8cc07f,
    0x8722ff1b, 0xfff80000, 0x88221d22, 0x88222022, 0xbf068017, 0x851b221b, 0x93a3ff14, 0x000c000e, 0x93a4ff14,
    0x0001001a, 0x4a140a10, 0xd56a0006, 0x00002b08, 0xbf068015, 0x85a6807e, 0xd5010006, 0x009a1106, 0x4a0c0c11,
    0xbf068024, 0x85a6807e, 0xd501000a, 0x009a1506, 0xe00c2000, 0x23061f0a, 0xbf8c3f70, 0xe01c2000, 0x80030b09,
    0xe01c2010, 0x80030f09, 0xe01c2020, 0x80031309, 0xe01c2030, 0x80031709, 0xe01c2040, 0x80031b09, 0xe01c2050,
    0x80031f09, 0x7e060280, 0x7e0802f2, 0xf80008cf, 0x04030201, 0xbf810000,
};

constexpr std::array<std::uint32_t, 4> PixelWords{0x7e0002f2, 0xf800180f, 0x00000000, 0xbf810000};

enum class Format : std::uint32_t {
    Unorm10_10_10_2 = 50,
    Float16_16 = 29,
    Uscaled8_8_8_8 = 58,
    Sscaled16_16 = 26,
    Float32_32 = 64,
    Sscaled10_10_10_2 = 53,
};

struct Attribute {
    std::uint32_t slot = 0;
    Format format = Format::Unorm10_10_10_2;
    std::uint32_t channels = 4;
    std::uint32_t offset = 0;
    bool instance = false;
    std::uint32_t divisor = 1;
};

struct Binding {
    std::uint32_t stride = 0;
    std::uint32_t records = 0;
};

constexpr std::array<Attribute, AttributeCount> Layout{{
    {0, Format::Unorm10_10_10_2, 4, 0, false, 1},
    {1, Format::Float16_16, 2, 2, false, 1},
    {2, Format::Uscaled8_8_8_8, 4, 0, true, 1},
    {3, Format::Sscaled16_16, 2, 0, true, 2},
    {4, Format::Float32_32, 2, 0, false, 1},
    {1, Format::Sscaled10_10_10_2, 3, 8, false, 1},
}};

constexpr std::array<Binding, 5> Bindings{{{4, 32}, {12, 32}, {4, 32}, {4, 32}, {0, 64}}};

enum class Kind { Direct, Indirect, DecodedIndirect };

struct Draw {
    Kind kind = Kind::Direct;
    std::uint32_t first_vertex = 0;
    std::uint32_t first_instance = 0;
    const char* name = "";
};

constexpr std::array<Draw, 3> Draws{{
    {Kind::Direct, 2, 1, "direct draw"},
    {Kind::Indirect, 3, 4, "indirect draw"},
    {Kind::DecodedIndirect, 5, 2, "indirect draw decoded on the CPU"},
}};

std::uint64_t region(std::size_t draw) {
    return Data + draw * RegionBytes;
}

std::uint32_t low(std::uint64_t address) {
    return static_cast<std::uint32_t>(address >> 8u);
}

std::uint32_t high(std::uint64_t address) {
    return static_cast<std::uint32_t>(address >> 40u);
}

std::uint32_t bits(float value) {
    return std::bit_cast<std::uint32_t>(value);
}

std::array<std::uint32_t, 4> buffer(std::uint64_t base, std::uint32_t stride, std::uint32_t records, std::uint32_t format,
                                    std::uint32_t out_of_bounds = 0) {
    return {static_cast<std::uint32_t>(base), static_cast<std::uint32_t>((base >> 32u) & 0xffffu) | (stride << 16u), records,
            SwizzleXyzw | (format << 12u) | (1u << 24u) | (out_of_bounds << 28u)};
}

std::uint32_t attributeWord(const Attribute& attribute) {
    return attribute.slot | (((static_cast<std::uint32_t>(attribute.format) << 2u) | (attribute.channels - 1u)) << 5u) |
           (attribute.offset << 14u) | (static_cast<std::uint32_t>(attribute.instance) << 26u);
}

std::uint32_t divisorMagic(std::uint32_t divisor) {
    return divisor <= 1u ? 0u : static_cast<std::uint32_t>(((std::uint64_t{1} << 32u) + divisor - 1u) / divisor);
}

void append(std::vector<std::uint32_t>& words, std::uint32_t opcode, std::initializer_list<std::uint32_t> payload) {
    words.push_back(0xc0000000u | (static_cast<std::uint32_t>(payload.size() - 1) << 16u) | (opcode << 8u));
    words.insert(words.end(), payload);
}

void appendDraw(std::vector<std::uint32_t>& words, const Draw& draw, std::uint64_t base) {
    std::array<std::uint32_t, UserData> user{};
    user[0] = static_cast<std::uint32_t>(base + AttributeTable);
    user[1] = static_cast<std::uint32_t>((base + AttributeTable) >> 32u);
    user[2] = static_cast<std::uint32_t>(base + BufferTable);
    user[3] = static_cast<std::uint32_t>((base + BufferTable) >> 32u);
    const auto out = buffer(base + Output, OutStride, OutRecords, Out32x4UInt);
    std::copy(out.begin(), out.end(), user.begin() + 4);
    const bool direct = draw.kind == Kind::Direct;
    user[VertexOffsetUser] = direct ? draw.first_vertex : 0xdead0000u;
    user[InstanceOffsetUser] = direct ? draw.first_instance : 0xdead0001u;
    user[DrawIndexUser] = 0xdead0002u;
    user[11] = Vertices;
    for (std::uint32_t i = 0; i < user.size(); ++i) append(words, 0x76, {UserDataGs + i, user[i]});
    if (direct) {
        append(words, 0x2f, {Instances});
        append(words, 0x2d, {Vertices, AutoIndex});
        return;
    }
    const auto arguments = base + Arguments;
    append(words, 0x11, {1, static_cast<std::uint32_t>(Data), static_cast<std::uint32_t>(Data >> 32u)});
    const std::uint32_t draw_index = draw.kind == Kind::DecodedIndirect ? (1u << 31u) | (UserDataGs + DrawIndexUser) : 0u;
    append(words, 0x2c, {static_cast<std::uint32_t>(arguments - Data), UserDataGs + VertexOffsetUser,
                         UserDataGs + InstanceOffsetUser, draw_index, 1, 0, 0, 16, AutoIndex});
}

std::vector<std::uint32_t> drawWords() {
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
        {0xc8, low(VertexCode)}, {0xc9, high(VertexCode)}, {0x8b, UserData << 1u},
        {0x008, low(PixelCode)}, {0x009, high(PixelCode)}, {0x00a, 0}, {0x00b, 0},
    };
    append(words, 0x79, {0x242, 4});
    for (const auto& [offset, value] : context) append(words, 0x69, {offset, value});
    for (const auto& [offset, value] : shader) append(words, 0x76, {offset, value});
    for (std::size_t i = 0; i < Draws.size(); ++i) appendDraw(words, Draws[i], region(i));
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

std::uint32_t packed(std::uint32_t x, std::uint32_t y, std::uint32_t z, std::uint32_t w) {
    return (x & 0x3ffu) | ((y & 0x3ffu) << 10u) | ((z & 0x3ffu) << 20u) | ((w & 3u) << 30u);
}

std::uint32_t element(const Attribute& attribute, std::uint32_t index, std::uint32_t word) {
    const auto e = static_cast<std::int32_t>(index);
    switch (attribute.format) {
        case Format::Unorm10_10_10_2:
            return packed(static_cast<std::uint32_t>(e * 97 + 5), static_cast<std::uint32_t>(e * 211 + 700),
                          static_cast<std::uint32_t>(1023 - e * 3), index);
        case Format::Float16_16:
            return (0x3c00u + index * 0x47u) | ((0xc100u + index * 0x13u) << 16u);
        case Format::Uscaled8_8_8_8:
            return ((index * 13u + 1u) & 0xffu) | ((255u - index) << 8u) | (((index * 50u) & 0xffu) << 16u) |
                   ((7u + index) << 24u);
        case Format::Sscaled16_16:
            return static_cast<std::uint16_t>(-1000 + e * 333) |
                   (static_cast<std::uint32_t>(static_cast<std::uint16_t>(32767 - e * 2)) << 16u);
        case Format::Float32_32: return word == 0u ? bits(3.5f) : bits(-0.125f);
        case Format::Sscaled10_10_10_2:
            return packed(static_cast<std::uint32_t>(-512 + e * 5), static_cast<std::uint32_t>(511 - e),
                          static_cast<std::uint32_t>(e * 7 - 3), index + 1u);
    }
    return 0;
}

void writeRegion(std::span<std::byte> memory, const Draw& draw, std::uint64_t base) {
    for (std::uint32_t i = 0; i < Layout.size(); ++i) {
        const std::array<std::uint32_t, 2> entry{attributeWord(Layout[i]), divisorMagic(Layout[i].divisor)};
        write(memory, base + AttributeTable + 8u * i, std::span(entry));
    }
    for (std::uint32_t slot = 0; slot < Bindings.size(); ++slot) {
        const auto data = base + VertexData + slot * SlotBytes;
        const auto sharp = buffer(data, Bindings[slot].stride, Bindings[slot].records, 0,
                                  Bindings[slot].stride == 0u ? RawBounds : 0u);
        write(memory, base + BufferTable + 16u * slot, std::span(sharp));
        const std::vector<std::byte> fill(SlotBytes, std::byte{0x5a});
        write(memory, data, std::span<const std::byte>(fill));
    }
    for (const auto& attribute : Layout) {
        const auto data = base + VertexData + attribute.slot * SlotBytes + attribute.offset;
        const auto stride = Bindings[attribute.slot].stride;
        const auto count = stride == 0u ? 1u : Elements;
        for (std::uint32_t e = 0; e < count; ++e) {
            const auto at = data + static_cast<std::uint64_t>(e) * stride;
            if (attribute.format == Format::Float32_32) {
                writeValue(memory, at, element(attribute, e, 0));
                writeValue(memory, at + 4u, element(attribute, e, 1));
                continue;
            }
            const auto value = element(attribute, e, 0);
            writeValue(memory, at, static_cast<std::uint16_t>(value));
            writeValue(memory, at + 2u, static_cast<std::uint16_t>(value >> 16u));
        }
    }
    const std::array<std::uint32_t, 4> arguments{Vertices, Instances, draw.first_vertex, draw.first_instance};
    write(memory, base + Arguments, std::span(arguments));
    const std::vector<std::byte> pattern(OutBytes, std::byte{0xa5});
    write(memory, base + Output, std::span<const std::byte>(pattern));
}

std::int32_t extend(std::uint32_t value, std::uint32_t width) {
    const auto shift = 32u - width;
    return static_cast<std::int32_t>(value << shift) >> shift;
}

std::uint32_t unorm(std::uint32_t value, std::uint32_t width) {
    return bits(static_cast<float>(static_cast<double>(value) / static_cast<double>((1u << width) - 1u)));
}

std::uint32_t half(std::uint32_t value) {
    const auto exponent = static_cast<int>((value >> 10u) & 0x1fu);
    const auto mantissa = static_cast<float>(value & 0x3ffu);
    const float magnitude = std::ldexp(1.0f + mantissa / 1024.0f, exponent - 15);
    return bits((value & 0x8000u) != 0u ? -magnitude : magnitude);
}

std::array<std::uint32_t, 4> decode(const Attribute& attribute, std::uint32_t index) {
    const auto raw = element(attribute, index, 0);
    const auto one = bits(1.0f);
    const auto field = [&](std::uint32_t component) { return (raw >> (10u * component)) & 0x3ffu; };
    switch (attribute.format) {
        case Format::Unorm10_10_10_2:
            return {unorm(field(0), 10), unorm(field(1), 10), unorm(field(2), 10), unorm(raw >> 30u, 2)};
        case Format::Float16_16: return {half(raw & 0xffffu), half(raw >> 16u), 0u, one};
        case Format::Uscaled8_8_8_8:
            return {bits(static_cast<float>(raw & 0xffu)), bits(static_cast<float>((raw >> 8u) & 0xffu)),
                    bits(static_cast<float>((raw >> 16u) & 0xffu)), bits(static_cast<float>(raw >> 24u))};
        case Format::Sscaled16_16:
            return {bits(static_cast<float>(extend(raw & 0xffffu, 16))), bits(static_cast<float>(extend(raw >> 16u, 16))), 0u,
                    one};
        case Format::Float32_32: return {element(attribute, 0, 0), element(attribute, 0, 1), 0u, one};
        case Format::Sscaled10_10_10_2:
            return {bits(static_cast<float>(extend(field(0), 10))), bits(static_cast<float>(extend(field(1), 10))),
                    bits(static_cast<float>(extend(field(2), 10))), one};
    }
    return {};
}

std::array<std::uint32_t, OutBytes / 4u> expected(const Draw& draw) {
    std::array<std::uint32_t, OutBytes / 4u> out{};
    for (std::uint32_t n = 0; n < Instances; ++n) {
        for (std::uint32_t v = 0; v < Vertices; ++v) {
            for (std::uint32_t a = 0; a < Layout.size(); ++a) {
                const auto& attribute = Layout[a];
                const auto index = attribute.instance ? draw.first_instance + n / attribute.divisor : draw.first_vertex + v;
                const auto value = decode(attribute, index);
                std::copy(value.begin(), value.end(), out.begin() + (n * Vertices + v) * (OutStride / 4u) + 4u * a);
            }
        }
    }
    return out;
}

void makeCapture(const std::filesystem::path& path) {
    using AgcDriver::FrameCallKind;
    auto memory = std::vector<std::byte>(GuestBytes);
    const auto commands = drawWords();
    writeVertexShader(memory);
    writePixelShader(memory);
    write(memory, Commands, std::span(commands));
    std::vector<std::uint32_t> depth((5 * Block) / sizeof(std::uint32_t), bits(0.75f));
    write(memory, Depth, std::span<const std::uint32_t>(depth));
    for (std::size_t i = 0; i < Draws.size(); ++i) writeRegion(memory, Draws[i], region(i));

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
    std::array<std::string, Draws.size()> out;
};

Replay replay(const std::filesystem::path& tool, const std::filesystem::path& root, const char* phase, bool wait_manifest) {
    const auto directory = root / "draws";
    const auto run = directory / phase;
    std::filesystem::create_directories(directory / "app0" / "sce_sys");
    std::filesystem::create_directories(run);
    {
        std::ofstream param(directory / "app0" / "sce_sys" / "param.json", std::ios::binary | std::ios::trunc);
        param << "{\"titleId\":\"GVTX00002\",\"appVersion\":\"01.00\"}\n";
        if (!param) throw std::runtime_error("could not write synthetic title metadata");
    }
    makeCapture(run / "capture");
    const auto log = run / "replay.log";
    const auto frames = run / "frames";
    auto command = quote(tool) + " " + quote(run / "capture") + " --strict --no-synthesize --repeat 1 --cold-pipelines" +
                   (wait_manifest ? " --wait-manifest" : "");
    for (std::size_t i = 0; i < Draws.size(); ++i) {
        std::ostringstream dump;
        dump << " --dump 0x" << std::hex << region(i) + Output << std::dec << ':' << OutBytes << ':'
             << quote(run / ("out" + std::to_string(i) + ".bin"));
        command += dump.str();
    }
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
    result.completed = status == 0 && !result.frame.empty();
    for (std::size_t i = 0; i < Draws.size(); ++i) {
        result.out[i] = readFile(run / ("out" + std::to_string(i) + ".bin"));
        result.completed = result.completed && result.out[i].size() == OutBytes;
    }
    return result;
}

std::string mismatch(const std::string& bytes, const Draw& draw) {
    const auto want = expected(draw);
    if (bytes.size() != sizeof(want)) return "wrong size";
    std::ostringstream text;
    for (std::uint32_t i = 0; i < want.size(); ++i) {
        std::uint32_t got = 0;
        std::memcpy(&got, bytes.data() + 4u * i, 4u);
        if (got == want[i]) continue;
        const auto record = i / (OutStride / 4u);
        text << " instance " << record / Vertices << " vertex " << record % Vertices << " attribute "
             << (i % (OutStride / 4u)) / 4u << " component " << i % 4u << ": 0x" << std::hex << got << " instead of 0x"
             << want[i] << std::dec << ';';
    }
    return text.str();
}

void printTail(const std::string& log) {
    constexpr std::size_t TailBytes = 4000;
    std::cerr << (log.size() > TailBytes ? log.substr(log.size() - TailBytes) : log) << '\n';
}

}

int main(int argc, char** argv) {
    try {
        if (argc != 2) throw std::runtime_error("usage: kyty_shim_generic_graphics_vertex_draws_tests <agc_frame_replay>");
        const auto tool = std::filesystem::absolute(argv[1]);
        const auto root = std::filesystem::temp_directory_path() /
                          ("kyty-generic-graphics-vertex-draws-" +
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
            std::cerr << "generic graphics vertex draw replay files: " << root << '\n';
            printTail(result.log);
            throw std::runtime_error(message);
        };
        const auto check = [&](const Replay& result, const char* form) {
            for (std::size_t i = 0; i < Draws.size(); ++i) {
                const auto wrong = mismatch(result.out[i], Draws[i]);
                require(wrong.empty(),
                        std::string("the ") + form + " vertex stage must fetch the vertices and instances of the " +
                            Draws[i].name + " from its first vertex and first instance, with each format, stride, divisor "
                            "and offset of the layout:" + wrong,
                        result);
            }
        };

        const auto seed = replay(tool, root, "seed", false);
        if (!seed.completed) {
            const bool required = std::getenv("ANYPS5_REQUIRE_VULKAN") != nullptr;
            std::cerr << "the seed replay did not complete" << (required ? "" : "; skipping (no usable Vulkan device?)") << '\n';
            printTail(seed.log);
            return required ? 1 : 77;
        }
        check(seed, "exact");
        const auto recorded = readFile(root / "draws" / "_PipelineCache" / "GVTX00002_01.00.kpm");
        require(!recorded.empty() && recorded.find(" dyn") != std::string::npos,
                "the seed must record the vertex stage with its embedded fetch", seed);

        const auto served = replay(tool, root, "live", true);
        const auto first_draw = served.log.find(FirstDraw);
        require(served.completed && served.log.find("generic_refused") == std::string::npos,
                "the generic form of the vertex stage must not be refused", served);
        check(served, "generic");
        require(first_draw != std::string::npos && served.log.find(BuildLine, first_draw) == std::string::npos &&
                    served.log.find(DefectLine, first_draw) == std::string::npos,
                "the recorded draws must be served without building a stage after the first draw", served);
        require(served.frame == seed.frame, "the generic forms must draw the same frame as the exact stages", served);

        if (std::getenv("APS5_REPLAY_KEEP_ARTIFACTS") == nullptr) {
            std::filesystem::remove_all(root);
        } else {
            std::cout << "generic graphics vertex draw replay files: " << root << '\n';
        }
        std::cout << "kyty_shim_generic_graphics_vertex_draws: ok\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
