#include "graphics/shader/recompiler/backend/spirv/SpirvEmitter.h"

#include "common/logging/log.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <spirv-tools/libspirv.hpp>
#include <spirv/unified1/spirv.hpp>

namespace Libs::Graphics::ShaderRecompiler::Spirv {
namespace {

enum class Section { Header, Entry, Name, Annotation, Declaration, Function };

struct Instruction {
	uint32_t offset;
	uint32_t ids;
	uint32_t result;
	uint32_t function;
	uint16_t words;
	uint16_t id_count;
	spv::Op opcode;
	Section section;
};

struct Module {
	const std::vector<uint32_t>& words;
	std::vector<Instruction> instructions;
	std::vector<uint16_t> id_offsets;
	std::vector<uint32_t> definitions;
	std::vector<uint32_t> function_ends;
	uint32_t offset = 5;
	uint32_t function = 0;
	std::string failure;

	explicit Module(const std::vector<uint32_t>& source)
	    : words(source), definitions(source[3]), function_ends(source[3]) {
		instructions.reserve(source.size() / 4u);
		id_offsets.reserve(source.size() * 3u / 4u);
	}

	void Reset() {
		instructions.clear();
		id_offsets.clear();
		std::fill(definitions.begin(), definitions.end(), 0u);
		std::fill(function_ends.begin(), function_ends.end(), 0u);
		offset = 5;
		function = 0;
		failure.clear();
	}

	std::span<const uint16_t> IdOffsets(const Instruction& inst) const {
		return std::span<const uint16_t>(id_offsets).subspan(inst.ids, inst.id_count);
	}

	uint32_t Word(const Instruction& inst, uint16_t index) const { return words[inst.offset + index]; }

