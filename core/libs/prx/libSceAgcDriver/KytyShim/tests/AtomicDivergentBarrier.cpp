#include "graphics/host_gpu/graphicContext.h"
#include "graphics/shader/recompiler/ShaderRecompiler.h"

#include <spirv-tools/libspirv.hpp>
#include <spirv/unified1/spirv.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

using namespace Libs::Graphics;
namespace Recompiler = Libs::Graphics::ShaderRecompiler;
using BindingKind    = Recompiler::IR::DescriptorBindingKind;

constexpr const char* Name         = "kyty_shim_atomic_divergent_barrier";
constexpr uint32_t    WaveSize     = 64u;
constexpr uint32_t    Threads      = 128u;
constexpr uint32_t    Workgroups   = 64u;
constexpr uint32_t    OutputDwords = 192u;
constexpr uint32_t    ScratchIndex = 64u;
constexpr uint32_t    CopyIndex    = 128u;
constexpr uint32_t    RawBufWord3  = 0x30014000u | 0xfacu;

void Require(bool condition, const std::string& message) {
	if (condition) return;
	std::fprintf(stderr, "%s: FAILED: %s\n", Name, message.c_str());
	std::exit(1);
}

template <class T>
T Checked(vk::ResultValue<T> result, const char* what) {
	Require(result.result == vk::Result::eSuccess,
	        std::string(what) + " failed: " + vk::to_string(result.result));
	return std::move(result.value);
}

void Checked(vk::Result result, const char* what) {
	Require(result == vk::Result::eSuccess, std::string(what) + " failed: " + vk::to_string(result));
}

int NoDevice(const char* why) {
	const char* required = std::getenv("ANYPS5_REQUIRE_VULKAN");
	Require(required == nullptr || std::strcmp(required, "1") != 0,
	        std::string("ANYPS5_REQUIRE_VULKAN=1 and ") + why);
	std::printf("%s_gpu: skipped, %s\n", Name, why);
	return 77;
}

void ValidateSpirv(const std::vector<uint32_t>& words, const std::string& what) {
	spvtools::SpirvTools tools(SPV_ENV_VULKAN_1_3);
	std::string          messages;
	tools.SetMessageConsumer(
	    [&messages](spv_message_level_t, const char*, const spv_position_t&, const char* message) {
		    messages += message;
		    messages += '\n';
	    });
	spvtools::ValidatorOptions validator;
	validator.SetUniformBufferStandardLayout(true);
	validator.SetScalarBlockLayout(true);
	Require(tools.Validate(words.data(), words.size(), validator),
	        what + ": SPIR-V validation failed:\n" + messages);
}

std::array<uint32_t, 4> BufferDescriptor(const void* data, uint32_t bytes) {
	const auto address = reinterpret_cast<uintptr_t>(data);
	return {static_cast<uint32_t>(address), static_cast<uint32_t>((address >> 32u) & 0xffffu), bytes,
	        RawBufWord3};
}

enum class AtomicKind {
	LdsOr,
	LdsSubwordWrite,
	BufferOr,
	LastBlock,
};

uint32_t ThreadsOf(AtomicKind kind) {
	return kind == AtomicKind::LastBlock ? WaveSize : Threads;
}

const char* AtomicKindName(AtomicKind kind) {
	switch (kind) {
		case AtomicKind::LdsOr: return "lds_or";
		case AtomicKind::LdsSubwordWrite: return "lds_subword_write";
		case AtomicKind::BufferOr: return "buffer_or";
		case AtomicKind::LastBlock: return "last_block";
	}
	return "unknown";
}

struct ShaderBuilder {
	std::vector<uint32_t> words;

	void Emit(uint32_t word) { words.push_back(word); }

	void Emit2(uint32_t w0, uint32_t w1) {
		words.push_back(w0);
		words.push_back(w1);
	}

	size_t EmitBranchExecz() {
		const size_t at = words.size();
		words.push_back(0xbf880000u);
		return at;
	}

	void PatchBranch(size_t at) {
		const int32_t delta = static_cast<int32_t>(words.size()) - static_cast<int32_t>(at + 1u);
		words[at]           = 0xbf880000u | (static_cast<uint32_t>(delta) & 0xffffu);
	}

	void SMovB64FromExec(uint32_t sd) { Emit(0xbe80047eu | (sd << 16u)); }
	void SMovB64ToExec(uint32_t ss) { Emit(0xbefe0400u | ss); }
	void SLshlB32(uint32_t sd, uint32_t s0, uint32_t imm) {
		Emit(0x80000000u | (0x1eu << 23u) | (sd << 16u) | ((0x80u + imm) << 8u) | s0);
	}
	void SWaitLgkm() { Emit(0xbf8cc07fu); }
	void SWaitVm() { Emit(0xbf8c3f70u); }
	void SBarrier() { Emit(0xbf8a0000u); }
	void SEndpgm() { Emit(0xbf810000u); }

	void VMovImm(uint32_t vd, uint32_t imm) { Emit(0x7e000200u | (vd << 17u) | (0x80u + imm)); }
	void VMovSgpr(uint32_t vd, uint32_t ss) { Emit(0x7e000200u | (vd << 17u) | ss); }
	void VAddNcImm(uint32_t vd, uint32_t imm, uint32_t vs1) {
		Emit((0x25u << 25u) | (vd << 17u) | (vs1 << 9u) | (0x80u + imm));
	}
	void VMulLo(uint32_t vd, uint32_t vs0, uint32_t vs1) {
		Emit2(0xd5690000u | vd, ((0x100u + vs1) << 9u) | (0x100u + vs0));
	}
	void VCmpxU32(uint32_t op, uint32_t vs0, uint32_t imm) {
		Emit2(0xd400007eu | (op << 16u), ((0x80u + imm) << 9u) | (0x100u + vs0));
	}

