#include "graphics/shader/recompiler/ir/opcodes/ValueOpcodes.h"

#include <array>

namespace Libs::Graphics::ShaderRecompiler::IR {
namespace {

struct OpcodeMeta {
	std::string_view     name;
	Type                 type     = Type::Void;
	std::array<Type, 16> args     = {};
	size_t               num_args = 0;
};

template <typename... Args>
consteval OpcodeMeta MakeMeta(std::string_view name, Type type, Args... args) {
	static_assert(sizeof...(Args) <= 16);
	OpcodeMeta meta {.name = name, .type = type, .num_args = sizeof...(Args)};
	meta.args.fill(Type::Void);
	size_t index = 0;
	((meta.args[index++] = args), ...);
	return meta;
}

constexpr Type Void            = Type::Void;
constexpr Type Opaque          = Type::Opaque;
constexpr Type ScalarReg       = Type::ScalarReg;
constexpr Type VectorReg       = Type::VectorReg;
constexpr Type U1              = Type::U1;
constexpr Type U8              = Type::U8;
constexpr Type U16             = Type::U16;
constexpr Type U32             = Type::U32;
constexpr Type U64             = Type::U64;
constexpr Type F16             = Type::F16;
constexpr Type F32             = Type::F32;
constexpr Type F64             = Type::F64;
constexpr Type U32x2           = Type::U32x2;
constexpr Type U32x3           = Type::U32x3;
constexpr Type U32x4           = Type::U32x4;
constexpr Type F32x2           = Type::F32x2;
constexpr Type SrtResource     = Type::SrtResource;
constexpr Type BufferResource  = Type::BufferResource;
constexpr Type AddressResource = Type::AddressResource;
constexpr Type ImageResource   = Type::ImageResource;
constexpr Type SamplerResource = Type::SamplerResource;
constexpr Type ImageAddress    = Type::ImageAddress;
constexpr Type Bvh8Result      = Type::Bvh8Result;

constexpr std::array<OpcodeMeta, static_cast<size_t>(ValueOpcode::Count)> MetaTable = {{
#define VALUE_OPCODE(name, ...) MakeMeta(#name __VA_OPT__(, ) __VA_ARGS__),
#include "graphics/shader/recompiler/ir/opcodes/ValueOpcodes.inc"
#undef VALUE_OPCODE
}};

}

Type ArgTypeOf(ValueOpcode opcode, size_t index) {
	const auto& meta = MetaTable[static_cast<size_t>(opcode)];
	return meta.args.at(index);
}

std::string_view ValueOpcodeName(ValueOpcode opcode) {
	return MetaTable[static_cast<size_t>(opcode)].name;
}

uint32_t BufferComponentCount(ValueOpcode opcode) {
	switch (opcode) {
		case ValueOpcode::BufferAtomicSwap64:
		case ValueOpcode::BufferAtomicIAdd64:
		case ValueOpcode::BufferAtomicUMin64:
		case ValueOpcode::BufferAtomicAnd64:
		case ValueOpcode::BufferAtomicOr64:
		case ValueOpcode::LoadBufferU32x2:
		case ValueOpcode::StoreBufferU32x2: return 2u;
		case ValueOpcode::LoadBufferU32x3:
		case ValueOpcode::StoreBufferU32x3: return 3u;
		case ValueOpcode::LoadBufferU32x4:
		case ValueOpcode::StoreBufferU32x4: return 4u;
		default: return BufferAccessOf(opcode) == BufferAccess::None ? 0u : 1u;
	}
}

uint32_t SharedComponentCount(ValueOpcode opcode) {
	switch (opcode) {
		case ValueOpcode::SharedAtomicIAdd64:
		case ValueOpcode::SharedAtomicOr64:
		case ValueOpcode::SharedAtomicUMax64:
		case ValueOpcode::SharedAtomicCmpSwap64:
		case ValueOpcode::LoadSharedU32x2:
		case ValueOpcode::WriteSharedU32x2: return 2u;
		case ValueOpcode::LoadSharedU32x3:
		case ValueOpcode::WriteSharedU32x3: return 3u;
		case ValueOpcode::LoadSharedU32x4:
		case ValueOpcode::WriteSharedU32x4: return 4u;
		default: return SharedAccessOf(opcode) == SharedAccess::None ? 0u : 1u;
	}
}

}