	static spv_result_t ParseInstruction(void* data, const spv_parsed_instruction_t* parsed) {
		auto& module = *static_cast<Module*>(data);
		const auto opcode = static_cast<spv::Op>(parsed->opcode);
		const auto result = parsed->result_id;
		const auto index = static_cast<uint32_t>(module.instructions.size());
		if (opcode == spv::OpFunction) module.function = result;
		auto section = Section::Header;
		if (module.function != 0) {
			section = Section::Function;
		} else if (opcode == spv::OpEntryPoint) {
			section = Section::Entry;
		} else if (opcode == spv::OpName || opcode == spv::OpMemberName) {
			section = Section::Name;
		} else if (opcode == spv::OpDecorate || opcode == spv::OpMemberDecorate ||
		           opcode == spv::OpDecorateString || opcode == spv::OpMemberDecorateString) {
			section = Section::Annotation;
		} else if (result != 0 && opcode != spv::OpExtInstImport && opcode != spv::OpString) {
			section = Section::Declaration;
		}
		if (opcode == spv::OpTypeForwardPointer || opcode == spv::OpDecorationGroup ||
		    opcode == spv::OpDecorateId) {
			module.failure = "unsupported opcode " + std::to_string(parsed->opcode) + " at word " +
			                 std::to_string(module.offset);
			return SPV_UNSUPPORTED;
		}
		const auto ids = static_cast<uint32_t>(module.id_offsets.size());
		for (uint16_t i = 0; i < parsed->num_operands; i++) {
			const auto& operand = parsed->operands[i];
			if (operand.type >= SPV_OPERAND_TYPE_ID && operand.type <= SPV_OPERAND_TYPE_SCOPE_ID) {
				if (parsed->words[operand.offset] >= module.definitions.size()) {
					module.failure = "id " + std::to_string(parsed->words[operand.offset]) + " out of bound " +
					                 std::to_string(module.definitions.size()) + " at word " + std::to_string(module.offset);
					return SPV_ERROR_INVALID_ID;
				}
				module.id_offsets.push_back(operand.offset);
			}
		}
		module.instructions.push_back({module.offset, ids, result, module.function, parsed->num_words,
		                               static_cast<uint16_t>(module.id_offsets.size() - ids), opcode, section});
		module.offset += parsed->num_words;
		if (result != 0) module.definitions[result] = index + 1;
		if (opcode == spv::OpFunctionEnd) {
			module.function_ends[module.function] = index + 1;
			module.function = 0;
		}
		return SPV_SUCCESS;
	}
};

bool SimpleDecoration(uint32_t deco) {
	return deco != spv::DecorationUniformId && deco != spv::DecorationAlignmentId &&
	       deco != spv::DecorationMaxByteOffsetId && deco != spv::DecorationCounterBuffer &&
	       (deco < 5000u || deco == spv::DecorationNonUniform || deco == spv::DecorationPerPrimitiveEXT ||
	        deco == spv::DecorationPerVertexKHR);
}

bool TryFastParse(Module& module) {
	const auto& words = module.words;
	if (words.size() < 5u || words[0] != spv::MagicNumber || words[3] == 0u || words[4] != 0u ||
	    (words[1] & 0xff0000ffu) != 0u) {
		return false;
	}
	const uint32_t bound = words[3];
	std::vector<uint8_t> id_int_words(bound, 0);
	uint32_t glsl_import = 0;
	for (uint32_t offset = 5u; offset < words.size();) {
		const uint32_t head = words[offset];
		const uint16_t wc = static_cast<uint16_t>(head >> spv::WordCountShift);
		const auto opcode = static_cast<spv::Op>(head & spv::OpCodeMask);
		if (wc == 0u || wc > words.size() - offset) return false;
		const auto ids_start = static_cast<uint32_t>(module.id_offsets.size());
		const auto push_id = [&](uint16_t rel) -> bool {
			if (rel >= wc) return false;
			const uint32_t id = words[offset + rel];
			if (id == 0u || id >= bound) return false;
			module.id_offsets.push_back(rel);
			return true;
		};
		const auto push_id_range = [&](uint16_t first, uint16_t last) -> bool {
			if (last > wc) return false;
			for (uint16_t rel = first; rel < last; rel++) {
				const uint32_t id = words[offset + rel];
				if (id == 0u || id >= bound) return false;
				module.id_offsets.push_back(rel);
			}
			return true;
		};
		const auto parse_memory_access = [&](uint16_t start_word) -> bool {
			if (start_word == wc) return true;
			if (start_word > wc) return false;
			const uint32_t mask = words[offset + start_word];
			if ((mask & ~0x3fu) != 0u) return false;
			uint16_t cursor = static_cast<uint16_t>(start_word + 1u);
			if ((mask & spv::MemoryAccessAlignedMask) != 0u) cursor++;
			if ((mask & spv::MemoryAccessMakePointerAvailableMask) != 0u) {
				if (!push_id(cursor)) return false;
				cursor++;
			}
			if ((mask & spv::MemoryAccessMakePointerVisibleMask) != 0u) {
				if (!push_id(cursor)) return false;
				cursor++;
			}
			return cursor == wc;
		};
		uint32_t result = 0;
		uint32_t result_type = 0;
		switch (opcode) {
			case spv::OpTypeForwardPointer:
			case spv::OpDecorationGroup:
			case spv::OpDecorateId: return false;
			case spv::OpNop:
			case spv::OpReturn:
			case spv::OpKill:
			case spv::OpUnreachable:
			case spv::OpTerminateInvocation:
			case spv::OpFunctionEnd:
			case spv::OpNoLine:
			case spv::OpBeginInvocationInterlockEXT:
			case spv::OpEndInvocationInterlockEXT:
				if (wc != 1u) return false;
				break;
			case spv::OpCapability:
			case spv::OpExtension:
			case spv::OpMemoryModel:
			case spv::OpSourceExtension:
			case spv::OpSourceContinued:
			case spv::OpModuleProcessed: break;
			case spv::OpSource:
				if (wc < 3u) return false;
				if (wc >= 4u && !push_id(3u)) return false;
				break;
			case spv::OpExtInstImport:
				if (wc < 3u) return false;
				result = words[offset + 1];
				if (!push_id(1u)) return false;
				if (wc == 6u && words[offset + 5] == 0u &&
				    std::memcmp(&words[offset + 2], "GLSL.std.450\0\0\0\0", 16) == 0) {
					glsl_import = result;
				}
				break;
			case spv::OpString:
				if (wc < 3u) return false;
				result = words[offset + 1];
				if (!push_id(1u)) return false;
				break;
			case spv::OpLabel:
			case spv::OpTypeVoid:
			case spv::OpTypeBool:
			case spv::OpTypeSampler:
			case spv::OpTypeAccelerationStructureKHR:
			case spv::OpTypeRayQueryKHR:
				if (wc != 2u) return false;
				result = words[offset + 1];
				if (!push_id(1u)) return false;
				break;
			case spv::OpTypeInt:
				if (wc != 4u) return false;
				result = words[offset + 1];
				if (!push_id(1u)) return false;
				if (words[offset + 2] >= 1u && words[offset + 2] <= 64u) {
					id_int_words[result] = static_cast<uint8_t>(0x80u | ((words[offset + 2] + 31u) / 32u));
				}
				break;
			case spv::OpTypeFloat:
				if (wc != 3u && wc != 4u) return false;
				result = words[offset + 1];
				if (!push_id(1u)) return false;
				break;
			case spv::OpBranch:
			case spv::OpReturnValue:
				if (wc != 2u || !push_id(1u)) return false;
				break;
			case spv::OpSelectionMerge:
				if (wc != 3u || !push_id(1u)) return false;
				break;
			case spv::OpLine:
				if (wc != 4u || !push_id(1u)) return false;
				break;
			case spv::OpExecutionMode:
			case spv::OpName:
				if (wc < 3u || !push_id(1u)) return false;
				break;
			case spv::OpMemberName:
				if (wc < 4u || !push_id(1u)) return false;
				break;
			case spv::OpDecorate:
				if (wc < 3u || !SimpleDecoration(words[offset + 2]) || !push_id(1u)) return false;
				break;
			case spv::OpMemberDecorate:
				if (wc < 4u || !SimpleDecoration(words[offset + 3]) || !push_id(1u)) return false;
				break;
			case spv::OpDecorateString:
				if (wc < 4u || !SimpleDecoration(words[offset + 2]) || !push_id(1u)) return false;
				break;
			case spv::OpMemberDecorateString:
				if (wc < 5u || !SimpleDecoration(words[offset + 3]) || !push_id(1u)) return false;
				break;
			case spv::OpLoopMerge:
				if (wc < 4u || !push_id(1u) || !push_id(2u)) return false;
				break;
			case spv::OpMemoryBarrier:
				if (wc != 3u || !push_id(1u) || !push_id(2u)) return false;
				break;
			case spv::OpBranchConditional:
				if (wc < 4u || !push_id_range(1u, 4u)) return false;
				break;
			case spv::OpControlBarrier:
				if (wc != 4u || !push_id_range(1u, 4u)) return false;
				break;
			case spv::OpSwitch: {
				if (wc < 3u || !push_id(1u) || !push_id(2u)) return false;
				const uint8_t lit_words = id_int_words[words[offset + 1]];
				if (lit_words == 0u || (lit_words & 0x80u) != 0u) return false;
				const uint16_t step = static_cast<uint16_t>(lit_words + 1u);
				if ((wc - 3u) % step != 0u) return false;
				for (uint16_t rel = static_cast<uint16_t>(3u + lit_words); rel < wc; rel += step) {
					if (!push_id(rel)) return false;
				}
				break;
			}
			case spv::OpEntryPoint: {
				if (wc < 4u || !push_id(2u)) return false;
				bool nul_found = false;
				uint16_t name_end = 3u;
				while (name_end < wc) {
					const uint32_t w = words[offset + name_end++];
					if (((w - 0x01010101u) & ~w & 0x80808080u) != 0u) {
						nul_found = true;
						break;
					}
				}
				if (!nul_found || !push_id_range(name_end, wc)) return false;
				break;
			}
			case spv::OpTypeVector:
			case spv::OpTypeMatrix:
				if (wc != 4u) return false;
				result = words[offset + 1];
				if (!push_id(1u) || !push_id(2u)) return false;
				break;
			case spv::OpTypeImage:
				if (wc != 9u && wc != 10u) return false;
				result = words[offset + 1];
				if (!push_id(1u) || !push_id(2u)) return false;
				break;
			case spv::OpTypeSampledImage:
			case spv::OpTypeRuntimeArray:
				if (wc != 3u) return false;
				result = words[offset + 1];
				if (!push_id(1u) || !push_id(2u)) return false;
				break;
			case spv::OpTypeArray:
				if (wc != 4u) return false;
				result = words[offset + 1];
				if (!push_id_range(1u, 4u)) return false;
				break;
			case spv::OpTypePointer:
				if (wc != 4u) return false;
				result = words[offset + 1];
				if (!push_id(1u) || !push_id(3u)) return false;
				break;
			case spv::OpTypeStruct:
				if (wc < 2u) return false;
				result = words[offset + 1];
				if (!push_id_range(1u, wc)) return false;
				break;
			case spv::OpTypeFunction:
				if (wc < 3u) return false;
				result = words[offset + 1];
				if (!push_id_range(1u, wc)) return false;
				break;
			case spv::OpConstant:
			case spv::OpSpecConstant:
				if (wc < 4u) return false;
				result = words[offset + 2];
				result_type = words[offset + 1];
				if (!push_id_range(1u, 3u)) return false;
				break;
			case spv::OpConstantTrue:
			case spv::OpConstantFalse:
			case spv::OpConstantNull:
			case spv::OpSpecConstantTrue:
			case spv::OpSpecConstantFalse:
				if (wc != 3u) return false;
				result = words[offset + 2];
				result_type = words[offset + 1];
				if (!push_id_range(1u, 3u)) return false;
				break;
			case spv::OpUndef:
			case spv::OpFunctionParameter:
				if (wc != 3u) return false;
				result = words[offset + 2];
				result_type = words[offset + 1];
				if (!push_id_range(1u, 3u)) return false;
				break;
			case spv::OpConstantComposite:
			case spv::OpSpecConstantComposite:
				if (wc < 3u) return false;
				result = words[offset + 2];
				result_type = words[offset + 1];
				if (!push_id_range(1u, wc)) return false;
				break;
			case spv::OpVariable:
				if (wc != 4u && wc != 5u) return false;
				result = words[offset + 2];
				result_type = words[offset + 1];
				if (!push_id_range(1u, 3u)) return false;
				if (wc == 5u && !push_id(4u)) return false;
				break;
			case spv::OpFunction:
				if (wc != 5u || module.function != 0u) return false;
				result = words[offset + 2];
				if (!push_id(1u) || !push_id(2u) || !push_id(4u)) return false;
				module.function = result;
				break;
			case spv::OpLoad:
				if (wc < 4u) return false;
				result = words[offset + 2];
				result_type = words[offset + 1];
				if (!push_id_range(1u, 4u) || !parse_memory_access(4u)) return false;
				break;
			case spv::OpStore:
				if (wc < 3u || !push_id_range(1u, 3u) || !parse_memory_access(3u)) return false;
				break;
			case spv::OpCopyMemory:
				if (wc != 3u || !push_id_range(1u, 3u)) return false;
				break;
			case spv::OpArrayLength:
				if (wc != 5u) return false;
				result = words[offset + 2];
				result_type = words[offset + 1];
				if (!push_id_range(1u, 4u)) return false;
				break;
			case spv::OpCompositeExtract:
				if (wc < 5u) return false;
				result = words[offset + 2];
				result_type = words[offset + 1];
				if (!push_id_range(1u, 4u)) return false;
				break;
			case spv::OpCompositeInsert:
				if (wc < 6u) return false;
				result = words[offset + 2];
				result_type = words[offset + 1];
				if (!push_id_range(1u, 5u)) return false;
				break;
			case spv::OpVectorShuffle:
				if (wc < 5u) return false;
				result = words[offset + 2];
				result_type = words[offset + 1];
				if (!push_id_range(1u, 5u)) return false;
				break;
			case spv::OpExtInst:
				if (wc < 5u || glsl_import == 0u || words[offset + 3] != glsl_import) return false;
				result = words[offset + 2];
				result_type = words[offset + 1];
				if (!push_id_range(1u, 4u) || !push_id_range(5u, wc)) return false;
				break;
			case spv::OpPhi:
			case spv::OpSelect:
			case spv::OpAccessChain:
			case spv::OpInBoundsAccessChain:
			case spv::OpPtrAccessChain:
			case spv::OpCompositeConstruct:
			case spv::OpCopyObject:
			case spv::OpBitcast:
			case spv::OpFunctionCall:
			case spv::OpVectorTimesScalar:
			case spv::OpDot:
			case spv::OpAny:
			case spv::OpAll:
			case spv::OpIsNan:
			case spv::OpIsInf:
			case spv::OpQuantizeToF16:
			case spv::OpVectorExtractDynamic:
			case spv::OpVectorInsertDynamic:
			case spv::OpConvertFToU:
			case spv::OpConvertFToS:
			case spv::OpConvertSToF:
			case spv::OpConvertUToF:
			case spv::OpUConvert:
			case spv::OpSConvert:
			case spv::OpFConvert:
			case spv::OpConvertPtrToU:
			case spv::OpConvertUToPtr:
			case spv::OpConvertUToAccelerationStructureKHR:
			case spv::OpSNegate:
			case spv::OpFNegate:
			case spv::OpIAdd:
			case spv::OpFAdd:
			case spv::OpISub:
			case spv::OpFSub:
			case spv::OpIMul:
			case spv::OpFMul:
			case spv::OpUDiv:
			case spv::OpSDiv:
			case spv::OpFDiv:
			case spv::OpUMod:
			case spv::OpSRem:
			case spv::OpSMod:
			case spv::OpFRem:
			case spv::OpFMod:
			case spv::OpIAddCarry:
			case spv::OpISubBorrow:
			case spv::OpUMulExtended:
			case spv::OpSMulExtended:
			case spv::OpShiftRightLogical:
			case spv::OpShiftRightArithmetic:
			case spv::OpShiftLeftLogical:
			case spv::OpBitwiseOr:
			case spv::OpBitwiseXor:
			case spv::OpBitwiseAnd:
			case spv::OpNot:
			case spv::OpBitFieldInsert:
			case spv::OpBitFieldSExtract:
			case spv::OpBitFieldUExtract:
			case spv::OpBitReverse:
			case spv::OpBitCount:
			case spv::OpLogicalEqual:
			case spv::OpLogicalNotEqual:
			case spv::OpLogicalOr:
			case spv::OpLogicalAnd:
			case spv::OpLogicalNot:
			case spv::OpIEqual:
			case spv::OpINotEqual:
			case spv::OpUGreaterThan:
			case spv::OpSGreaterThan:
			case spv::OpUGreaterThanEqual:
			case spv::OpSGreaterThanEqual:
			case spv::OpULessThan:
			case spv::OpSLessThan:
			case spv::OpULessThanEqual:
			case spv::OpSLessThanEqual:
			case spv::OpFOrdEqual:
			case spv::OpFUnordEqual:
			case spv::OpFOrdNotEqual:
			case spv::OpFUnordNotEqual:
			case spv::OpFOrdLessThan:
			case spv::OpFUnordLessThan:
			case spv::OpFOrdGreaterThan:
			case spv::OpFUnordGreaterThan:
			case spv::OpFOrdLessThanEqual:
			case spv::OpFUnordLessThanEqual:
			case spv::OpFOrdGreaterThanEqual:
			case spv::OpFUnordGreaterThanEqual:
			case spv::OpDPdx:
			case spv::OpDPdy:
			case spv::OpFwidth:
			case spv::OpDPdxFine:
			case spv::OpDPdyFine:
			case spv::OpDPdxCoarse:
			case spv::OpDPdyCoarse:
			case spv::OpSampledImage:
			case spv::OpImage:
			case spv::OpImageTexelPointer:
			case spv::OpImageQuerySizeLod:
			case spv::OpImageQuerySize:
			case spv::OpImageQueryLod:
			case spv::OpImageQueryLevels:
			case spv::OpImageQuerySamples:
			case spv::OpReadClockKHR:
			case spv::OpAtomicLoad:
			case spv::OpAtomicExchange:
			case spv::OpAtomicCompareExchange:
			case spv::OpAtomicIIncrement:
			case spv::OpAtomicIDecrement:
			case spv::OpAtomicIAdd:
			case spv::OpAtomicISub:
			case spv::OpAtomicSMin:
			case spv::OpAtomicUMin:
			case spv::OpAtomicSMax:
			case spv::OpAtomicUMax:
			case spv::OpAtomicAnd:
			case spv::OpAtomicOr:
			case spv::OpAtomicXor:
			case spv::OpAtomicFMinEXT:
			case spv::OpAtomicFMaxEXT:
			case spv::OpAtomicFAddEXT:
			case spv::OpGroupNonUniformElect:
			case spv::OpGroupNonUniformAll:
			case spv::OpGroupNonUniformAny:
			case spv::OpGroupNonUniformAllEqual:
			case spv::OpGroupNonUniformBroadcast:
			case spv::OpGroupNonUniformBroadcastFirst:
			case spv::OpGroupNonUniformBallot:
			case spv::OpGroupNonUniformInverseBallot:
			case spv::OpGroupNonUniformBallotBitExtract:
			case spv::OpGroupNonUniformBallotFindLSB:
			case spv::OpGroupNonUniformBallotFindMSB:
			case spv::OpGroupNonUniformShuffle:
			case spv::OpGroupNonUniformShuffleXor:
			case spv::OpGroupNonUniformShuffleUp:
			case spv::OpGroupNonUniformShuffleDown:
			case spv::OpGroupNonUniformQuadBroadcast:
			case spv::OpGroupNonUniformQuadSwap:
			case spv::OpRayQueryProceedKHR:
			case spv::OpRayQueryGetIntersectionTypeKHR:
			case spv::OpRayQueryGetIntersectionTKHR:
			case spv::OpRayQueryGetIntersectionInstanceCustomIndexKHR:
			case spv::OpRayQueryGetIntersectionInstanceIdKHR:
			case spv::OpRayQueryGetIntersectionInstanceShaderBindingTableRecordOffsetKHR:
			case spv::OpRayQueryGetIntersectionGeometryIndexKHR:
			case spv::OpRayQueryGetIntersectionPrimitiveIndexKHR:
			case spv::OpRayQueryGetIntersectionBarycentricsKHR:
			case spv::OpRayQueryGetIntersectionFrontFaceKHR:
			case spv::OpRayQueryGetIntersectionCandidateAABBOpaqueKHR:
			case spv::OpRayQueryGetIntersectionObjectRayDirectionKHR:
			case spv::OpRayQueryGetIntersectionObjectRayOriginKHR:
			case spv::OpRayQueryGetWorldRayDirectionKHR:
			case spv::OpRayQueryGetWorldRayOriginKHR:
			case spv::OpRayQueryGetRayTMinKHR:
			case spv::OpRayQueryGetRayFlagsKHR:
			case spv::OpRayQueryGetIntersectionObjectToWorldKHR:
			case spv::OpRayQueryGetIntersectionWorldToObjectKHR:
			case spv::OpGroupAll:
			case spv::OpImageSparseTexelsResident:
			case spv::OpAtomicFlagTestAndSet:
			case spv::OpSubgroupBallotKHR:
			case spv::OpSubgroupFirstInvocationKHR:
			case spv::OpSubgroupAllKHR:
			case spv::OpSubgroupAnyKHR:
			case spv::OpSubgroupAllEqualKHR:
			case spv::OpGroupNonUniformRotateKHR:
			case spv::OpSubgroupReadInvocationKHR:
			case spv::OpGroupNonUniformQuadAllKHR:
			case spv::OpGroupNonUniformQuadAnyKHR:
			case spv::OpGroupNonUniformPartitionNV:
				if (wc < 3u) return false;
				result = words[offset + 2];
				result_type = words[offset + 1];
				if (!push_id_range(1u, wc)) return false;
				break;
			case spv::OpAtomicStore:
			case spv::OpAtomicFlagClear:
			case spv::OpRayQueryInitializeKHR:
			case spv::OpRayQueryTerminateKHR:
			case spv::OpRayQueryConfirmIntersectionKHR:
			case spv::OpEmitMeshTasksEXT:
			case spv::OpSetMeshOutputsEXT:
				if (wc < 2u || !push_id_range(1u, wc)) return false;
				break;
			case spv::OpGroupSMax:
			case spv::OpGroupIAddNonUniformAMD:
			case spv::OpGroupSMaxNonUniformAMD:
				if (wc != 6u) return false;
				result = words[offset + 2];
				result_type = words[offset + 1];
				if (!push_id_range(1u, 4u) || !push_id(5u)) return false;
				break;
			case spv::OpGroupNonUniformBallotBitCount:
			case spv::OpGroupNonUniformIAdd:
			case spv::OpGroupNonUniformFAdd:
			case spv::OpGroupNonUniformIMul:
			case spv::OpGroupNonUniformFMul:
			case spv::OpGroupNonUniformSMin:
			case spv::OpGroupNonUniformUMin:
			case spv::OpGroupNonUniformFMin:
			case spv::OpGroupNonUniformSMax:
			case spv::OpGroupNonUniformUMax:
			case spv::OpGroupNonUniformFMax:
			case spv::OpGroupNonUniformBitwiseAnd:
			case spv::OpGroupNonUniformBitwiseOr:
			case spv::OpGroupNonUniformBitwiseXor:
			case spv::OpGroupNonUniformLogicalAnd:
			case spv::OpGroupNonUniformLogicalOr:
			case spv::OpGroupNonUniformLogicalXor:
				if (wc != 6u && wc != 7u) return false;
				result = words[offset + 2];
				result_type = words[offset + 1];
				if (!push_id_range(1u, 4u) || !push_id(5u) || (wc == 7u && !push_id(6u))) return false;
				break;
			case spv::OpImageSampleImplicitLod:
			case spv::OpImageSampleExplicitLod:
			case spv::OpImageFetch:
			case spv::OpImageRead:
			case spv::OpImageSampleDrefImplicitLod:
			case spv::OpImageSampleDrefExplicitLod:
			case spv::OpImageGather:
			case spv::OpImageDrefGather:
			case spv::OpImageWrite:
			case spv::OpImageSparseSampleImplicitLod:
			case spv::OpImageSparseSampleExplicitLod:
			case spv::OpImageSparseFetch:
			case spv::OpImageSparseGather:
			case spv::OpImageSparseDrefGather:
			case spv::OpImageSparseRead: {
				const bool is_write = opcode == spv::OpImageWrite;
				const bool has_dref_or_comp = opcode == spv::OpImageSampleDrefImplicitLod ||
				                              opcode == spv::OpImageSampleDrefExplicitLod ||
				                              opcode == spv::OpImageGather ||
				                              opcode == spv::OpImageDrefGather ||
				                              opcode == spv::OpImageSparseGather ||
				                              opcode == spv::OpImageSparseDrefGather;
				const uint16_t base = is_write ? 4u : has_dref_or_comp ? 6u : 5u;
				if (wc < base) return false;
				if (!is_write) {
					result = words[offset + 2];
					result_type = words[offset + 1];
				}
				if (!push_id_range(1u, base)) return false;
				if (base < wc) {
					const uint32_t mask = words[offset + base];
					if ((mask & ~0x7fffu) != 0u) return false;
					const uint32_t extra_ids = static_cast<uint32_t>(std::popcount(mask & 0x03ffu)) +
					                           ((mask & 0x0004u) != 0u ? 1u : 0u);
					if (static_cast<uint32_t>(base) + 1u + extra_ids != wc) return false;
					if (!push_id_range(static_cast<uint16_t>(base + 1u), wc)) return false;
				}
				break;
			}
			default: return false;
		}
		if (result != 0u && result_type != 0u) {
			const uint8_t type_info = id_int_words[result_type];
			if ((type_info & 0x80u) != 0u) id_int_words[result] = static_cast<uint8_t>(type_info & 0x7fu);
		}
		auto section = Section::Header;
		if (module.function != 0) {
			section = Section::Function;
		} else if (opcode == spv::OpEntryPoint) {
			section = Section::Entry;
		} else if (opcode == spv::OpName || opcode == spv::OpMemberName) {
			section = Section::Name;
		} else if (opcode == spv::OpDecorate || opcode == spv::OpMemberDecorate ||
		           opcode == spv::OpDecorateString || opcode == spv::OpMemberDecorateString) {
			section = Section::Annotation;
		} else if (result != 0 && opcode != spv::OpExtInstImport && opcode != spv::OpString) {
			section = Section::Declaration;
		}
		const auto index = static_cast<uint32_t>(module.instructions.size());
		module.instructions.push_back({offset, ids_start, result, module.function, wc,
		                               static_cast<uint16_t>(module.id_offsets.size() - ids_start), opcode,
		                               section});
		offset += wc;
		module.offset = offset;
		if (result != 0) module.definitions[result] = index + 1;
		if (opcode == spv::OpFunctionEnd) {
			if (module.function == 0) return false;
			module.function_ends[module.function] = index + 1;
			module.function = 0;
		}
	}
	return module.function == 0;
}

}

bool Canonicalize(std::vector<uint32_t>& words) {
	if (words.size() < 5) return false;
	Module module(words);
	if (!TryFastParse(module)) {
		module.Reset();
		thread_local const spvtools::Context context(SPV_ENV_UNIVERSAL_1_6);
		spv_diagnostic diagnostic = nullptr;
		const auto parsed = spvBinaryParse(context.CContext(), &module, words.data(), words.size(), nullptr,
		                                   Module::ParseInstruction, &diagnostic);
		if (parsed != SPV_SUCCESS) {
			static std::atomic_flag reported;
			if (!reported.test_and_set(std::memory_order_relaxed)) {
				std::string reason = module.failure;
				if (diagnostic != nullptr && diagnostic->error != nullptr) reason = diagnostic->error;
				if (reason.empty()) reason = "parser result " + std::to_string(parsed);
				LOGF("ShaderRecompiler cannot canonicalize SPIR-V, later parse failures are not reported: %s\n",
				     reason.c_str());
			}
			spvDiagnosticDestroy(diagnostic);
			return false;
		}
		spvDiagnosticDestroy(diagnostic);
	}

	std::vector<uint8_t> live_functions(module.definitions.size(), 0);
	std::vector<uint32_t> pending;
	const auto use_function = [&](uint32_t id) {
		if (!live_functions[id]) {
			live_functions[id] = 1;
			pending.push_back(id);
		}
	};
	for (const auto& inst: module.instructions) {
		if (inst.section == Section::Entry) use_function(module.Word(inst, 2));
	}
	while (!pending.empty()) {
		const auto id = pending.back();
		pending.pop_back();
		if (module.function_ends[id] == 0) return false;
		for (uint32_t i = module.definitions[id] - 1; i < module.function_ends[id]; i++) {
			const auto& inst = module.instructions[i];
			if (inst.opcode == spv::OpFunctionCall) use_function(module.Word(inst, 3));
		}
	}

	std::vector<uint8_t> used(module.definitions.size(), 0);
	std::vector<uint32_t> declarations;
	const auto use = [&](auto&& self, uint32_t id) -> void {
		if (used[id] || module.definitions[id] == 0) return;
		used[id] = 1;
		const auto index = module.definitions[id] - 1;
		const auto& def = module.instructions[index];
		if (def.section != Section::Declaration) return;
		for (auto operand: module.IdOffsets(def)) {
			const auto dependency = module.Word(def, operand);
			if (dependency != id) self(self, dependency);
		}
		declarations.push_back(index);
	};
	for (const auto& inst: module.instructions) {
		if (inst.section == Section::Entry) {
			for (auto operand: module.IdOffsets(inst).subspan(1)) {
				const auto id = module.Word(inst, operand);
				if (module.definitions[id] == 0) return false;
				const auto& def = module.instructions[module.definitions[id] - 1];
				if (def.opcode != spv::OpVariable) return false;
				const auto storage_class = module.Word(def, 3);
				if (storage_class == spv::StorageClassInput || storage_class == spv::StorageClassOutput) use(use, id);
			}
		} else if (inst.opcode == spv::OpDecorate && inst.words >= 4 &&
		           module.Word(inst, 2) == spv::DecorationBuiltIn &&
		           module.Word(inst, 3) == spv::BuiltInWorkgroupSize) {
			use(use, module.Word(inst, 1));
		} else if ((inst.section == Section::Function && live_functions[inst.function]) ||
		           (inst.section == Section::Header && inst.result == 0)) {
			for (auto operand: module.IdOffsets(inst)) use(use, module.Word(inst, operand));
		}
	}

	std::vector<uint32_t> ids(module.definitions.size());
	uint32_t next_id = 1;
	for (const auto& inst: module.instructions) {
		if (inst.section == Section::Header && inst.result != 0 && used[inst.result]) ids[inst.result] = next_id++;
	}
	for (auto index: declarations) ids[module.instructions[index].result] = next_id++;
	for (const auto& inst: module.instructions) {
		if (inst.section == Section::Function && inst.result != 0 && live_functions[inst.function]) ids[inst.result] = next_id++;
	}

	std::vector<uint32_t> canonical(words.begin(), words.begin() + 5);
	canonical.reserve(words.size());
	canonical[3] = next_id;
	const auto append = [&](std::vector<uint32_t>& output, const Instruction& inst) {
		const auto begin = output.size();
		output.resize(begin + inst.words);
		std::memcpy(output.data() + begin, words.data() + inst.offset, inst.words * sizeof(uint32_t));
		for (auto operand: module.IdOffsets(inst)) output[begin + operand] = ids[module.Word(inst, operand)];
	};
	const auto append_sorted = [&](Section section) {
		struct Entry {
			uint32_t w0;
			uint32_t w1;
			uint32_t begin;
			uint32_t size;
		};
		std::vector<uint32_t> scratch;
		std::vector<Entry> entries;
		if (section == Section::Annotation) {
			scratch.reserve(module.instructions.size() / 2u);
			entries.reserve(module.instructions.size() / 8u);
		}
		for (const auto& inst: module.instructions) {
			if (inst.section != section || ids[module.Word(inst, 1)] == 0) continue;
			const auto begin = static_cast<uint32_t>(scratch.size());
			append(scratch, inst);
			const auto size = static_cast<uint32_t>(scratch.size()) - begin;
			entries.push_back({scratch[begin], scratch[begin + 1], begin, size});
		}
		std::ranges::sort(entries, [&](const Entry& a, const Entry& b) {
			if (a.w0 != b.w0) return a.w0 < b.w0;
			if (a.w1 != b.w1) return a.w1 < b.w1;
			return std::lexicographical_compare(scratch.data() + a.begin + 2, scratch.data() + a.begin + a.size,
			                                    scratch.data() + b.begin + 2, scratch.data() + b.begin + b.size);
		});
		for (const auto& entry: entries) {
			const auto dst = canonical.size();
			canonical.resize(dst + entry.size);
			std::memcpy(canonical.data() + dst, scratch.data() + entry.begin, entry.size * sizeof(uint32_t));
		}
	};
	for (const auto& inst: module.instructions) {
		if (inst.section == Section::Header && (inst.result == 0 || ids[inst.result] != 0)) {
			append(canonical, inst);
		} else if (inst.section == Section::Entry) {
			const auto begin = canonical.size();
			const auto interfaces = module.IdOffsets(inst).subspan(1);
			const auto end = interfaces.empty() ? inst.words : interfaces.front();
			canonical.insert(canonical.end(), words.begin() + inst.offset, words.begin() + inst.offset + end);
			canonical[begin + 2] = ids[module.Word(inst, 2)];
			for (auto operand: interfaces) {
				if (auto id = ids[module.Word(inst, operand)]; id != 0) canonical.push_back(id);
			}
			std::ranges::sort(std::span(canonical).subspan(begin + end));
			canonical[begin] = ((canonical.size() - begin) << spv::WordCountShift) | spv::OpEntryPoint;
		}
	}
	append_sorted(Section::Name);
	append_sorted(Section::Annotation);
	for (auto index: declarations) append(canonical, module.instructions[index]);
	for (const auto& inst: module.instructions) {
		if (inst.section == Section::Function && live_functions[inst.function]) append(canonical, inst);
	}
	words = std::move(canonical);
	return true;
}

}