	void DsWriteB32(uint32_t addr, uint32_t data) {
		Emit2(0xd8000000u | (0x0du << 18u), (data << 8u) | addr);
	}
	void DsOrB32(uint32_t addr, uint32_t data) {
		Emit2(0xd8000000u | (0x0au << 18u), (data << 8u) | addr);
	}
	void DsWriteB8(uint32_t addr, uint32_t data) {
		Emit2(0xd8000000u | (0x1eu << 18u), (data << 8u) | addr);
	}
	void DsReadB32(uint32_t vdst, uint32_t addr) {
		Emit2(0xd8000000u | (0x36u << 18u), (vdst << 24u) | addr);
	}

	void BufferStoreOffen(uint32_t vdata, uint32_t vaddr) {
		Emit2(0xe0701000u, 0x80000000u | (vdata << 8u) | vaddr);
	}
	void BufferAtomicOrOffset(uint32_t vdata, uint32_t byte_offset) {
		Emit2(0xe0000000u | (0x3au << 18u) | (byte_offset & 0xfffu), 0x80000000u | (vdata << 8u));
	}
};

std::vector<uint32_t> BuildLastBlockCompute() {
	return {0xbe850380u, 0xbe86047eu, 0x7da40080u, 0xbf88000fu, 0x7e020204u, 0x4a040281u, 0x34060282u, 0xe0701000u,
	        0x80000203u, 0xbbfd0000u, 0x7e080281u, 0xe0c84100u, 0x80000400u, 0xbf8c3f70u, 0xe1c40000u, 0x00000000u,
	        0xe1c80000u, 0x00000000u, 0x7e0a0504u, 0xbefe0406u, 0xbf06bf05u, 0xbf840008u, 0x7da800c0u, 0xbf880006u,
	        0x34060082u, 0xe0305000u, 0x80000503u, 0xbf8c3f70u, 0xe0701200u, 0x80000503u, 0xbf810000u};
}

std::vector<uint32_t> BuildSymmetricDivergentCompute(AtomicKind kind) {
	if (kind == AtomicKind::LastBlock) return BuildLastBlockCompute();
	ShaderBuilder b;
	const auto    emit_atomic = [&](uint32_t lds_offset) {
		switch (kind) {
			case AtomicKind::LdsOr:
				b.VMovImm(1u, lds_offset);
				b.VMovImm(2u, 1u);
				b.DsOrB32(1u, 2u);
				break;
			case AtomicKind::LdsSubwordWrite:
				b.VMovImm(1u, lds_offset);
				b.VMovImm(2u, 1u);
				b.DsWriteB8(1u, 2u);
				break;
			case AtomicKind::BufferOr:
				b.VMovImm(2u, 1u);
				b.BufferAtomicOrOffset(2u, ScratchIndex * sizeof(uint32_t));
				break;
			case AtomicKind::LastBlock: break;
		}
	};

	b.SMovB64FromExec(6u);
	b.VCmpxU32(0xd2u, 0u, 0u);
	const size_t skip_init = b.EmitBranchExecz();
	b.VMovImm(1u, 0u);
	b.VMovImm(2u, 1u);
	b.DsWriteB32(1u, 2u);
	b.PatchBranch(skip_init);
	b.SMovB64ToExec(6u);
	b.SWaitLgkm();
	b.SBarrier();

	b.SMovB64FromExec(6u);
	b.VCmpxU32(0xd1u, 0u, 64u);
	const size_t skip_w0 = b.EmitBranchExecz();
	emit_atomic(4u);
	b.SWaitLgkm();
	b.SWaitVm();
	b.VMovImm(1u, 0u);
	b.DsReadB32(3u, 1u);
	b.SWaitLgkm();
	for (uint32_t i = 0; i < 8u; ++i) b.VMulLo(3u, 3u, 3u);
	b.VAddNcImm(3u, 1u, 3u);
	b.VCmpxU32(0xd2u, 0u, 0u);
	const size_t skip_w0_write = b.EmitBranchExecz();
	b.DsWriteB32(1u, 3u);
	b.PatchBranch(skip_w0_write);
	b.PatchBranch(skip_w0);
	b.SMovB64ToExec(6u);
	b.SWaitLgkm();
	b.SBarrier();

	b.SMovB64FromExec(6u);
	b.VCmpxU32(0xd6u, 0u, 64u);
	const size_t skip_w1 = b.EmitBranchExecz();
	b.SMovB64FromExec(8u);
	b.VCmpxU32(0xd2u, 0u, 64u);
	const size_t skip_w1_read = b.EmitBranchExecz();
	b.VMovImm(1u, 0u);
	b.DsReadB32(4u, 1u);
	b.SWaitLgkm();
	b.SLshlB32(5u, 4u, 2u);
	b.VMovSgpr(5u, 5u);
	b.BufferStoreOffen(4u, 5u);
	b.PatchBranch(skip_w1_read);
	b.SMovB64ToExec(8u);
	emit_atomic(8u);
	b.PatchBranch(skip_w1);
	b.SMovB64ToExec(6u);
	b.SEndpgm();
	return b.words;
}

struct CompiledCase {
	std::vector<uint32_t>            spirv;
	Recompiler::CompileResult        result;
	Recompiler::IR::ResourceSnapshot snapshot;
};

