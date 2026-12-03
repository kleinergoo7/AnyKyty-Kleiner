#include "graphics/host_gpu/renderer/cache/linkedComputeCache.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineManifest.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineStoreFormat.h"
#include "graphics/shader/recompiler/ShaderRecompiler.h"

#include <xxhash.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <vector>

namespace {

using namespace Libs::Graphics;
namespace Decoder = ShaderRecompiler::Decoder;
namespace IR      = ShaderRecompiler::IR;

void Require(bool condition, const char* what) {
	if (condition) return;
	std::fprintf(stderr, "kyty_shim_linked_compute_cache: FAILED %s\n", what);
	std::exit(1);
}

uint64_t ComputeModuleId(const ShaderProgramKey& key, const ManifestModule& record, const ShaderModule& module,
                         std::span<const uint32_t> spirv) {
	IR::Writer identity;
	IR::IoAll(identity, key.stage, key.hash, key.user_data_count, key.static_state,
	          module.info.bindings.push_data_start_dword, module.specialization);
	identity.Raw(record.function_code.data(), record.function_code.size() * sizeof(uint32_t));
	if (module.bvh != ShaderBvh::None) {
		IR::IoAll(identity, module.info, XXH3_64bits(spirv.data(), spirv.size() * sizeof(uint32_t)),
		          XXH3_64bits(nullptr, 0));
		if (module.bvh_paths != 0) IR::IoAll(identity, module.bvh_paths);
	}
	Require(!identity.failure.Failed(), "encode linked module identity");
	return XXH3_64bits(identity.bytes.data(), identity.bytes.size());
}

void CheckDecodedBvh() {
	Decoder::Program plain;
	Decoder::Instruction nop {};
	nop.opcode = Decoder::Opcode::S_NOP;
	plain.instructions.push_back(nop);
	Require(DecodedShaderBvh(plain) == ShaderBvh::None, "plain decoded program has ShaderBvh::None");

	Decoder::Program bvh4 = plain;
	Decoder::Instruction inst4 {};
	inst4.opcode = Decoder::Opcode::IMAGE_BVH_INTERSECT_RAY;
	bvh4.instructions.push_back(inst4);
	Require(DecodedShaderBvh(bvh4) == ShaderBvh::Bvh4, "BVH4 opcode yields ShaderBvh::Bvh4");

	Decoder::Program bvh8 = plain;
	Decoder::Instruction inst8 {};
	inst8.opcode = Decoder::Opcode::IMAGE_BVH8_INTERSECT_RAY;
	bvh8.instructions.push_back(inst8);
	Require(DecodedShaderBvh(bvh8) == ShaderBvh::Bvh8Only, "BVH8 opcode yields ShaderBvh::Bvh8Only");

	bvh8.instructions.push_back(inst4);
	Require(DecodedShaderBvh(bvh8) == ShaderBvh::Bvh4, "BVH4 takes precedence over BVH8Only");
}

void CheckKeysAndRoundTrip() {
	const std::vector<uint8_t> header {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
	const std::vector<uint32_t> caller {0xbf800000u, 0xbf810000u};
	ManifestModule record {};
	record.stage            = ShaderType::Compute;
	record.code_hash        = 0x1122334455667788ull;
	record.user_data_count  = 4u;
	record.push_data_cursor = 4u;
	record.input            = ShaderComputeInputInfo {};
	record.function_code    = {0xbf800000u, 0xbf810000u};

	ShaderProgramKey program {};
	program.stage           = ShaderType::Compute;
	program.hash            = record.code_hash;
	program.user_data_count = record.user_data_count;

	ShaderRecompiler::CompileOptions emu_on {};
	emu_on.stage              = ShaderType::Compute;
	emu_on.native_ray_tracing = true;
	emu_on.rt_emulation       = true;
	emu_on.rt_oracle          = 1u;

	auto emu_off         = emu_on;
	emu_off.rt_emulation = false;

	auto oracle_changed      = emu_on;
	oracle_changed.rt_oracle = 7u;

	auto native_off               = emu_on;
	native_off.native_ray_tracing = false;

	const auto k_plain_on = EncodeLinkedComputeCacheKey(header, record, program, emu_on, caller, false,
	                                                    ShaderBvh::None, 16u, 64u, false);
	const auto k_plain_off = EncodeLinkedComputeCacheKey(header, record, program, emu_off, caller, false,
	                                                     ShaderBvh::None, 16u, 64u, false);
	const auto k_plain_oracle = EncodeLinkedComputeCacheKey(header, record, program, oracle_changed, caller, false,
	                                                        ShaderBvh::None, 16u, 64u, false);
	const auto k_plain_native_off = EncodeLinkedComputeCacheKey(header, record, program, native_off, caller, false,
	                                                            ShaderBvh::None, 16u, 64u, false);
	const auto k_plain_bc = EncodeLinkedComputeCacheKey(header, record, program, emu_on, caller, false,
	                                                    ShaderBvh::None, 16u, 64u, true);
	Require(!k_plain_on.empty(), "non-BVH linked key is non-empty");
	Require(k_plain_on == k_plain_off, "non-BVH linked key ignores rt_emulation");
	Require(k_plain_on == k_plain_oracle, "non-BVH linked key ignores rt_oracle");
	Require(k_plain_on == k_plain_native_off, "non-BVH linked key ignores native_ray_tracing");
	Require(k_plain_on == k_plain_bc, "non-BVH linked key ignores breadcrumbs_per_op");

	const auto k_bvh_on = EncodeLinkedComputeCacheKey(header, record, program, emu_on, caller, false,
	                                                  ShaderBvh::Bvh4, 16u, 64u, false);
	const auto k_bvh_off = EncodeLinkedComputeCacheKey(header, record, program, emu_off, caller, false,
	                                                   ShaderBvh::Bvh4, 16u, 64u, false);
	const auto k_bvh_oracle = EncodeLinkedComputeCacheKey(header, record, program, oracle_changed, caller, false,
	                                                      ShaderBvh::Bvh4, 16u, 64u, false);
	const auto k_bvh_bc = EncodeLinkedComputeCacheKey(header, record, program, emu_on, caller, false,
	                                                  ShaderBvh::Bvh4, 16u, 64u, true);
	const auto k_bvh8_on = EncodeLinkedComputeCacheKey(header, record, program, emu_on, caller, false,
	                                                   ShaderBvh::Bvh8Only, 16u, 64u, false);
	const auto k_bvh8_off = EncodeLinkedComputeCacheKey(header, record, program, emu_off, caller, false,
	                                                    ShaderBvh::Bvh8Only, 16u, 64u, false);
	Require(k_bvh_on != k_plain_on, "BVH4 linked key differs from non-BVH key");
	Require(k_bvh_on != k_bvh_off, "BVH4 linked key reflects rt_emulation");
	Require(k_bvh_on != k_bvh_oracle, "BVH4 linked key reflects rt_oracle");
	Require(k_bvh_on != k_bvh_bc, "BVH4 linked key reflects breadcrumbs_per_op");
	Require(k_bvh8_on != k_bvh8_off, "BVH8Only linked key reflects rt_emulation");

	const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
	const auto temp  = std::filesystem::temp_directory_path() /
	                   ("kyty_linked_compute_cache_test_" + std::to_string(nonce));
	std::filesystem::create_directories(temp);

	const std::vector<uint32_t> spirv {0x07230203u, 0x00010500u, 0u, 1u, 0u};
	IR::ResourcePlan plan {};
	plan.stage       = ShaderType::Compute;
	plan.shader_hash = program.hash;

	ShaderModule plain_module {};
	plain_module.info.stage                          = ShaderType::Compute;
	plain_module.info.shader_hash                    = program.hash;
	plain_module.info.bindings.push_data_start_dword = IR::PushData::StartFor(record.push_data_cursor, 0u);
	plain_module.function_code                       = record.function_code;
	plain_module.bvh                                 = ShaderBvh::None;
	plain_module.rt_mode                             = 0u;
	plain_module.id                                  = ComputeModuleId(program, record, plain_module, spirv);

	const LinkedComputeCacheKey plain_cache {temp / "plain.bin", k_plain_on};
	Require(WriteLinkedComputeCache(plain_cache, plan, plain_module, spirv), "write non-BVH linked cache entry");
	const LinkedComputeCacheKey plain_read_key {temp / "plain.bin", k_plain_off};
	const auto plain_hit = ReadLinkedComputeCache(plain_read_key, record, program, emu_off);
	Require(plain_hit.has_value(), "non-BVH linked cache entry hits across rt_emulation change");
	Require(plain_hit->module.id == plain_module.id && plain_hit->spirv == spirv,
	        "non-BVH linked cache round-trip preserves id and SPIR-V");

	ShaderModule bvh_module = plain_module;
	bvh_module.bvh          = ShaderBvh::Bvh4;
	bvh_module.rt_mode =
	    RayTracingModuleMode(bvh_module.bvh, program.stage, emu_on.native_ray_tracing, emu_on.rt_emulation, emu_on.rt_oracle);
	bvh_module.id = ComputeModuleId(program, record, bvh_module, spirv);
	const LinkedComputeCacheKey bvh_cache {temp / "bvh.bin", k_bvh_on};
	Require(WriteLinkedComputeCache(bvh_cache, plan, bvh_module, spirv), "write BVH4 linked cache entry");
	Require(ReadLinkedComputeCache(bvh_cache, record, program, emu_on).has_value(),
	        "BVH4 linked cache hits with matching rt_emulation");
	Require(!ReadLinkedComputeCache(bvh_cache, record, program, emu_off).has_value(),
	        "BVH4 linked cache rejects mismatched rt_emulation");

	std::error_code ec;
	std::filesystem::remove_all(temp, ec);
}

}

int main() {
	CheckDecodedBvh();
	CheckKeysAndRoundTrip();
	std::printf("kyty_shim_linked_compute_cache: ok\n");
	return 0;
}