CompiledCase CompileComputeCase(AtomicKind kind, uint32_t host_subgroup_size,
                                const std::array<uint32_t, 4>& descriptor, uint64_t hash) {
	const auto code = BuildSymmetricDivergentCompute(kind);

	ShaderComputeInputInfo compute {};
	compute.lds_size_dwords    = 64u;
	compute.threads_num[0]     = ThreadsOf(kind);
	compute.threads_num[1]     = 1u;
	compute.threads_num[2]     = 1u;
	compute.wave_size          = WaveSize;
	compute.host_subgroup_size = host_subgroup_size;
	compute.thread_ids_num     = 1;
	compute.group_id[0]        = true;
	compute.workgroup_register = 4;

	std::array<uint32_t, 16> user_data {};
	std::ranges::copy(descriptor, user_data.begin());

	Recompiler::Spirv::Profile profile = Recompiler::Spirv::DefaultProfile;
	Recompiler::CompileOptions options {};
	options.stage              = ShaderType::Compute;
	options.wave_size          = WaveSize;
	options.user_data_base     = 0u;
	options.user_data          = user_data;
	options.shader_hash        = hash;
	options.profile            = &profile;
	options.input_info.compute = &compute;

	const auto                       source     = Recompiler::PrepareShaderSource(code, options);
	auto                             translated = Recompiler::TranslateProgram(source.decoded, options);
	const auto                       plan       = Recompiler::IR::ExtractResourcePlan(translated.program);
	const Recompiler::IR::SrtRuntime runtime {.user_data = user_data};
	Recompiler::IR::ResourceSnapshot       snapshot;
	Recompiler::IR::ResourceSpecialization specialization;
	Require(Recompiler::IR::MaterializeResources(plan, runtime, snapshot, specialization),
	        std::string(AtomicKindName(kind)) + ": failed to materialize compute resources");
	auto compiled = Recompiler::CompileProgram(std::move(translated), options, specialization, 0u);
	ValidateSpirv(compiled.spirv, AtomicKindName(kind));
	return {compiled.spirv, std::move(compiled), std::move(snapshot)};
}

struct AtomicSpirvStats {
	uint32_t memory_barriers         = 0;
	uint32_t workgroup_atomic_loads  = 0;
	uint32_t workgroup_atomic_or_ord = 0;
	uint32_t workgroup_atomic_or_0   = 0;
	uint32_t workgroup_cas_ord       = 0;
	uint32_t workgroup_atomic_bad    = 0;
	uint32_t buffer_atomic_none      = 0;
	uint32_t buffer_atomic_bad       = 0;
};

AtomicSpirvStats InspectSpirv(const std::vector<uint32_t>& words) {
	std::unordered_map<uint32_t, uint32_t> pointer_storage;
	std::unordered_map<uint32_t, uint32_t> value_type;
	std::unordered_map<uint32_t, uint32_t> u32_constants;
	uint32_t                               u32_type = 0;
	AtomicSpirvStats                       stats {};

	const uint32_t WgAcqRel =
	    spv::MemorySemanticsAcquireReleaseMask | spv::MemorySemanticsWorkgroupMemoryMask;
	const uint32_t WgAcq =
	    spv::MemorySemanticsAcquireMask | spv::MemorySemanticsWorkgroupMemoryMask;

	const auto storage_of = [&](uint32_t ptr_id) -> std::optional<uint32_t> {
		const auto type_it = value_type.find(ptr_id);
		if (type_it == value_type.end()) return std::nullopt;
		const auto storage_it = pointer_storage.find(type_it->second);
		if (storage_it == pointer_storage.end()) return std::nullopt;
		return storage_it->second;
	};

	const auto const_u32 = [&](uint32_t id) -> std::optional<uint32_t> {
		const auto it = u32_constants.find(id);
		if (it == u32_constants.end()) return std::nullopt;
		return it->second;
	};

	std::unordered_set<uint32_t> split_sync;
	for (size_t at = 5, called = 0, index = 0, control_barrier = 0; at < words.size(); index++) {
		const uint32_t count  = words[at] >> 16u;
		const auto     opcode = static_cast<spv::Op>(words[at] & 0xffffu);
		if (count == 0 || at + count > words.size()) break;
		if (opcode == spv::OpMemoryBarrier && called != 0) split_sync.insert(static_cast<uint32_t>(called));
		if (opcode == spv::OpControlBarrier) control_barrier = index + 1u;
		called = opcode == spv::OpFunctionCall && count >= 4 && control_barrier != 0 && index == control_barrier + 3u
		             ? words[at + 3]
		             : 0;
		at += count;
	}
	bool     in_split_sync = false;
	uint32_t called        = 0;
	for (size_t at = 5; at < words.size();) {
		const uint32_t count  = words[at] >> 16u;
		const auto     opcode = static_cast<spv::Op>(words[at] & 0xffffu);
		if (count == 0 || at + count > words.size()) break;
		const auto word = [&](uint32_t index) { return words[at + index]; };
		if (opcode == spv::OpFunction && count == 5) in_split_sync = split_sync.contains(word(2));
		if (in_split_sync) {
			if (opcode == spv::OpFunctionEnd) in_split_sync = false;
			at += count;
			continue;
		}
		if (opcode == spv::OpTypeInt && count == 4 && word(2) == 32u && word(3) == 0u) {
			u32_type = word(1);
		} else if (opcode == spv::OpConstant && count == 4 && word(1) == u32_type) {
			u32_constants[word(2)] = word(3);
		} else if (opcode == spv::OpConstantNull && count == 3 && word(1) == u32_type) {
			u32_constants[word(2)] = 0u;
		} else if (opcode == spv::OpTypePointer && count == 4) {
			pointer_storage[word(1)] = word(2);
		} else if ((opcode == spv::OpVariable || opcode == spv::OpAccessChain ||
		            opcode == spv::OpInBoundsAccessChain) &&
		           count >= 4) {
			value_type[word(2)] = word(1);
		} else if (opcode == spv::OpMemoryBarrier && !split_sync.contains(called)) {
			stats.memory_barriers++;
		} else if (opcode == spv::OpAtomicLoad && count == 6) {
			const auto storage = storage_of(word(3));
			const auto sem     = const_u32(word(5));
			if (storage && *storage == spv::StorageClassWorkgroup) {
				stats.workgroup_atomic_loads++;
			} else if (storage && *storage == spv::StorageClassStorageBuffer && (!sem || *sem != 0u)) {
				stats.buffer_atomic_bad++;
			}
		} else if (opcode == spv::OpAtomicOr && count == 7) {
			const auto storage = storage_of(word(3));
			const auto sem     = const_u32(word(5));
			const auto val     = const_u32(word(6));
			if (storage && *storage == spv::StorageClassWorkgroup) {
				if (sem && *sem == WgAcqRel) {
					stats.workgroup_atomic_or_ord++;
				} else if (sem && *sem == 0u && val && *val == 0u) {
					stats.workgroup_atomic_or_0++;
				} else {
					stats.workgroup_atomic_bad++;
				}
			} else if (storage && *storage == spv::StorageClassStorageBuffer) {
				if (sem && *sem == 0u) stats.buffer_atomic_none++;
				else stats.buffer_atomic_bad++;
			}
		} else if (opcode == spv::OpAtomicCompareExchange && count == 9) {
			const auto storage = storage_of(word(3));
			const auto eq      = const_u32(word(5));
			const auto neq     = const_u32(word(6));
			if (storage && *storage == spv::StorageClassWorkgroup) {
				if (eq && *eq == WgAcqRel && neq && *neq == WgAcq) stats.workgroup_cas_ord++;
				else stats.workgroup_atomic_bad++;
			} else if (storage && *storage == spv::StorageClassStorageBuffer) {
				if (eq && *eq == 0u && neq && *neq == 0u) stats.buffer_atomic_none++;
				else stats.buffer_atomic_bad++;
			}
		}
		called = opcode == spv::OpFunctionCall && count >= 4 ? word(3) : 0;
		at += count;
	}
	return stats;
}

struct FenceOrder {
	uint32_t device_atomics         = 0;
	uint32_t ordered_device_atomics = 0;
	uint32_t release_before         = 0;
	uint32_t acquire_after          = 0;
	uint32_t fenced_atomics         = 0;
};

FenceOrder InspectFences(const std::vector<uint32_t>& words) {
	std::unordered_map<uint32_t, uint32_t> pointer_storage;
	std::unordered_map<uint32_t, uint32_t> value_type;
	std::unordered_map<uint32_t, uint32_t> u32_constants;
	uint32_t                               u32_type = 0;
	struct Fence {
		size_t   at;
		uint32_t scope;
		uint32_t semantics;
	};
	std::vector<Fence>  fences;
	std::vector<size_t> atomics;
	FenceOrder          order {};
	bool                after_atomic = false;
	const auto          constant = [&](uint32_t id) {
		const auto it = u32_constants.find(id);
		return it == u32_constants.end() ? UINT32_MAX : it->second;
	};
	for (size_t at = 5; at < words.size();) {
		const uint32_t count  = words[at] >> 16u;
		const auto     opcode = static_cast<spv::Op>(words[at] & 0xffffu);
		if (count == 0 || at + count > words.size()) break;
		const auto word = [&](uint32_t index) { return words[at + index]; };
		if (opcode == spv::OpTypeInt && count == 4 && word(2) == 32u && word(3) == 0u) {
			u32_type = word(1);
		} else if (opcode == spv::OpConstant && count == 4 && word(1) == u32_type) {
			u32_constants[word(2)] = word(3);
		} else if (opcode == spv::OpTypePointer && count == 4) {
			pointer_storage[word(1)] = word(2);
		} else if ((opcode == spv::OpVariable || opcode == spv::OpAccessChain ||
		            opcode == spv::OpInBoundsAccessChain) &&
		           count >= 4) {
			value_type[word(2)] = word(1);
		} else if (opcode == spv::OpMemoryBarrier && count == 3) {
			fences.push_back({at, constant(word(1)), constant(word(2))});
			order.fenced_atomics += after_atomic ? 1u : 0u;
		} else if (opcode == spv::OpControlBarrier && count == 4) {
			fences.push_back({at, constant(word(2)), constant(word(3))});
		} else if (opcode == spv::OpAtomicIAdd && count == 7) {
			const auto type    = value_type.find(word(3));
			const auto storage = type == value_type.end() ? pointer_storage.end() : pointer_storage.find(type->second);
			if (storage != pointer_storage.end() && storage->second == spv::StorageClassStorageBuffer &&
			    constant(word(4)) == spv::ScopeDevice) {
				order.device_atomics++;
				if (constant(word(5)) == spv::MemorySemanticsMaskNone) atomics.push_back(at);
			}
		}
		after_atomic = opcode == spv::OpAtomicIAdd;
		at += count;
	}
	const auto device_fence = [](const Fence& fence, uint32_t ordering) {
		return fence.scope == spv::ScopeDevice && (fence.semantics & spv::MemorySemanticsUniformMemoryMask) != 0u &&
		       (fence.semantics & (ordering | spv::MemorySemanticsAcquireReleaseMask)) != 0u;
	};
	for (const auto atomic: atomics) {
		const bool release = std::ranges::any_of(fences, [&](const Fence& fence) {
			return fence.at < atomic && device_fence(fence, spv::MemorySemanticsReleaseMask);
		});
		const bool acquire = std::ranges::any_of(fences, [&](const Fence& fence) {
			return fence.at > atomic && device_fence(fence, spv::MemorySemanticsAcquireMask);
		});
		order.release_before += release ? 1u : 0u;
		order.acquire_after += acquire ? 1u : 0u;
		order.ordered_device_atomics += release && acquire ? 1u : 0u;
	}
	return order;
}

uint32_t CountAmdIsaBarriers(std::string_view text) {
	uint32_t count = 0;
	size_t   pos   = 0;
	while (pos < text.size()) {
		const size_t     end  = text.find('\n', pos);
		std::string_view line = end == std::string_view::npos ? text.substr(pos) : text.substr(pos, end - pos);
		pos                   = end == std::string_view::npos ? text.size() : end + 1u;
		if (const size_t slash = line.find("//"); slash != std::string_view::npos) {
			line = line.substr(0, slash);
		}
		if (const size_t semi = line.find(';'); semi != std::string_view::npos) {
			line = line.substr(0, semi);
		}
		const size_t first = line.find_first_not_of(" \t\r");
		if (first == std::string_view::npos) continue;
		line = line.substr(first);
		const size_t           tok_end  = line.find_first_of(" \t\r");
		const std::string_view mnemonic = tok_end == std::string_view::npos ? line : line.substr(0, tok_end);
		if (mnemonic == "s_barrier" || mnemonic == "s_barrier_wait") {
			count++;
		}
	}
	return count;
}

void VerifyCodegen() {
	Require(CountAmdIsaBarriers("\ts_barrier // 00000040: BF8A0000\n"
	                            "\ts_barrier_signal -1\r\n"
	                            "\ts_barrier_wait -1\r\n"
	                            "; s_barrier\n"
	                            "// s_barrier_wait\n"
	                            "s_barrier_label:\n") == 2u,
	        "CountAmdIsaBarriers must count whole-token s_barrier / s_barrier_wait instructions only");
	alignas(256) std::array<uint32_t, OutputDwords> dummy {};
	const auto descriptor = BufferDescriptor(dummy.data(), static_cast<uint32_t>(dummy.size() * sizeof(uint32_t)));
	for (const uint32_t subgroup: {32u, 64u}) {
		const auto lds_or = InspectSpirv(CompileComputeCase(AtomicKind::LdsOr, subgroup, descriptor, 0x7001ull).spirv);
		Require(lds_or.memory_barriers == 0u, "ds_or_b32 emitted OpMemoryBarrier");
		Require(lds_or.workgroup_atomic_loads == 0u, "ds_or_b32 emitted workgroup OpAtomicLoad");
		Require(lds_or.workgroup_atomic_or_ord >= 2u && lds_or.workgroup_atomic_bad == 0u,
		        "ds_or_b32 must use AcquireRelease | WorkgroupMemory directly on OpAtomicOr (ord=" +
		            std::to_string(lds_or.workgroup_atomic_or_ord) + " zero=" +
		            std::to_string(lds_or.workgroup_atomic_or_0) + " bad=" +
		            std::to_string(lds_or.workgroup_atomic_bad) + ")");

		const auto lds_sub =
		    InspectSpirv(CompileComputeCase(AtomicKind::LdsSubwordWrite, subgroup, descriptor, 0x7002ull).spirv);
		Require(lds_sub.memory_barriers == 0u, "ds_write_b8 emitted OpMemoryBarrier");
		Require(lds_sub.workgroup_atomic_loads == 0u, "ds_write_b8 emitted workgroup OpAtomicLoad");
		Require(lds_sub.workgroup_atomic_or_0 >= 2u && lds_sub.workgroup_cas_ord >= 2u &&
		            lds_sub.workgroup_atomic_bad == 0u,
		        "ds_write_b8 must seed with OpAtomicOr(..., 0) and order CAS directly (or0=" +
		            std::to_string(lds_sub.workgroup_atomic_or_0) + " cas=" +
		            std::to_string(lds_sub.workgroup_cas_ord) + " bad=" +
		            std::to_string(lds_sub.workgroup_atomic_bad) + ")");

		const auto buf_or =
		    InspectSpirv(CompileComputeCase(AtomicKind::BufferOr, subgroup, descriptor, 0x7003ull).spirv);
		Require(buf_or.memory_barriers == 0u, "buffer_atomic_or emitted OpMemoryBarrier");
		Require(buf_or.buffer_atomic_none >= 2u && buf_or.buffer_atomic_bad == 0u,
		        "buffer_atomic_or must use MemorySemanticsMaskNone without OpMemoryBarrier (none=" +
		            std::to_string(buf_or.buffer_atomic_none) + " bad=" +
		            std::to_string(buf_or.buffer_atomic_bad) + ")");

		const auto last = InspectFences(CompileComputeCase(AtomicKind::LastBlock, subgroup, descriptor, 0x7004ull).spirv);
		Require(last.device_atomics != 0u && last.ordered_device_atomics == last.device_atomics,
		        "the guest release and acquire around buffer_atomic_add must reach the SPIR-V as device fences "
		        "around a relaxed atomic (atomics=" +
		            std::to_string(last.device_atomics) + " release=" + std::to_string(last.release_before) +
		            " acquire=" + std::to_string(last.acquire_after) + ")");
		Require(last.fenced_atomics == 0u, "buffer_atomic_add must not be followed by a fence of its own (fenced=" +
		                                       std::to_string(last.fenced_atomics) + ")");
	}
}

struct HostBuffer {
	vk::Buffer       buffer;
	vk::DeviceMemory memory;
	void*            mapped = nullptr;
	uint64_t         bytes  = 0;
};

HostBuffer CreateHostBuffer(vk::Device device, const vk::PhysicalDeviceMemoryProperties& memory, uint64_t bytes) {
	HostBuffer           result;
	vk::BufferCreateInfo info;
	result.bytes  = bytes;
	info.size     = bytes;
	info.usage    = vk::BufferUsageFlagBits::eStorageBuffer;
	result.buffer = Checked(device.createBuffer(info), "buffer creation");
	const auto needs = device.getBufferMemoryRequirements(result.buffer);
	const auto flags = vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent;
	for (uint32_t type = 0; type < memory.memoryTypeCount && !result.memory; ++type) {
		if (((needs.memoryTypeBits >> type) & 1u) == 0u ||
		    (memory.memoryTypes[type].propertyFlags & flags) != flags) {
			continue;
		}
		vk::MemoryAllocateInfo alloc;
		alloc.allocationSize  = needs.size;
		alloc.memoryTypeIndex = type;
		result.memory         = Checked(device.allocateMemory(alloc), "buffer memory allocation");
	}
	Require(static_cast<bool>(result.memory), "no host-visible coherent memory type");
	Checked(device.bindBufferMemory(result.buffer, result.memory, 0), "buffer bind");
	result.mapped = Checked(device.mapMemory(result.memory, 0, VK_WHOLE_SIZE), "buffer map");
	std::memset(result.mapped, 0, bytes);
	return result;
}

void DestroyHostBuffer(vk::Device device, HostBuffer& buffer) {
	device.unmapMemory(buffer.memory);
	device.destroyBuffer(buffer.buffer);
	device.freeMemory(buffer.memory);
}

uint32_t CountAmdBarriers(vk::Device device, vk::Pipeline pipeline) {
	auto fn = reinterpret_cast<PFN_vkGetShaderInfoAMD>(
	    VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr(device, "vkGetShaderInfoAMD"));
	if (!fn) return 0u;
	size_t size = 0;
	if (fn(device, pipeline, VK_SHADER_STAGE_COMPUTE_BIT, VK_SHADER_INFO_TYPE_DISASSEMBLY_AMD, &size, nullptr) !=
	        VK_SUCCESS ||
	    size == 0) {
		return 0u;
	}
	std::string text(size, '\0');
	if (fn(device, pipeline, VK_SHADER_STAGE_COMPUTE_BIT, VK_SHADER_INFO_TYPE_DISASSEMBLY_AMD, &size, text.data()) !=
	    VK_SUCCESS) {
		return 0u;
	}
	const size_t nul = text.find('\0');
	return CountAmdIsaBarriers(std::string_view(text.data(), nul == std::string::npos ? size : nul));
}

struct SubgroupChoice {
	uint32_t size     = 0;
	bool     required = false;
};

SubgroupChoice ChooseComputeSubgroup(const vk::PhysicalDeviceSubgroupProperties& subgroup_props,
                                     const vk::PhysicalDeviceVulkan13Features&   features13,
                                     const vk::PhysicalDeviceVulkan13Properties& props13) {
	if (!(subgroup_props.supportedStages & vk::ShaderStageFlagBits::eCompute) ||
	    !(subgroup_props.supportedOperations & vk::SubgroupFeatureFlagBits::eBallot)) {
		return {};
	}
	const uint32_t default_subgroup = subgroup_props.subgroupSize;
	const bool     subgroup_control =
	    features13.subgroupSizeControl == VK_TRUE &&
	    static_cast<bool>(props13.requiredSubgroupSizeStages & vk::ShaderStageFlagBits::eCompute);
	const auto can_require = [&](uint32_t target) {
		return subgroup_control && props13.minSubgroupSize <= target && target <= props13.maxSubgroupSize &&
		       Threads <= static_cast<uint64_t>(props13.maxComputeWorkgroupSubgroups) * target;
	};
	if (can_require(WaveSize)) return {WaveSize, true};
	if (default_subgroup == WaveSize) return {WaveSize, false};
	if (can_require(32u)) return {32u, true};
	if (default_subgroup == 32u) return {32u, false};
	return {};
}

int RunGpu() {
	const vk::detail::DynamicLoader loader;
	if (!loader.success()) return NoDevice("the Vulkan loader is missing");
	auto& dispatch = VULKAN_HPP_DEFAULT_DISPATCHER;
	dispatch.init(loader.getProcAddress<PFN_vkGetInstanceProcAddr>("vkGetInstanceProcAddr"));
	vk::ApplicationInfo application;
	application.apiVersion = VK_API_VERSION_1_3;
	vk::InstanceCreateInfo instance_info;
	instance_info.pApplicationInfo = &application;
	const auto created             = vk::createInstance(instance_info);
	if (created.result != vk::Result::eSuccess) return NoDevice("no Vulkan 1.3 instance");
	const auto instance = created.value;
	dispatch.init(instance);

	vk::PhysicalDevice physical;
	uint32_t           family              = 0;
	SubgroupChoice     subgroup {};
	bool               has_amd_shader_info = false;
	vk::DriverId       driver_id           = {};
	std::string        gpu_name;
	std::string        skipped_subgroup;
	for (const auto candidate: Checked(instance.enumeratePhysicalDevices(), "device enumeration")) {
		const auto props = candidate.getProperties();
		if (props.apiVersion < VK_API_VERSION_1_3) continue;
		if (props.limits.maxComputeWorkGroupInvocations < Threads || props.limits.maxComputeWorkGroupSize[0] < Threads)
			continue;
		const auto families = candidate.getQueueFamilyProperties();
		const auto compute  = std::ranges::find_if(families, [](const auto& queue) {
			return static_cast<bool>(queue.queueFlags & vk::QueueFlagBits::eCompute);
		});
		if (compute == families.end()) continue;

		vk::PhysicalDeviceVulkan13Features cand_features13;
		vk::PhysicalDeviceFeatures2        cand_features;
		cand_features.pNext = &cand_features13;
		candidate.getFeatures2(&cand_features);

		vk::PhysicalDeviceVulkan13Properties cand_props13;
		vk::PhysicalDeviceSubgroupProperties cand_subgroup_props;
		vk::PhysicalDeviceDriverProperties   cand_driver_props;
		vk::PhysicalDeviceProperties2        cand_props2;
		cand_subgroup_props.pNext = &cand_props13;
		cand_driver_props.pNext   = &cand_subgroup_props;
		cand_props2.pNext         = &cand_driver_props;
		candidate.getProperties2(&cand_props2);

		const std::string cand_name = std::string(props.deviceName.data()) + " (" +
		                              cand_driver_props.driverName.data() + ", " +
		                              cand_driver_props.driverInfo.data() + ")";
		const auto choice = ChooseComputeSubgroup(cand_subgroup_props, cand_features13, cand_props13);
		if (choice.size == 0u || choice.size >= Threads) {
			if (skipped_subgroup.empty()) {
				skipped_subgroup = cand_name + " has no 32-lane or 64-lane compute subgroup (size=" +
				                   std::to_string(cand_subgroup_props.subgroupSize) + ", range=" +
				                   std::to_string(cand_props13.minSubgroupSize) + "-" +
				                   std::to_string(cand_props13.maxSubgroupSize) + ")";
			}
			continue;
		}
		const bool hardware = props.deviceType != vk::PhysicalDeviceType::eCpu;
		if (!physical || hardware) {
			const auto extensions =
			    Checked(candidate.enumerateDeviceExtensionProperties(nullptr), "extension enumeration");
			physical            = candidate;
			family              = static_cast<uint32_t>(compute - families.begin());
			subgroup            = choice;
			driver_id           = cand_driver_props.driverID;
			gpu_name            = cand_name;
			has_amd_shader_info = std::ranges::any_of(extensions, [](const auto& ext) {
				return std::string_view(ext.extensionName.data()) == VK_AMD_SHADER_INFO_EXTENSION_NAME;
			});
			if (hardware) break;
		}
	}
	if (!physical) {
		instance.destroy();
		if (!skipped_subgroup.empty()) {
			std::printf("%s_gpu: skipped, %s\n", Name, skipped_subgroup.c_str());
			return 77;
		}
		return NoDevice("no Vulkan 1.3 compute device supporting 128-thread workgroups");
	}

	const uint32_t host_subgroup    = subgroup.size;
	const bool     require_subgroup = subgroup.required;
	const bool     check_amd_isa =
	    has_amd_shader_info && driver_id == vk::DriverId::eAmdProprietary && host_subgroup == WaveSize;

	vk::PhysicalDeviceVulkan13Features features13;
	vk::PhysicalDeviceVulkan12Features features12;
	vk::PhysicalDeviceVulkan11Features features11;
	vk::PhysicalDeviceFeatures2        features;
	features12.pNext = &features13;
	features11.pNext = &features12;
	features.pNext   = &features11;
	physical.getFeatures2(&features);
	features13.robustImageAccess         = VK_FALSE;
	features.features.robustBufferAccess = VK_FALSE;

	std::vector<const char*> enabled_extensions;
	if (check_amd_isa) enabled_extensions.push_back(VK_AMD_SHADER_INFO_EXTENSION_NAME);

	const float               priority = 1.0f;
	vk::DeviceQueueCreateInfo queue_info;
	queue_info.queueFamilyIndex = family;
	queue_info.queueCount       = 1u;
	queue_info.pQueuePriorities = &priority;
	vk::DeviceCreateInfo device_info;
	device_info.pNext                   = &features;
	device_info.queueCreateInfoCount    = 1u;
	device_info.pQueueCreateInfos       = &queue_info;
	device_info.enabledExtensionCount   = static_cast<uint32_t>(enabled_extensions.size());
	device_info.ppEnabledExtensionNames = enabled_extensions.data();
	const auto device                   = Checked(physical.createDevice(device_info), "device creation");
	dispatch.init(device);
	const auto queue  = device.getQueue(family, 0);
	const auto memory = physical.getMemoryProperties();

	vk::CommandPoolCreateInfo pool_info;
	pool_info.queueFamilyIndex = family;
	const auto command_pool    = Checked(device.createCommandPool(pool_info), "command pool");

	alignas(256) std::array<uint32_t, OutputDwords> host_backing {};
	const auto descriptor =
	    BufferDescriptor(host_backing.data(), static_cast<uint32_t>(host_backing.size() * sizeof(uint32_t)));

	const std::array<AtomicKind, 4> cases {
	    AtomicKind::LdsOr,
	    AtomicKind::LdsSubwordWrite,
	    AtomicKind::BufferOr,
	    AtomicKind::LastBlock,
	};
	uint64_t hash = 0x7100ull;
	for (const AtomicKind kind: cases) {
		const std::string label = AtomicKindName(kind);
		auto              compiled = CompileComputeCase(kind, host_subgroup, descriptor, hash++);
		const auto        info     = std::move(compiled.result.program).TakeCompiledInfo();
		const auto&       layout   = info.bindings;
		Require(layout.UsesPushData(), label + ": shader data does not fit push constants");
		const auto buffer_count = layout.descriptor_counts[static_cast<size_t>(BindingKind::Buffers)];
		Require(buffer_count == 1u, label + ": expected 1 storage buffer");

		auto gpu_buffer = CreateHostBuffer(device, memory, host_backing.size() * sizeof(uint32_t));
		std::vector<uint32_t> shader_data(layout.ShaderDataDwords(), 0u);
		for (size_t i = 0; i < info.info.user_data_registers.size(); ++i) {
			const auto reg = info.info.user_data_registers[i] - info.user_data_base;
			if (reg < descriptor.size()) shader_data[i] = descriptor[reg];
		}
		shader_data[layout.MemorySizeDword()] = static_cast<uint32_t>(gpu_buffer.bytes);
		if (layout.dispatch_thread_dword != Recompiler::IR::PushData::NoStart) {
			shader_data[layout.dispatch_thread_dword]      = ThreadsOf(kind) * Workgroups;
			shader_data[layout.dispatch_thread_dword + 1u] = 1u;
			shader_data[layout.dispatch_thread_dword + 2u] = 1u;
		}
		Recompiler::IR::PushData push;
		std::ranges::copy(shader_data, push.dwords.begin() + layout.push_data_start_dword);

		const vk::DescriptorSetLayoutBinding binding {
		    Recompiler::IR::NativeBinding(ShaderType::Compute, BindingKind::Buffers),
		    vk::DescriptorType::eStorageBuffer,
		    1u,
		    vk::ShaderStageFlagBits::eCompute,
		    nullptr,
		};
		vk::DescriptorSetLayoutCreateInfo set_layout_info;
		set_layout_info.bindingCount = 1u;
		set_layout_info.pBindings    = &binding;
		const auto set_layout        = Checked(device.createDescriptorSetLayout(set_layout_info), "set layout");

		const vk::PushConstantRange push_range {vk::ShaderStageFlagBits::eCompute, 0u,
		                                        Recompiler::IR::NativePushConstantSize};
		vk::PipelineLayoutCreateInfo pipeline_layout_info;
		pipeline_layout_info.setLayoutCount         = 1u;
		pipeline_layout_info.pSetLayouts            = &set_layout;
		pipeline_layout_info.pushConstantRangeCount = 1u;
		pipeline_layout_info.pPushConstantRanges    = &push_range;
		const auto pipeline_layout = Checked(device.createPipelineLayout(pipeline_layout_info), "pipeline layout");

		vk::ShaderModuleCreateInfo module_info;
		module_info.codeSize = compiled.spirv.size() * sizeof(uint32_t);
		module_info.pCode    = compiled.spirv.data();
		const auto module    = Checked(device.createShaderModule(module_info), "shader module");

		vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo subgroup_info;
		vk::ComputePipelineCreateInfo                         pipeline_info;
		pipeline_info.stage.stage  = vk::ShaderStageFlagBits::eCompute;
		pipeline_info.stage.module = module;
		pipeline_info.stage.pName  = "main";
		if (require_subgroup) {
			subgroup_info.requiredSubgroupSize = host_subgroup;
			pipeline_info.stage.pNext          = &subgroup_info;
		}
		pipeline_info.layout = pipeline_layout;
		vk::Pipeline pipeline;
		Checked(device.createComputePipelines(nullptr, 1, &pipeline_info, nullptr, &pipeline), "compute pipeline");

		const uint32_t amd_barriers = check_amd_isa ? CountAmdBarriers(device, pipeline) : 0u;

		const vk::DescriptorPoolSize pool_size {vk::DescriptorType::eStorageBuffer, 1u};
		vk::DescriptorPoolCreateInfo desc_pool_info;
		desc_pool_info.maxSets       = 1u;
		desc_pool_info.poolSizeCount = 1u;
		desc_pool_info.pPoolSizes    = &pool_size;
		const auto desc_pool         = Checked(device.createDescriptorPool(desc_pool_info), "descriptor pool");

		vk::DescriptorSetAllocateInfo alloc_info;
		alloc_info.descriptorPool     = desc_pool;
		alloc_info.descriptorSetCount = 1u;
		alloc_info.pSetLayouts        = &set_layout;
		vk::DescriptorSet set;
		Checked(device.allocateDescriptorSets(&alloc_info, &set), "descriptor set");

		const vk::DescriptorBufferInfo buf_info {gpu_buffer.buffer, 0u, VK_WHOLE_SIZE};
		vk::WriteDescriptorSet         write;
		write.dstSet          = set;
		write.dstBinding      = binding.binding;
		write.descriptorCount = 1u;
		write.descriptorType  = vk::DescriptorType::eStorageBuffer;
		write.pBufferInfo     = &buf_info;
		device.updateDescriptorSets(1u, &write, 0u, nullptr);

		vk::CommandBufferAllocateInfo cmd_info;
		cmd_info.commandPool        = command_pool;
		cmd_info.level              = vk::CommandBufferLevel::ePrimary;
		cmd_info.commandBufferCount = 1u;
		vk::CommandBuffer command;
		Checked(device.allocateCommandBuffers(&cmd_info, &command), "command buffer");
		vk::CommandBufferBeginInfo begin;
		begin.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit;
		Checked(command.begin(begin), "command begin");
		command.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
		command.bindDescriptorSets(vk::PipelineBindPoint::eCompute, pipeline_layout, 0u, 1u, &set, 0u, nullptr);
		command.pushConstants(pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(push), &push);
		command.dispatch(Workgroups, 1u, 1u);
		const vk::MemoryBarrier host_barrier {.srcAccessMask = vk::AccessFlagBits::eShaderWrite,
		                                      .dstAccessMask = vk::AccessFlagBits::eHostRead};
		command.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader, vk::PipelineStageFlagBits::eHost, {}, 1u,
		                        &host_barrier, 0u, nullptr, 0u, nullptr);
		Checked(command.end(), "command end");

		vk::SubmitInfo submit;
		submit.commandBufferCount = 1u;
		submit.pCommandBuffers    = &command;
		Checked(queue.submit(1u, &submit, nullptr), "queue submit");
		Checked(queue.waitIdle(), "queue waitIdle");

		const auto* out     = static_cast<const uint32_t*>(gpu_buffer.mapped);
		if (kind == AtomicKind::LastBlock) {
			Require(out[ScratchIndex] == Workgroups, label + ": the counter holds " + std::to_string(out[ScratchIndex]) +
			                                             " after " + std::to_string(Workgroups) + " workgroups");
			uint32_t missing = 0;
			for (uint32_t wg = 0; wg < Workgroups; ++wg) {
				if (out[wg] != wg + 1u || out[CopyIndex + wg] != wg + 1u) missing++;
			}
			Require(missing == 0u, label + ": the last workgroup missed " + std::to_string(missing) + "/" +
			                           std::to_string(Workgroups) + " released words (first copy=" +
			                           std::to_string(out[CopyIndex]) + ")");
		}
		uint32_t    desyncs = 0;
		for (uint32_t wg = 0; wg < Workgroups && kind != AtomicKind::LastBlock; ++wg) {
			if (out[wg] != 2u) desyncs++;
		}
		Require(desyncs == 0u, label + ": workgroup barrier desync in " + std::to_string(desyncs) + "/" +
		                           std::to_string(Workgroups) + " workgroups (first=" + std::to_string(out[0]) +
		                           ", expected=2, amd_s_barrier=" + std::to_string(amd_barriers) + ")");
		if (check_amd_isa && kind != AtomicKind::LastBlock) {
			Require(amd_barriers == 2u, label + ": expected 2 s_barrier instructions in AMD ISA, got " +
			                                std::to_string(amd_barriers));
		}
		if (kind == AtomicKind::BufferOr) {
			Require((out[ScratchIndex] & 1u) != 0u, label + ": buffer_atomic_or did not update scratch dword");
		}

		device.freeCommandBuffers(command_pool, 1u, &command);
		device.destroyDescriptorPool(desc_pool);
		device.destroyPipeline(pipeline);
		device.destroyShaderModule(module);
		device.destroyPipelineLayout(pipeline_layout);
		device.destroyDescriptorSetLayout(set_layout);
		DestroyHostBuffer(device, gpu_buffer);
	}

	device.destroyCommandPool(command_pool);
	device.destroy();
	instance.destroy();
	std::printf("%s_gpu: ok, subgroup=%u amd_shader_info=%s cases=%zu workgroups=%u on %s\n", Name, host_subgroup,
	            check_amd_isa ? "on" : "off", cases.size(), Workgroups, gpu_name.c_str());
	return 0;
}

}

int main(int argc, char** argv) {
	if (argc > 1 && std::strcmp(argv[1], "gpu") == 0) return RunGpu();
	VerifyCodegen();
	std::printf("%s: ok\n", Name);
	return 0;
}
