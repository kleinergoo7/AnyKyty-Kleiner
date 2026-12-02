#include "graphics/host_gpu/renderer/pipeline/pipelineManifest.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineShaderOptions.h"
#include "graphics/shader/recompiler/ShaderRecompiler.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "graphics/shader/shaderCompiler.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <map>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace Libs::Graphics;
namespace Recompiler = Libs::Graphics::ShaderRecompiler;
namespace IR         = Recompiler::IR;

constexpr uint32_t ShiftLane  = 0x34020082u;
constexpr uint32_t WaitAll    = 0xbf8c0000u;
constexpr uint32_t EndProgram = 0xbf810000u;

constexpr std::array<uint32_t, 2> LoadRaw {0xe0301000u, 0x80000201u};
constexpr std::array<uint32_t, 2> StoreRaw {0xe0701000u, 0x80010201u};

constexpr uint32_t Format32UInt  = 20;
constexpr uint32_t SwizzleXyzw   = 0xfacu;
constexpr uint64_t SourceAddress = 0x200810000ull;
constexpr uint64_t TargetAddress = 0x200820000ull;
constexpr uint32_t Records       = 128u;
constexpr uint64_t CodeHash      = 0x51u;
constexpr uint32_t BoundsBits    = IR::StructuredBufferBounds | IR::ExactBufferBounds;

int g_failures = 0;

void Check(bool condition, const std::string& what) {
	if (condition) return;
	std::fprintf(stderr, "FAILED: %s\n", what.c_str());
	g_failures++;
}

using Sharp = std::array<uint32_t, 4>;

Sharp MakeSharp(uint64_t address, uint32_t records, uint32_t select, uint32_t stride = 0,
                uint32_t format = Format32UInt) {
	return {static_cast<uint32_t>(address), static_cast<uint32_t>((address >> 32u) & 0xffffu) | (stride << 16u),
	        records, SwizzleXyzw | (format << 12u) | (1u << 24u) | (select << 28u)};
}

struct Plan {
	ShaderComputeInputInfo info {};
	IR::ResourcePlan       plan;
};

Recompiler::CompileOptions ComputeOptions(ShaderComputeInputInfo& info, const std::vector<uint32_t>& user_data) {
	info.wave_size          = 64;
	info.host_subgroup_size = 64;
	info.threads_num[0]     = 64;
	info.threads_num[1]     = 1;
	info.threads_num[2]     = 1;
	info.thread_ids_num     = 1;
	Recompiler::CompileOptions options;
	options.stage              = ShaderType::Compute;
	options.wave_size          = 64;
	options.shader_hash        = CodeHash;
	options.dump_ir            = false;
	options.user_data          = user_data;
	options.input_info.compute = &info;
	return options;
}

Plan Translate(const std::vector<uint32_t>& code) {
	Plan                       result;
	const std::vector<uint32_t> user_data(16, 0u);
	const auto                 options    = ComputeOptions(result.info, user_data);
	const auto                 source     = Recompiler::PrepareShaderSource(code, options);
	auto                       translated = Recompiler::TranslateProgram(source.decoded, options);
	result.plan                           = IR::ExtractResourcePlan(translated.program);
	return result;
}

std::vector<uint32_t> LoadThenStore(const std::array<uint32_t, 2>& load) {
	return {ShiftLane, load[0], load[1], WaitAll, StoreRaw[0], StoreRaw[1], EndProgram};
}

Plan Translate() {
	return Translate(LoadThenStore(LoadRaw));
}

std::vector<uint32_t> Compiled(const std::vector<uint32_t>& code, const IR::ResourceSpecialization& specialization) {
	ShaderComputeInputInfo      info {};
	const std::vector<uint32_t> user_data(16, 0u);
	const auto                  options    = ComputeOptions(info, user_data);
	const auto                  source     = Recompiler::PrepareShaderSource(code, options);
	auto                        translated = Recompiler::TranslateProgram(source.decoded, options);
	return Recompiler::CompileProgram(std::move(translated), options, specialization, 0u).spirv;
}

struct Request {
	bool                       ok = false;
	IR::ResourceSpecialization specialization;
};

Request Dispatch(const IR::ResourcePlan& plan, const Sharp& source, bool runtime_stride, bool fallback = false) {
	const auto               target = MakeSharp(TargetAddress, Records * 4u, 3);
	std::array<uint32_t, 16> user_data {};
	std::copy(source.begin(), source.end(), user_data.begin());
	std::copy(target.begin(), target.end(), user_data.begin() + 4);
	const IR::SrtRuntime runtime {.user_data = user_data, .runtime_stride = runtime_stride};
	IR::ResourceSnapshot snapshot;
	Request              result;
	result.ok = fallback ? IR::MaterializeFallbackResources(plan, runtime, snapshot, result.specialization)
	                     : IR::MaterializeResources(plan, runtime, snapshot, result.specialization);
	return result;
}

uint32_t SourceSlot(const IR::ResourcePlan& plan) {
	for (uint32_t i = 0; i < plan.info.buffers.size(); i++) {
		if (plan.info.buffers[i].read && !plan.info.buffers[i].written) return i;
	}
	return UINT32_MAX;
}

ManifestModule Recipe(const Plan& program, const IR::ResourceSpecialization& specialization) {
	ManifestModule module {.stage = ShaderType::Compute, .code_hash = CodeHash, .specialization = specialization};
	module.input = program.info;
	NormalizeManifestInput(module);
	return module;
}

uint64_t Identity(const ManifestModule& module) {
	return ManifestModuleIdentity(module, {});
}

uint32_t LiveBounds(const Sharp& sharp) {
	ShaderBufferResource descriptor;
	std::copy_n(sharp.begin(), std::size(descriptor.fields), descriptor.fields);
	return IR::RuntimeStrideData(descriptor) & BoundsBits;
}

std::vector<ManifestModule> Reload(const std::vector<ManifestModule>& recipes, std::string* text = nullptr) {
	PipelineManifest written;
	written.modules  = recipes;
	const auto bytes = SaveManifest(written);
	if (text != nullptr) text->assign(bytes.begin(), bytes.end());
	PipelineManifest loaded;
	uint32_t         skipped = 0;
	Check(LoadManifest(bytes, loaded, &skipped) && skipped == 0, "the manifest reads back");
	return loaded.modules;
}

constexpr uint64_t TableAddress = 0x200000000ull;
constexpr uint32_t TableEntries = 6u;

std::array<uint32_t, TableEntries * 8u> g_table {};

bool ReadTable(void*, uint64_t address, std::span<uint32_t> values) {
	for (size_t index = 0; index < values.size(); ++index) {
		const auto at = address + index * 4u;
		values[index] = at >= TableAddress && at + 4u <= TableAddress + g_table.size() * 4u ? g_table[(at - TableAddress) / 4u] : 0u;
	}
	return true;
}

IR::ResourcePlan CandidatePlan(ShaderType stage, uint32_t entries = TableEntries) {
	IR::ResourcePlan plan;
	plan.stage                      = stage;
	plan.resource_tracking_complete = true;
	plan.srt_plan_complete          = true;
	const auto immediate = [](std::span<const uint32_t> words) {
		IR::DescriptorSource source;
		source.dword_count = static_cast<uint32_t>(words.size());
		for (size_t index = 0; index < words.size(); ++index) source.dwords[index] = IR::Value(words[index]);
		return source;
	};
	const std::array<uint32_t, 2> table {static_cast<uint32_t>(TableAddress), static_cast<uint32_t>(TableAddress >> 32u)};
	const std::array<uint32_t, 4> sampler_words {0x80000012u, 0u, 0u, 0u};
	IR::DescriptorSource          chosen;
	chosen.dword_count         = 8u;
	chosen.indirect_descriptor = IR::DescriptorSource::IndirectDescriptor {
	    .table_maximum = entries - 1u,
	    .table_source  = 0u,
	    .table_offset  = 0u,
	    .table_stride  = 32u,
	    .table_scalar  = true,
	};
	plan.descriptor_sources.push_back(immediate(table));
	plan.descriptor_sources.push_back(std::move(chosen));
	plan.descriptor_sources.push_back(immediate(sampler_words));
	IR::ImageResource image;
	image.resource_class = IR::ImageResourceClass::Sampled;
	image.read           = true;
	image.dimension      = Recompiler::Decoder::ImageDimension::Dim2D;
	image.source         = 1u;
	plan.info.images.push_back(image);
	IR::SamplerResource sampler;
	sampler.source = 2u;
	plan.info.samplers.push_back(sampler);
	plan.info.sampled_pairs.push_back({.image = 0u, .sampler = 0u});
	IR::CompileSrtWalker(plan);
	return plan;
}

struct Candidates {
	bool                       ok = false;
	IR::ResourceSnapshot       snapshot;
	IR::ResourceSpecialization specialization;
};

uint32_t TextureAddress(uint32_t entry) {
	return 0x1000u * (entry + 1u);
}

IR::DescriptorValue TextureAt(uint32_t address, bool integer) {
	const auto          format = integer ? Prospero::BufferFormat::k8UInt : Prospero::BufferFormat::k8UNorm;
	IR::DescriptorValue value {.dword_count = 8u};
	value.dwords[0] = address;
	value.dwords[1] = (static_cast<uint32_t>(format) << 20u) | (3u << 30u);
	value.dwords[2] = 15u;
	value.dwords[3] = SwizzleXyzw | (9u << 28u);
	return value;
}

struct TableHeap final: IR::ImageHeapSource {
	std::vector<IR::DescriptorValue> kinds;

	bool Acquire(const IR::ImageHeapRequest&, IR::ImageHeapView& view) override {
		view.slots      = 0x300000000ull;
		view.slot_count = TableEntries;
		view.kinds      = kinds;
		return !kinds.empty();
	}
};

void FillTable(const std::array<uint32_t, TableEntries>& textures, const std::array<bool, TableEntries>& integer) {
	for (uint32_t entry = 0; entry < TableEntries; ++entry) {
		const auto value = TextureAt(textures[entry], integer[entry]);
		std::copy(value.dwords.begin(), value.dwords.end(), g_table.begin() + size_t {entry} * 8u);
	}
}

Candidates Choose(const IR::ResourcePlan& plan, const std::array<bool, TableEntries>& integer, TableHeap* heap = nullptr) {
	std::array<uint32_t, TableEntries> textures {};
	for (uint32_t entry = 0; entry < TableEntries; ++entry) textures[entry] = TextureAddress(entry);
	FillTable(textures, integer);
	const IR::SrtRuntime runtime {.read_specialization_memory = ReadTable, .image_heap = heap};
	Candidates           result;
	result.ok = IR::MaterializeResources(plan, runtime, result.snapshot, result.specialization);
	return result;
}

bool Follows(const Candidates& chosen, const std::array<bool, TableEntries>& integer) {
	const auto& images  = chosen.specialization.images;
	const auto& flat    = chosen.snapshot.flattened_srt;
	const auto  mapping = images[0].indirect_mapping_offset;
	if (mapping >= flat.size() || flat[mapping] < (TableEntries - 1u) * 8u + 1u || mapping + 1u + flat[mapping] > flat.size()) return false;
	for (uint32_t entry = 0; entry < TableEntries; ++entry) {
		const auto ordinal = flat[mapping + 1u + entry * 8u];
		if (ordinal == 0u || ordinal >= images.size() || ordinal >= chosen.snapshot.images.size()) return false;
		const bool is_integer = images[ordinal].numeric_class == Prospero::TextureNumericClass::Uint;
		if (chosen.snapshot.images[ordinal].dwords[0] != TextureAddress(entry) || is_integer != integer[entry]) return false;
	}
	return true;
}

bool OnHeap(const IR::ResourcePlan& plan, const IR::ResourceSpecialization& specialization) {
	const auto roots = plan.info.images.size();
	size_t     views = roots;
	for (const auto& image: plan.info.images) views += IR::GenericHeapKinds(image).size();
	if (specialization.images.size() != views) return false;
	for (size_t index = 0; index < specialization.images.size(); ++index) {
		const auto& image = specialization.images[index];
		if (!image.heap || image.table_capacity != 0u || image.indirect_search_iterations != 0u ||
		    image.table != IR::ImageResource::NoImageTable || image.indirect_root >= roots ||
		    (index < roots && image.indirect_root != index) || !IR::ComputeHeapImage(plan, image.indirect_root))
			return false;
	}
	return true;
}

bool HeapWords(const Candidates& dispatch, uint32_t root, uint32_t count, uint64_t slots) {
	const auto& images = dispatch.specialization.images;
	const auto& flat   = dispatch.snapshot.flattened_srt;
	if (root >= images.size()) return false;
	const auto mapping = images[root].indirect_mapping_offset;
	return mapping + 3u <= flat.size() && flat[mapping] == count && flat[mapping + 1u] == static_cast<uint32_t>(slots) &&
	       flat[mapping + 2u] == static_cast<uint32_t>(slots >> 32u);
}

IR::ResourcePlan StoragePlan(const IR::DescriptorValue& texture, bool atomic, ShaderType stage = ShaderType::Compute) {
	IR::ResourcePlan plan;
	plan.stage                      = stage;
	plan.resource_tracking_complete = true;
	plan.srt_plan_complete          = true;
	auto& source                    = plan.descriptor_sources.emplace_back();
	source.dword_count              = 8u;
	for (uint32_t i = 0; i < 8u; ++i) source.dwords[i] = IR::Value(texture.dwords[i]);
	IR::ImageResource image;
	image.resource_class = IR::ImageResourceClass::Storage;
	image.written        = true;
	image.atomic         = atomic;
	image.dimension      = Recompiler::Decoder::ImageDimension::Dim2D;
	image.source         = 0u;
	plan.info.images.push_back(image);
	IR::CompileSrtWalker(plan);
	return plan;
}

IR::DescriptorValue StorageTexture(Prospero::BufferFormat format, uint32_t swizzle = SwizzleXyzw) {
	auto value      = TextureAt(TextureAddress(0), false);
	value.dwords[1] = (static_cast<uint32_t>(format) << 20u) | (3u << 30u);
	value.dwords[3] = (value.dwords[3] & ~0xfffu) | swizzle;
	return value;
}

void RecordedViewWithoutHeapArm() {
	IR::ResourcePlan plan;
	plan.stage                      = ShaderType::Compute;
	plan.resource_tracking_complete = true;
	plan.srt_plan_complete          = true;
	auto volume                     = TextureAt(TextureAddress(0), false);
	volume.dwords[3]                = SwizzleXyzw | (10u << 28u);
	const std::array textures {volume, TextureAt(TextureAddress(1), false)};
	for (uint32_t index = 0; index < textures.size(); ++index) {
		auto& source       = plan.descriptor_sources.emplace_back();
		source.dword_count = 8u;
		for (uint32_t word = 0; word < 8u; ++word) source.dwords[word] = IR::Value(textures[index].dwords[word]);
		IR::ImageResource image;
		image.resource_class = IR::ImageResourceClass::Sampled;
		image.read           = true;
		image.dimension      = Recompiler::Decoder::ImageDimension::Dim2D;
		image.source         = index;
		plan.info.images.push_back(image);
	}
	IR::CompileSrtWalker(plan);
	Check(IR::ComputeHeapImage(plan, 0u) && IR::ComputeHeapImage(plan, 1u), "both direct sampled images may take the heap");
	IR::ResourceSnapshot       snapshot;
	IR::ResourceSpecialization key;
	Check(IR::MaterializeResources(plan, {.runtime_compute_buffer_addresses = true}, snapshot, key) && key.images.size() > 2u,
	      "the dispatch with an image of another dimension materializes");
	if (key.images.size() <= 2u) return;
	const auto words = static_cast<uint32_t>(plan.srt_reads.size());
	Check(!key.images[0].heap && key.images[1].heap && key.images[1].indirect_mapping_offset == words,
	      "the image without a host view keeps its fields and the heap words go to the next image");
	Check(IR::ComputeDataImages(plan, key) == std::vector<uint8_t> {0u, 1u},
	      "the recorded view without a heap arm keeps its root in the key");
	auto normalized = key;
	IR::NormalizeComputeRecipe(plan, normalized);
	Check(normalized == key, "the normalization leaves the run-time key unchanged");
	auto natural = key;
	natural.images.resize(2u);
	natural.images[1] = {.numeric_class = Prospero::TextureNumericClass::Float,
	                     .dimension     = Recompiler::Decoder::ImageDimension::Dim2D};
	IR::NormalizeComputeRecipe(plan, natural);
	Check(natural == key, "a recipe recorded before the heap normalizes to the run-time key");
	auto viewable = natural;
	viewable.images[0] = natural.images[1];
	IR::NormalizeComputeRecipe(plan, viewable);
	Check(viewable.images[0].heap && viewable.images[0].indirect_mapping_offset == words &&
	          viewable.images[1].indirect_mapping_offset == words + 3u,
	      "two heap roots take consecutive heap words");
}

void StorageImagesByData() {
	constexpr uint32_t Bgra = 6u | (5u << 3u) | (4u << 6u) | (7u << 9u);
	struct Case {
		const char*            name;
		Prospero::BufferFormat format;
		uint32_t               swizzle;
		uint32_t               arm;
	};
	const std::array cases {Case {"unorm", Prospero::BufferFormat::k8_8_8_8UNorm, SwizzleXyzw, 0u},
	                        Case {"uint", Prospero::BufferFormat::k32UInt, SwizzleXyzw, 1u},
	                        Case {"swizzled", Prospero::BufferFormat::k8_8_8_8UNorm, Bgra, 0u}};
	std::vector<Candidates> results;
	for (const auto& test: cases) {
		const auto texture = StorageTexture(test.format, test.swizzle);
		const auto plan    = StoragePlan(texture, false);
		Check(IR::ComputeBankImage(plan, 0u), std::string("storage ") + test.name + ": the image is bound in a bank");
		auto& result = results.emplace_back();
		result.ok = IR::MaterializeResources(plan, {}, result.snapshot, result.specialization);
		const auto& images = result.specialization.images;
		const auto& banks  = result.snapshot.graphics_image_banks;
		Check(result.ok && images.size() == 2u && banks.size() == 1u && result.snapshot.images.size() == 2u,
		      std::string("storage ") + test.name + ": two typed arms and one bank word");
		if (!result.ok || images.size() != 2u || banks.size() != 1u || result.snapshot.images.size() != 2u) continue;
		Check(images[0].numeric_class == Prospero::TextureNumericClass::Float &&
		          images[1].numeric_class == Prospero::TextureNumericClass::Uint && images[0].indirect_root == 0u &&
		          images[1].indirect_root == 0u && images[0].indirect_mapping_offset == IR::RuntimeImageBank,
		      std::string("storage ") + test.name + ": the arms are Float and Uint");
		Check((banks[0] >> IR::ImageBankSwizzleShift) == test.swizzle && (banks[0] & IR::ImageBankArmMask) == test.arm,
		      std::string("storage ") + test.name + ": the bank word carries the arm and the swizzle");
		for (uint32_t arm = 0; arm < 2u; ++arm) {
			const bool bound = result.snapshot.images[arm].dwords[0] != 0u;
			Check(bound == (arm == test.arm), std::string("storage ") + test.name + ": only the chosen arm is bound");
		}
	}
	for (const auto& result: results)
		Check(result.ok && result.specialization == results.front().specialization,
		      "storage images of every format and swizzle share one variant");
	const auto scaled_plan = StoragePlan(StorageTexture(Prospero::BufferFormat::k8UScaled), false);
	Candidates scaled;
	scaled.ok = IR::MaterializeResources(scaled_plan, {}, scaled.snapshot, scaled.specialization);
	Check(scaled.ok && scaled.specialization.images.size() == 1u &&
	          scaled.specialization.images[0].conversion_format == Prospero::BufferFormat::k8UScaled &&
	          scaled.snapshot.images[0].dwords[0] != 0u,
	      "a storage format without a host view keeps its conversion in the variant and stays bound");
	constexpr uint32_t      MovedX = (4u << 3u) | (1u << 9u);
	std::vector<Candidates> atomics;
	for (const auto& [format, swizzle]: {std::pair {Prospero::BufferFormat::k32UInt, SwizzleXyzw},
	                                     std::pair {Prospero::BufferFormat::k32SInt, MovedX}}) {
		const auto plan = StoragePlan(StorageTexture(format, swizzle), true);
		Check(IR::ComputeBankImage(plan, 0u), "an atomic storage image is bound in a bank");
		auto& result = atomics.emplace_back();
		result.ok    = IR::MaterializeResources(plan, {}, result.snapshot, result.specialization);
		const auto& images = result.specialization.images;
		Check(result.ok && images.size() == 1u && images[0].numeric_class == Prospero::TextureNumericClass::Uint &&
		          images[0].indirect_root == 0u && images[0].indirect_mapping_offset == IR::RuntimeImageBank &&
		          result.snapshot.images.size() == 1u && result.snapshot.images[0].dwords[0] != 0u &&
		          result.snapshot.graphics_image_banks.size() == 1u &&
		          (result.snapshot.graphics_image_banks[0] & IR::ImageBankArmMask) == 0u,
		      "an R32 integer atomic image is bound through its only Uint arm");
	}
	Check(atomics.size() == 2u && atomics[0].ok && atomics[1].ok && atomics[0].specialization == atomics[1].specialization,
	      "R32 Uint and Sint atomic images of any swizzle share one variant");
	const auto other_plan = StoragePlan(StorageTexture(Prospero::BufferFormat::k32Float), true);
	Candidates other;
	other.ok = IR::MaterializeResources(other_plan, {}, other.snapshot, other.specialization);
	Check(other.ok && other.specialization.images.size() == 1u &&
	          other.specialization.images[0].indirect_mapping_offset != IR::RuntimeImageBank &&
	          other.snapshot.images[0].dwords[0] != 0u,
	      "an atomic image of another format takes the exact path and stays bound");
}

void StorageArrayBankCovers2D() {
	using Dim = Recompiler::Decoder::ImageDimension;
	const auto make_texture = [](Prospero::BufferFormat format, Prospero::ImageType type) {
		auto value      = StorageTexture(format);
		value.dwords[3] = (value.dwords[3] & 0x0fffffffu) | (static_cast<uint32_t>(type) << 28u);
		return value;
	};
	const auto make_plan = [](const IR::DescriptorValue& texture, ShaderType stage) {
		auto plan = StoragePlan(texture, false, stage);
		plan.info.images[0].dimension = Dim::Dim2DArray;
		return plan;
	};
	struct Case {
		Prospero::BufferFormat format;
		Prospero::ImageType    type;
		uint32_t               arm;
	};
	const std::array cases {
	    Case {Prospero::BufferFormat::k8_8_8_8UNorm, Prospero::ImageType::kColor2DArray, 0u},
	    Case {Prospero::BufferFormat::k32UInt, Prospero::ImageType::kColor2DArray, 1u},
	    Case {Prospero::BufferFormat::k8_8_8_8UNorm, Prospero::ImageType::kColor2D, 2u},
	    Case {Prospero::BufferFormat::k32UInt, Prospero::ImageType::kColor2D, 3u},
	};
	std::vector<Candidates> results;
	for (const auto& test: cases) {
		const auto plan = make_plan(make_texture(test.format, test.type), ShaderType::Compute);
		auto&      out  = results.emplace_back();
		out.ok          = IR::MaterializeResources(plan, {}, out.snapshot, out.specialization);
		const auto& images = out.specialization.images;
		const auto& banks  = out.snapshot.graphics_image_banks;
		Check(out.ok && images.size() == 4u && banks.size() == 1u && out.snapshot.images.size() == 4u,
		      "2DArray compute storage bank: four typed arms and one bank word");
		if (!out.ok || images.size() != 4u || banks.size() != 1u || out.snapshot.images.size() != 4u) continue;
		Check(images[0].dimension == Dim::Dim2DArray && images[1].dimension == Dim::Dim2DArray &&
		          images[2].dimension == Dim::Dim2D && images[3].dimension == Dim::Dim2D &&
		          (banks[0] & IR::ImageBankArmMask) == test.arm,
		      "2DArray compute storage bank: picks the matching dimension and numeric arm");
		for (uint32_t arm = 0; arm < 4u; ++arm) {
			Check((out.snapshot.images[arm].dwords[0] != 0u) == (arm == test.arm),
			      "2DArray compute storage bank: only the chosen arm is bound");
		}
	}
	for (const auto& result: results) {
		Check(result.ok && result.specialization == results.front().specialization,
		      "2DArray and 2D storage images share one compute variant");
	}
	const auto                 plan = make_plan(make_texture(Prospero::BufferFormat::k32UInt, Prospero::ImageType::kColor2D),
	                                            ShaderType::Compute);
	IR::ResourceSpecialization recorded;
	recorded.images.push_back({.numeric_class = Prospero::TextureNumericClass::Uint, .dimension = Dim::Dim2D});
	IR::NormalizeComputeRecipe(plan, recorded);
	Check(!results.empty() && recorded == results.front().specialization,
	      "a recorded 2D storage view normalizes to the four-arm 2DArray compute bank");

	const auto                 gfx = make_plan(make_texture(Prospero::BufferFormat::k32UInt, Prospero::ImageType::kColor2DArray),
	                                           ShaderType::Pixel);
	IR::ResourceSpecialization gfx_shape;
	Check(IR::GenericGraphicsShape(gfx, gfx_shape) && gfx_shape.images.size() == 2u,
	      "graphics 2DArray storage bank keeps two arms");
}

void ComputeHeapPrecedesSelection() {
	IR::ConfigureRecompiler();
	using Dim = Recompiler::Decoder::ImageDimension;
	IR::ResourcePlan plan;
	plan.stage                      = ShaderType::Compute;
	plan.resource_tracking_complete = true;
	plan.srt_plan_complete          = true;
	auto& table_src                 = plan.descriptor_sources.emplace_back();
	table_src.dword_count           = 2u;
	auto& direct_a                  = plan.descriptor_sources.emplace_back();
	direct_a.dword_count            = 8u;
	auto& indirect_b                = plan.descriptor_sources.emplace_back();
	indirect_b.dword_count          = 8u;
	indirect_b.indirect_descriptor  = IR::DescriptorSource::IndirectDescriptor {.table_source = 0u, .table_stride = 32u};
	auto& direct_c                  = plan.descriptor_sources.emplace_back();
	direct_c.dword_count            = 8u;
	for (uint32_t i = 0; i < 3u; ++i) {
		IR::ImageResource image;
		image.resource_class = IR::ImageResourceClass::Sampled;
		image.read           = true;
		image.dimension      = Dim::Dim2D;
		image.source         = 1u + i;
		plan.info.images.push_back(image);
	}
	IR::ResourceSpecialization prepared;
	prepared.images.resize(3u, {.numeric_class = Prospero::TextureNumericClass::Float, .dimension = Dim::Dim2D});
	IR::NormalizeComputeRecipe(plan, prepared);
	IR::AddComputeSelectionForms(plan, prepared);
	Check(prepared.images[0].heap && prepared.images[0].indirect_mapping_offset == 0u &&
	          prepared.images[2].heap && prepared.images[2].indirect_mapping_offset == 3u &&
	          !prepared.images[1].heap && prepared.images[1].indirect_mapping_offset == 6u,
	      "prepared selection form places every heap root before the searched list");

	auto reordered                               = prepared;
	reordered.images[1].indirect_mapping_offset  = 3u;
	reordered.images[2].indirect_mapping_offset  = 3u + 1u + 2u * 256u;
	for (size_t i = 3u; i < reordered.images.size(); ++i) {
		if (reordered.images[i].indirect_root == 2u) {
			reordered.images[i].indirect_mapping_offset = reordered.images[2].indirect_mapping_offset;
		}
	}
	auto normalized = reordered;
	IR::NormalizeComputeRecipe(plan, normalized);
	Check(normalized == prepared,
	      "normalizing a reordered recipe shifts the searched list past the later heap root without collision");

	IR::ResourceSnapshot snapshot;
	snapshot.flattened_srt.resize(6u + 1u + 2u * 256u, 0u);
	IR::ResourceSpecialization widened;
	const bool                 ok = IR::WidenSpecialization(plan, snapshot, reordered, {}, widened);
	Check(ok && widened.images[0].indirect_mapping_offset == 0u && widened.images[2].indirect_mapping_offset == 3u &&
	          widened.images[1].indirect_mapping_offset == 6u,
	      "widening keeps heap roots before searched lists regardless of root index");
}

void UintSelectionVariantSynthesized() {
	IR::ConfigureRecompiler();
	using Dim = Recompiler::Decoder::ImageDimension;
	const auto make_plan = [](bool unfiltered) {
		IR::ResourcePlan plan;
		plan.stage                      = ShaderType::Compute;
		plan.resource_tracking_complete = true;
		plan.srt_plan_complete          = true;
		plan.descriptor_sources.emplace_back().dword_count = 4u;
		auto& src               = plan.descriptor_sources.emplace_back();
		src.dword_count         = 8u;
		src.indirect_descriptor = IR::DescriptorSource::IndirectDescriptor {
		    .pointer_table = IR::DescriptorSource::IndirectDescriptor::PointerTable {
		        .offset = 0u, .buffer = true, .element_stride = 32u, .element_offset = 0u},
		    .table_source = 0u,
		    .table_offset = 0u,
		    .table_stride = 8u,
		    .table_scalar = true,
		};
		IR::ImageResource image;
		image.resource_class         = unfiltered ? IR::ImageResourceClass::Storage : IR::ImageResourceClass::Sampled;
		image.written                = unfiltered;
		image.read                   = !unfiltered;
		image.unfiltered_access_only = unfiltered;
		image.sample_access_only     = !unfiltered;
		image.dimension              = Dim::Dim2D;
		image.source                 = 1u;
		plan.info.images.push_back(image);
		return plan;
	};
	ShaderComputeInputInfo input {};
	input.wave_size      = 64;
	input.threads_num[0] = 8;
	input.threads_num[1] = 8;
	input.threads_num[2] = 1;
	IR::Program program;
	const auto  unfiltered_plan = make_plan(true);
	const auto  unfiltered      = SynthesizeComputeVariants(input, program, unfiltered_plan, {});
	const bool  has_uint_selection = std::ranges::any_of(unfiltered, [](const ComputeRecipeVariant& variant) {
		const auto& images = variant.specialization.images;
		return images.size() == 16u && images[0].indirect_root == 0u && images[0].indirect_search_iterations != 0u &&
		       images[0].numeric_class == Prospero::TextureNumericClass::Uint &&
		       images[1].numeric_class == Prospero::TextureNumericClass::Uint;
	});
	Check(unfiltered.size() == 3u && has_uint_selection,
	      "unfiltered compute selection synthesizes both Float and Uint selection variants");
	const auto filtered_plan = make_plan(false);
	const auto filtered      = SynthesizeComputeVariants(input, program, filtered_plan, {});
	Check(filtered.size() == 2u, "filtered sampled compute selection synthesizes only the Float selection variant");
}

void RuntimeBufferWritesKeepResourcePlan() {
	IR::Program program;
	program.stage                      = ShaderType::Compute;
	program.resource_tracking_complete = true;
	program.srt_plan_complete          = true;
	program.has_address_writes         = true;
	program.descriptor_sources.emplace_back().dword_count = 4u;
	auto& indirect               = program.descriptor_sources.emplace_back();
	indirect.dword_count         = 8u;
	indirect.indirect_descriptor = IR::DescriptorSource::IndirectDescriptor {
	    .pointer_table = IR::DescriptorSource::IndirectDescriptor::PointerTable {
	        .offset = 0u, .buffer = true, .element_stride = 32u, .element_offset = 0u},
	    .table_source = 0u,
	    .table_offset = 0u,
	    .table_stride = 8u,
	    .table_scalar = true,
	};
	IR::ImageResource image;
	image.resource_class = IR::ImageResourceClass::Sampled;
	image.read           = true;
	image.dimension      = Recompiler::Decoder::ImageDimension::Dim2D;
	image.source         = 1u;
	program.info.images.push_back(image);

	const auto raw = IR::ExtractResourcePlan(program);
	Check(!raw.resource_tracking_complete, "raw address writes invalidate plans with non-scalar indirect images");

	program.runtime_buffer_address_writes_only = true;
	const auto rb                              = IR::ExtractResourcePlan(program);
	Check(rb.resource_tracking_complete,
	      "runtime buffer address writes keep resource tracking complete for non-scalar indirect images");
}

void RuntimeBufferAddressWritesTrackedByInstruction() {
	const auto translate = [](std::span<const uint32_t> words, bool runtime_buffers, uint64_t hash) {
		ShaderComputeInputInfo input {};
		input.wave_size          = 64;
		input.host_subgroup_size = 64;
		input.threads_num[0]     = 64;
		input.threads_num[1]     = 1;
		input.threads_num[2]     = 1;
		input.thread_ids_num     = 1;
		input.workgroup_register = 4;
		const std::vector<uint32_t> user_data(4u, 0u);
		const std::vector<uint32_t> code(words.begin(), words.end());
		Recompiler::CompileOptions  options;
		options.stage                      = ShaderType::Compute;
		options.wave_size                  = input.wave_size;
		options.shader_hash                = hash;
		options.dump_ir                    = false;
		options.user_data                  = user_data;
		options.input_info.compute         = &input;
		options.runtime_buffer_descriptors = runtime_buffers;
		const auto source                  = Recompiler::PrepareShaderSource(code, options);
		return Recompiler::TranslateProgram(source.decoded, options);
	};

	constexpr std::array<uint32_t, 9> RbOnly {
	    0x36040083u, 0x7e080502u, 0x8f048404u, 0xf4080200u, 0x08000000u,
	    0xbf8cc07fu, 0xe0701000u, 0x80020000u, 0xbf810000u,
	};
	constexpr std::array<uint32_t, 11> RbPlusTyped {
	    0x36040083u, 0x7e080502u, 0x8f048404u, 0xf4080200u, 0x08000000u, 0xbf8cc07fu,
	    0xe0701000u, 0x80020000u, 0xe8a41000u, 0x80020000u, 0xbf810000u,
	};
	constexpr std::array<uint32_t, 11> RbPlusSoffset {
	    0x36040083u, 0x7e080502u, 0x8f048404u, 0xf4080200u, 0x08000000u, 0xbf8cc07fu,
	    0xe0701000u, 0x80020000u, 0xe0701000u, 0x02020000u, 0xbf810000u,
	};
	constexpr std::array<uint32_t, 11> RbPlusGlobal {
	    0x36040083u, 0x7e080502u, 0x8f048404u, 0xf4080200u, 0x08000000u, 0xbf8cc07fu,
	    0xe0701000u, 0x80020000u, 0xdc708000u, 0x00020000u, 0xbf810000u,
	};
	constexpr std::array<uint32_t, 9> NonRbStride32 {
	    0x36040083u, 0x7e080502u, 0x8f048504u, 0xf4080200u, 0x08000000u,
	    0xbf8cc07fu, 0xe0701000u, 0x80020000u, 0xbf810000u,
	};

	const auto bound = translate(RbOnly, false, 0x9b01u);
	Check(!bound.program.has_address_writes && !bound.program.runtime_buffer_address_writes_only &&
	          !bound.program.info.buffers.empty(),
	      "without runtime buffer mode the table store binds as an indirect buffer without address writes");

	const auto rb_only = translate(RbOnly, true, 0x9b02u);
	Check(rb_only.program.has_address_writes && rb_only.program.runtime_buffer_address_writes_only &&
	          rb_only.program.info.buffers.empty(),
	      "runtime buffer mode with only a lowered store sets runtime_buffer_address_writes_only");

	const auto rb_typed = translate(RbPlusTyped, true, 0x9b03u);
	Check(rb_typed.program.has_address_writes && !rb_typed.program.runtime_buffer_address_writes_only,
	      "runtime buffer mode with a typed buffer store clears runtime_buffer_address_writes_only");

	const auto rb_soffset = translate(RbPlusSoffset, true, 0x9b04u);
	Check(rb_soffset.program.has_address_writes && !rb_soffset.program.runtime_buffer_address_writes_only,
	      "runtime buffer mode with a nonzero soffset buffer store clears runtime_buffer_address_writes_only");

	const auto rb_global = translate(RbPlusGlobal, true, 0x9b05u);
	Check(rb_global.program.has_address_writes && !rb_global.program.runtime_buffer_address_writes_only,
	      "runtime buffer mode with a direct global store clears runtime_buffer_address_writes_only");

	const auto non_rb_write = translate(NonRbStride32, false, 0x9b06u);
	Check(non_rb_write.program.has_address_writes && !non_rb_write.program.runtime_buffer_address_writes_only,
	      "non-runtime-buffer untracked buffer store clears runtime_buffer_address_writes_only");
}

void GraphicsAtomicsByData() {
	std::vector<Candidates> results;
	for (const auto& [format, arm]: {std::pair {Prospero::BufferFormat::k32UInt, 0u}, std::pair {Prospero::BufferFormat::k8UInt, 1u}}) {
		const auto                 plan = StoragePlan(StorageTexture(format), true, ShaderType::Pixel);
		IR::ResourceSpecialization shape;
		const bool                 shaped = IR::GenericGraphicsShape(plan, shape) && shape.images.size() == 2u;
		Check(shaped && shape.images[0].conversion_format == Prospero::BufferFormat::kInvalid &&
		          shape.images[1].conversion_format == Prospero::BufferFormat::k8UInt &&
		          shape.images[1].numeric_class == Prospero::TextureNumericClass::Uint && shape.images[1].indirect_root == 0u &&
		          shape.images[1].indirect_mapping_offset == IR::RuntimeImageBank,
		      "graphics atomic: the generic form has an R32 arm and an 8-bit arm chosen by the bank word");
		if (!shaped) return;
		auto& result = results.emplace_back();
		result.ok    = IR::MaterializeGenericGraphics(plan, {}, result.snapshot, result.specialization, shape);
		const auto& banks = result.snapshot.graphics_image_banks;
		const auto  name  = std::string("graphics atomic of format ") + std::to_string(static_cast<uint32_t>(format));
		Check(result.ok && result.snapshot.images.size() == 2u && !banks.empty() && (banks[0] & IR::ImageBankArmMask) == arm,
		      name + ": the generic module binds it and the bank word names arm " + std::to_string(arm));
		if (!result.ok || result.snapshot.images.size() != 2u) continue;
		for (uint32_t view = 0; view < 2u; ++view)
			Check((result.snapshot.images[view].dwords[0] != 0u) == (view == arm), name + ": only the chosen arm is bound");
	}
	Check(results.size() == 2u && results[0].ok && results[1].ok && results[0].specialization == results[1].specialization,
	      "graphics atomic: R32 and 8-bit atomic images share one generic variant");
	const auto                 other = StoragePlan(StorageTexture(Prospero::BufferFormat::k16UInt), true, ShaderType::Pixel);
	IR::ResourceSpecialization shape;
	Candidates                 refused;
	Check(IR::GenericGraphicsShape(other, shape) &&
	          !IR::MaterializeGenericGraphics(other, {}, refused.snapshot, refused.specialization, shape),
	      "graphics atomic: a 16-bit atomic image has no arm and takes the exact path");
}

IR::ResourcePlan GatherLodPlan(uint32_t last_level, ShaderType stage) {
	IR::ResourcePlan plan;
	plan.stage                      = stage;
	plan.resource_tracking_complete = true;
	plan.srt_plan_complete          = true;
	auto texture                    = TextureAt(TextureAddress(0), false);
	texture.dwords[3] |= last_level << 16u;
	auto& source       = plan.descriptor_sources.emplace_back();
	source.dword_count = 8u;
	for (uint32_t word = 0; word < 8u; ++word) source.dwords[word] = IR::Value(texture.dwords[word]);
	IR::ImageResource image;
	image.resource_class = IR::ImageResourceClass::Sampled;
	image.read           = true;
	image.mip_mode       = IR::ImageMipMode::Dynamic;
	image.dimension      = Recompiler::Decoder::ImageDimension::Dim2D;
	image.source         = 0u;
	plan.info.images.push_back(image);
	IR::CompileSrtWalker(plan);
	return plan;
}

void MipCountsByData() {
	std::vector<IR::ResourceSpecialization> keys;
	for (const uint32_t last: {0u, 2u, 9u}) {
		const auto                 plan = GatherLodPlan(last, ShaderType::Compute);
		IR::ResourceSnapshot       snapshot;
		IR::ResourceSpecialization key;
		const bool ok = IR::MaterializeResources(plan, {.runtime_compute_buffer_addresses = true}, snapshot, key) &&
		                !key.images.empty();
		Check(ok && key.images[0].mip_count == IR::ImageBankMipViews,
		      "compute gather at an explicit LOD over " + std::to_string(last + 1u) +
		          " levels: the key holds the bound of mip views, not the level count");
		if (!ok) return;
		auto normalized = key;
		IR::NormalizeComputeRecipe(plan, normalized);
		Check(normalized == key, "the normalization leaves the run-time mip bound unchanged");
		auto recorded = key;
		recorded.images[0].mip_count = last + 1u;
		IR::NormalizeComputeRecipe(plan, recorded);
		Check(recorded == key, "a recipe recorded with the level count normalizes to the run-time key");
		keys.push_back(std::move(key));
	}
	Check(keys.size() == 3u && keys[0] == keys[1] && keys[1] == keys[2],
	      "compute gathers over 1, 3 and 10 levels share one key");
	const auto                 pixel = GatherLodPlan(2u, ShaderType::Pixel);
	IR::ResourceSnapshot       snapshot;
	IR::ResourceSpecialization key;
	Check(IR::MaterializeResources(pixel, {}, snapshot, key) && !key.images.empty() && key.images[0].mip_count == 3u,
	      "a pixel gather at an explicit LOD keeps the level count of its exact variant");
}

void CandidateOrder(const Plan& program) {
	IR::SetComputeIndirectFloors(1u, 1u);
	const auto plan = CandidatePlan(ShaderType::Compute);
	const std::array<bool, TableEntries> first_order {false, true, false, false, true, false};
	const std::array<bool, TableEntries> second_order {true, false, false, true, false, false};
	const std::array<bool, TableEntries> integer_last {false, false, true, false, false, true};
	const auto first  = Choose(plan, first_order);
	const auto second = Choose(plan, second_order);
	const auto last   = Choose(plan, integer_last);
	Check(first.ok && second.ok && last.ok, "the three tables of candidates materialize");
	if (!first.ok || !second.ok || !last.ok) return;
	Check(OnHeap(plan, first.specialization), "a compute table reads the image heap through one root and its three typed kinds");
	Check(first.specialization == second.specialization && first.specialization == last.specialization,
	      "the textures of the table do not change the variant");

	TableHeap heap;
	heap.kinds = {TextureAt(TextureAddress(0), false), TextureAt(TextureAddress(1), true)};
	const auto on_heap = Choose(plan, first_order, &heap);
	Check(on_heap.ok && on_heap.specialization == first.specialization, "a live image heap keeps the variant");
	if (on_heap.ok && !on_heap.specialization.images.empty()) {
		Check(HeapWords(on_heap, 0u, TableEntries, 0x300000000ull), "the shader data points at the heap slots of the table");
		const IR::SrtRuntime runtime {.read_specialization_memory = ReadTable, .image_heap = &heap};
		Candidates fallback;
		fallback.ok = IR::MaterializeFallbackResources(plan, runtime, fallback.snapshot, fallback.specialization);
		Check(fallback.ok && fallback.specialization.images == first.specialization.images && HeapWords(fallback, 0u, TableEntries, 0x300000000ull),
		      "the fallback materialization reads the same heap form");
	}
	const std::array<uint32_t, TableEntries> few {TextureAddress(0), TextureAddress(0), TextureAddress(1),
	                                             TextureAddress(1), TextureAddress(0), TextureAddress(1)};
	FillTable(few, {});
	const IR::SrtRuntime no_heap {.read_specialization_memory = ReadTable};
	Candidates narrow;
	narrow.ok = IR::MaterializeResources(plan, no_heap, narrow.snapshot, narrow.specialization);
	Check(narrow.ok && narrow.specialization == first.specialization, "a table with fewer textures keeps the variant");
	const auto loaded = Reload({Recipe(program, first.specialization)});
	Check(loaded.size() == 1u && loaded.front().specialization == first.specialization &&
	          Identity(loaded.front()) == Identity(Recipe(program, second.specialization)),
	      "one recipe serves every table of the program");

	const auto pixel_plan   = CandidatePlan(ShaderType::Pixel);
	const auto pixel_first  = Choose(pixel_plan, first_order);
	const auto pixel_second = Choose(pixel_plan, second_order);
	const auto pixel_last   = Choose(pixel_plan, integer_last);
	Check(pixel_first.ok && pixel_second.ok && pixel_last.ok, "the graphics image candidates materialize");
	if (!pixel_first.ok || !pixel_second.ok || !pixel_last.ok) return;
	Check(pixel_first.specialization == pixel_second.specialization &&
	          pixel_first.specialization == pixel_last.specialization,
	      "candidate order and padding do not change the graphics variant");
	Check(Follows(pixel_first, first_order) && Follows(pixel_second, second_order) && Follows(pixel_last, integer_last),
	      "graphics candidate remapping preserves the selected texture and its numeric type");

	ManifestModule pixel_recipe {.stage = ShaderType::Pixel, .code_hash = CodeHash,
	                             .input = ShaderPixelInputInfo {}, .specialization = pixel_first.specialization};
	NormalizeManifestInput(pixel_recipe);
	auto pixel_legacy = pixel_recipe;
	if (pixel_legacy.specialization.images.size() < 3u) return;
	std::ranges::reverse(pixel_legacy.specialization.images | std::views::drop(1));
	Check(pixel_legacy.specialization != pixel_recipe.specialization, "the legacy graphics recipe orders candidates differently");
	const auto pixel_loaded = Reload({pixel_recipe, pixel_legacy});
	Check(pixel_loaded.size() == 2u, "both graphics recipes load");
	for (const auto& module: pixel_loaded) {
		Check(module.specialization == pixel_first.specialization && Identity(module) == Identity(pixel_recipe),
		      "graphics recipes with different candidate orders load as the same live variant");
	}
}

void MixedComputeTables(const Plan& program) {
	auto plan = CandidatePlan(ShaderType::Compute);
	auto& table = plan.descriptor_sources.emplace_back();
	table.dword_count = 4;
	const auto sharp = MakeSharp(TableAddress, sizeof(g_table), 3);
	for (uint32_t i = 0; i < 4; ++i) table.dwords[i] = IR::Value(sharp[i]);
	auto& array = plan.descriptor_sources.emplace_back();
	array.dword_count = 8;
	array.indirect_descriptor = IR::DescriptorSource::IndirectDescriptor {
	    .table_source = 3u, .table_mask = 0xffu, .table_array = true};
	auto image = plan.info.images.front();
	image.source = 4;
	plan.info.images.push_back(image);
	auto& source = plan.descriptor_sources.emplace_back();
	source.dword_count = 4;
	for (uint32_t i = 0; i < 4; ++i) {
		auto& word = plan.value_storage.emplace_back(IR::ValueOpcode::GetUserData);
		word.SetArg(0, IR::Value(static_cast<IR::ScalarReg>(i)));
		source.dwords[i] = IR::Value(&word);
	}
	auto& buffer = plan.info.buffers.emplace_back();
	buffer.source = 5;
	buffer.read = true;
	buffer.formatted = true;
	plan.buffer_vector_access = {1};
	plan.memory_info.push_back({.kind = IR::ResourceKind::Buffer, .formatted = true});
	IR::CompileSrtWalker(plan);

	std::array<uint32_t, TableEntries> addresses {};
	for (uint32_t i = 0; i < TableEntries; ++i) addresses[i] = TextureAddress(i);
	FillTable(addresses, {});
	auto user = MakeSharp(SourceAddress, Records, 0, 4);
	const IR::SrtRuntime runtime {.user_data = user, .read_specialization_memory = ReadTable};
	Candidates prepared;
	prepared.ok = IR::MaterializeFallbackResources(plan, runtime, prepared.snapshot, prepared.specialization);
	Check(prepared.ok && OnHeap(plan, prepared.specialization), "a dense root and an image table both read the image heap");
	if (!prepared.ok) return;
	Check((prepared.specialization.buffers[0].packed_stride & IR::RuntimeBufferFormat) != 0u &&
	          IR::HasRuntimeStride(prepared.specialization.buffers[0].packed_stride),
	      "the combined fallback takes the buffer format and stride from the dispatch");
	const auto loaded = Reload({Recipe(program, prepared.specialization)});
	Check(loaded.size() == 1 && loaded.front().specialization == prepared.specialization, "the heap form reads back");
	std::fill(g_table.begin() + 16, g_table.end(), 0u);
	for (const auto records: {0u, Records}) {
		user = MakeSharp(SourceAddress, records, 3, 16, static_cast<uint32_t>(Prospero::BufferFormat::k8_8_8_8UNorm));
		Candidates live;
		live.ok = IR::MaterializeResources(plan, runtime, live.snapshot, live.specialization);
		Check(live.ok && live.specialization.images == prepared.specialization.images,
		      "fewer textures and a live formatted buffer keep the image part of the variant");
	}
}

IR::ResourcePlan TwoTablePlan() {
	IR::ResourcePlan plan;
	plan.stage                      = ShaderType::Compute;
	plan.resource_tracking_complete = true;
	plan.srt_plan_complete          = true;
	auto& sampler_words             = plan.descriptor_sources.emplace_back();
	sampler_words.dword_count       = 4;
	sampler_words.dwords[0]         = IR::Value(0x80000012u);
	for (uint32_t i = 1; i < 4; ++i) sampler_words.dwords[i] = IR::Value(0u);
	IR::SamplerResource sampler;
	sampler.source = 0;
	plan.info.samplers.push_back(sampler);
	for (uint32_t t = 0; t < 2; ++t) {
		const auto table_source = static_cast<uint32_t>(plan.descriptor_sources.size());
		auto&      table        = plan.descriptor_sources.emplace_back();
		table.dword_count       = 4;
		for (uint32_t i = 0; i < 4; ++i) {
			auto& word = plan.value_storage.emplace_back(IR::ValueOpcode::GetUserData);
			word.SetArg(0, IR::Value(static_cast<IR::ScalarReg>(t * 4u + i)));
			table.dwords[i] = IR::Value(&word);
		}
		auto& array               = plan.descriptor_sources.emplace_back();
		array.dword_count         = 8;
		array.indirect_descriptor = IR::DescriptorSource::IndirectDescriptor {
		    .table_source = table_source, .table_mask = 0x1fffffu, .table_array = true};
		IR::ImageResource image;
		image.resource_class = IR::ImageResourceClass::Sampled;
		image.read           = true;
		image.dimension      = Recompiler::Decoder::ImageDimension::Dim2D;
		image.source         = table_source + 1u;
		plan.info.sampled_pairs.push_back({.image = static_cast<uint32_t>(plan.info.images.size()), .sampler = 0u});
		plan.info.images.push_back(image);
	}
	IR::CompileSrtWalker(plan);
	return plan;
}

struct SlotHeap final: IR::ImageHeapSource {
	uint32_t accepted = 0;
	bool     fixed    = true;

	bool Acquire(const IR::ImageHeapRequest& request, IR::ImageHeapView& view) override {
		fixed = fixed && !request.table && request.step == 32u && request.fixed_kinds.size() == 3u;
		view.slots      = 0x300000000ull + 0x1000ull * accepted++;
		view.slot_count = static_cast<uint32_t>(request.size / 4u);
		return true;
	}
};

void TablePositionsAtRunTime() {
	const auto plan = TwoTablePlan();
	std::array<uint32_t, TableEntries> addresses {};
	for (uint32_t i = 0; i < TableEntries; ++i) addresses[i] = TextureAddress(i);
	FillTable(addresses, {});
	const auto dispatch = [&](uint32_t first_entries, IR::ImageHeapSource* heap) {
		std::array<uint32_t, 8> user {};
		const auto first  = MakeSharp(TableAddress, first_entries * 32u, 3);
		const auto second = MakeSharp(TableAddress, 2u * 32u, 3);
		std::copy(first.begin(), first.end(), user.begin());
		std::copy(second.begin(), second.end(), user.begin() + 4);
		const IR::SrtRuntime runtime {.user_data = user, .read_specialization_memory = ReadTable, .image_heap = heap};
		Candidates result;
		result.ok = IR::MaterializeResources(plan, runtime, result.snapshot, result.specialization);
		return result;
	};
	constexpr uint32_t LongTable = 5000u;
	const auto wide   = dispatch(LongTable, nullptr);
	const auto narrow = dispatch(3u, nullptr);
	Check(wide.ok && narrow.ok && OnHeap(plan, wide.specialization) && wide.specialization == narrow.specialization,
	      "two image tables of other lengths read the image heap with one variant");
	SlotHeap heap;
	const auto live = dispatch(LongTable, &heap);
	Check(live.ok && live.specialization == wide.specialization && heap.accepted == 2u && heap.fixed,
	      "each table is translated once into the heap with the three fixed kinds");
	Check(HeapWords(live, 0u, LongTable * 8u, 0x300000000ull) && HeapWords(live, 1u, 16u, 0x300001000ull),
	      "the shader data points at the heap slots of each table");
}

void ComputeSelectionForm() {
	IR::ConfigureRecompiler();
	IR::ResourcePlan plan;
	plan.stage                      = ShaderType::Compute;
	plan.resource_tracking_complete = true;
	plan.srt_plan_complete          = true;
	plan.descriptor_sources.emplace_back().dword_count = 2u;
	auto& selected                                     = plan.descriptor_sources.emplace_back();
	selected.dword_count                               = 8u;
	selected.indirect_descriptor = IR::DescriptorSource::IndirectDescriptor {.table_source = 0u, .table_stride = 32u};
	IR::ImageResource image;
	image.resource_class = IR::ImageResourceClass::Sampled;
	image.read           = true;
	image.dimension      = Recompiler::Decoder::ImageDimension::Dim2D;
	image.source         = 1u;
	plan.info.images.push_back(image);
	IR::ResourceSpecialization shape;
	shape.images.push_back({.numeric_class = Prospero::TextureNumericClass::Float,
	                        .dimension     = Recompiler::Decoder::ImageDimension::Dim2D});
	IR::AddComputeSelectionForms(plan, shape);
	const auto children = [](const IR::ResourceSpecialization& key) {
		return std::ranges::count_if(key.images, [](const auto& view) { return view.indirect_root == 0u; }) - 1;
	};
	Check(shape.images.size() == 16u && shape.images[0].indirect_root == 0u &&
	          shape.images[0].indirect_search_iterations == std::bit_width(256u) &&
	          shape.images[0].indirect_mapping_offset == plan.srt_reads.size() && children(shape) == 15,
	      "compute selection form: an image chosen in a memory table gets the fixed form of 256 keys and 16 views");
	auto recorded = shape;
	recorded.images.resize(8u);
	IR::PadComputeSelections(plan, recorded);
	Check(recorded == shape, "compute selection form: a key of 8 views from the former floor pads to the fixed form");
	auto wide = shape;
	wide.images.insert(wide.images.end(), 16u, wide.images.back());
	const auto before = wide;
	IR::PadComputeSelections(plan, wide);
	Check(wide == before, "compute selection form: a selection of more than 16 views keeps its own key");

	const IR::ResourceSpecialization::Image plain {.numeric_class = Prospero::TextureNumericClass::Float,
	                                               .dimension     = Recompiler::Decoder::ImageDimension::Dim2D};
	IR::ResourceSpecialization called;
	called.images.push_back(plain);
	IR::AddComputeSelectionForms(plan, called, 6u);
	Check(called.images.size() == 16u && called.images[0].indirect_mapping_offset == plan.srt_reads.size() + 6u,
	      "compute selection form: the mapping words follow the call words");

	auto& listed = plan;
	listed.descriptor_sources.emplace_back().dword_count = 4u;
	listed.descriptor_sources.back().indirect_descriptor =
	    IR::DescriptorSource::IndirectDescriptor {.table_source = 0u, .table_stride = 16u};
	listed.info.buffers.push_back({});
	listed.info.buffers.back().source = 2u;
	IR::ResourceSpecialization buffered;
	buffered.images.push_back(plain);
	buffered.buffers.resize(1u);
	buffered.buffers[0].indirect_root              = 0u;
	buffered.buffers[0].indirect_mapping_offset    = static_cast<uint32_t>(listed.srt_reads.size());
	buffered.buffers[0].indirect_search_iterations = std::bit_width(256u);
	buffered.buffers.insert(buffered.buffers.end(), 15u, IR::ResourceSpecialization::Buffer {.indirect_root = 0u});
	IR::AddComputeSelectionForms(listed, buffered);
	Check(buffered.images[0].indirect_mapping_offset == listed.srt_reads.size() + 1u + 2u * 256u,
	      "compute selection form: the mapping words of an image follow those of a buffer list");
	auto dense = buffered;
	dense.images.assign(1u, plain);
	dense.buffers[0].indirect_search_iterations = 0u;
	const auto dense_before                     = dense;
	IR::AddComputeSelectionForms(listed, dense);
	Check(dense == dense_before, "compute selection form: no fixed form after a list whose length depends on the data");
}

void ComputeSelectionMatchesRunTime() {
	IR::ConfigureRecompiler();
	static constexpr uint64_t RecordBase = 0x200b00000ull;
	static constexpr uint64_t RecordPtr  = 0x200b01000ull;
	static constexpr uint64_t ElemBase   = 0x200b10000ull;
	static constexpr uint32_t Elements   = 3u;
	IR::ResourcePlan plan;
	plan.stage                      = ShaderType::Compute;
	plan.resource_tracking_complete = true;
	plan.srt_plan_complete          = true;
	const auto immediate = [](std::span<const uint32_t> words) {
		IR::DescriptorSource source;
		source.dword_count = static_cast<uint32_t>(words.size());
		for (size_t index = 0; index < words.size(); ++index) source.dwords[index] = IR::Value(words[index]);
		return source;
	};
	plan.descriptor_sources.push_back(immediate(MakeSharp(RecordBase, 1u, 3u, 8u)));
	for (uint32_t root = 0; root < 2u; ++root) {
		IR::DescriptorSource chosen;
		chosen.dword_count         = 8u;
		chosen.indirect_descriptor = IR::DescriptorSource::IndirectDescriptor {
		    .pointer_table = IR::DescriptorSource::IndirectDescriptor::PointerTable {
		        .offset = 0u, .buffer = true, .element_stride = 32u, .element_offset = 0u},
		    .table_source = 0u,
		    .table_offset = 0u,
		    .table_stride = 8u,
		    .table_scalar = true,
		};
		plan.descriptor_sources.push_back(std::move(chosen));
		IR::ImageResource image;
		image.resource_class = IR::ImageResourceClass::Sampled;
		image.read           = true;
		image.dimension      = Recompiler::Decoder::ImageDimension::Dim2D;
		image.source         = 1u + root;
		plan.info.images.push_back(image);
	}
	IR::CompileSrtWalker(plan);
	const auto read = [](void*, uint64_t address, std::span<uint32_t> values) {
		const auto elements = MakeSharp(ElemBase, Elements, 3u, 32u);
		for (size_t i = 0; i < values.size(); ++i) {
			const auto at = address + i * 4u;
			if (at == RecordBase) {
				values[i] = static_cast<uint32_t>(RecordPtr);
			} else if (at == RecordBase + 4u) {
				values[i] = static_cast<uint32_t>(RecordPtr >> 32u);
			} else if (at >= RecordPtr && at < RecordPtr + 16u) {
				values[i] = elements[(at - RecordPtr) / 4u];
			} else if (at >= ElemBase && at < ElemBase + size_t {Elements} * 32u) {
				const auto element = static_cast<uint32_t>((at - ElemBase) / 32u);
				values[i]          = TextureAt(TextureAddress(element), false).dwords[((at - ElemBase) / 4u) % 8u];
			} else {
				values[i] = 0u;
			}
		}
		return true;
	};
	IR::ResourceSnapshot       snapshot;
	IR::ResourceSpecialization live;
	const bool                 ok = IR::MaterializeResources(plan, {.read_specialization_memory = read}, snapshot, live);
	IR::NormalizeComputeRecipe(plan, live);
	IR::ResourceSpecialization prepared;
	prepared.images.resize(2u, {.numeric_class = Prospero::TextureNumericClass::Float,
	                            .dimension     = Recompiler::Decoder::ImageDimension::Dim2D});
	IR::NormalizeComputeRecipe(plan, prepared);
	IR::AddComputeSelectionForms(plan, prepared);
	const auto layout = [](const IR::ResourceSpecialization& key) {
		std::vector<std::array<uint32_t, 3>> views;
		for (const auto& view: key.images)
			views.push_back({view.indirect_root, view.indirect_mapping_offset, view.indirect_search_iterations});
		return views;
	};
	Check(ok && live.images.size() == 32u && layout(prepared) == layout(live),
	      "compute selection form: two record-table images get the offsets, keys and views the run time gives them");
	Check(ok && prepared.images == live.images, "compute selection form: the prepared key is the run-time key");
}

std::map<uint64_t, uint32_t> g_words;

bool ReadWords(void*, uint64_t address, std::span<uint32_t> values) {
	for (size_t index = 0; index < values.size(); ++index) {
		const auto found = g_words.find(address + index * 4u);
		values[index]    = found != g_words.end() ? found->second : 0u;
	}
	return true;
}

void Poke(uint64_t address, std::span<const uint32_t> words) {
	for (size_t index = 0; index < words.size(); ++index) g_words[address + index * 4u] = words[index];
}

void PokeRecords(uint64_t records, uint64_t pointer, uint64_t elements, uint32_t count, uint32_t stride) {
	const std::array<uint32_t, 2> address {static_cast<uint32_t>(pointer), static_cast<uint32_t>(pointer >> 32u)};
	Poke(records, address);
	Poke(pointer, MakeSharp(elements, count, 3u, stride));
}

IR::DescriptorSource Immediate(std::span<const uint32_t> words) {
	IR::DescriptorSource source;
	source.dword_count = static_cast<uint32_t>(words.size());
	for (size_t index = 0; index < words.size(); ++index) source.dwords[index] = IR::Value(words[index]);
	return source;
}

IR::DescriptorSource RecordList(uint32_t records, uint32_t dword_count, uint32_t element_stride) {
	IR::DescriptorSource                     source;
	IR::DescriptorSource::IndirectDescriptor table;
	table.pointer_table = IR::DescriptorSource::IndirectDescriptor::PointerTable {
	    .offset = 0u, .buffer = true, .element_stride = element_stride, .element_offset = 0u};
	table.table_source         = records;
	table.table_offset         = 0u;
	table.table_stride         = 8u;
	table.table_scalar         = true;
	source.dword_count         = dword_count;
	source.indirect_descriptor = table;
	return source;
}

IR::DescriptorSource DenseList(uint32_t table, uint32_t dword_count, uint32_t entries) {
	IR::DescriptorSource                     source;
	IR::DescriptorSource::IndirectDescriptor dense;
	dense.table_maximum        = entries - 1u;
	dense.table_source         = table;
	dense.table_offset         = 0u;
	dense.table_stride         = dword_count * 4u;
	dense.table_scalar         = true;
	source.dword_count         = dword_count;
	source.indirect_descriptor = dense;
	return source;
}

IR::ResourcePlan ComputePlan() {
	IR::ResourcePlan plan;
	plan.stage                      = ShaderType::Compute;
	plan.resource_tracking_complete = true;
	plan.srt_plan_complete          = true;
	return plan;
}

constexpr uint64_t ListRecords  = 0x200d00000ull;
constexpr uint64_t ListPointer  = 0x200d01000ull;
constexpr uint64_t ListElements = 0x200d10000ull;
constexpr uint64_t ListTable    = 0x200d20000ull;
constexpr uint64_t ImageRecords = 0x200d40000ull;
constexpr uint64_t ImagePointer = 0x200d41000ull;
constexpr uint64_t ImageTable   = 0x200d50000ull;

std::array<uint32_t, 4> BufferElement(uint32_t index) {
	return MakeSharp(0x200e00000ull + uint64_t {index} * 0x1000u, 64u, 3u, 1u);
}

std::array<uint32_t, 4> SamplerElement(uint32_t index) {
	return {0x80000012u, 0u, 0u, index + 1u};
}

void PaddingMatchesRunTime() {
	enum class Kind { Buffer, Sampler };
	const auto run = [](Kind kind, bool dense, uint32_t elements, uint32_t floor) {
		g_words.clear();
		const auto base = dense ? ListTable : ListElements;
		for (uint32_t index = 0; index < elements; ++index)
			Poke(base + index * 16u, kind == Kind::Buffer ? BufferElement(index) : SamplerElement(index));
		if (!dense) PokeRecords(ListRecords, ListPointer, ListElements, elements, 16u);
		auto plan = ComputePlan();
		if (dense) {
			const std::array<uint32_t, 2> table {static_cast<uint32_t>(ListTable), static_cast<uint32_t>(ListTable >> 32u)};
			plan.descriptor_sources.push_back(Immediate(table));
			plan.descriptor_sources.push_back(DenseList(0u, 4u, elements));
		} else {
			plan.descriptor_sources.push_back(Immediate(MakeSharp(ListRecords, 1u, 3u, 8u)));
			plan.descriptor_sources.push_back(RecordList(0u, 4u, 16u));
		}
		if (kind == Kind::Buffer) {
			auto& buffer  = plan.info.buffers.emplace_back();
			buffer.source = 1u;
			buffer.read   = true;
		} else {
			plan.info.samplers.emplace_back().source = 1u;
		}
		IR::CompileSrtWalker(plan);
		IR::SetComputeIndirectFloors(256u, floor);
		IR::SrtRuntime runtime;
		runtime.read_specialization_memory = ReadWords;
		Candidates result;
		result.ok = IR::MaterializeResources(plan, runtime, result.snapshot, result.specialization);
		return std::pair<IR::ResourcePlan, Candidates> {std::move(plan), std::move(result)};
	};
	const auto children = [](Kind kind, const IR::ResourceSpecialization& key) {
		const auto views = kind == Kind::Buffer ? key.buffers.size() : key.samplers.size();
		return views == 0u ? size_t {0} : views - 1u;
	};
	for (const auto kind: {Kind::Buffer, Kind::Sampler}) {
		for (const bool dense: {false, true}) {
			const auto name = std::string(kind == Kind::Buffer ? "buffer" : "sampler") +
			                  (dense ? " list read through a bounded table" : " list read through a record table");
			auto       eight   = run(kind, dense, 3u, 8u);
			const auto sixteen = run(kind, dense, 3u, 16u);
			IR::PadComputeSelections(sixteen.first, eight.second.specialization);
			Check(eight.second.ok && sixteen.second.ok && children(kind, sixteen.second.specialization) == 15u &&
			          eight.second.specialization == sixteen.second.specialization,
			      "compute padding: a " + name + " keyed with a floor of 8 pads to the run-time key of the floor of 16");
			const auto wide    = run(kind, dense, 17u, 16u);
			auto       trimmed = wide.second.specialization;
			if (kind == Kind::Buffer) trimmed.buffers.resize(18u);
			else trimmed.samplers.resize(18u);
			IR::PadComputeSelections(wide.first, trimmed);
			Check(wide.second.ok && children(kind, wide.second.specialization) == 31u && trimmed == wide.second.specialization,
			      "compute padding: a " + name + " of 17 children pads to the 32 views the run time gives it (ok=" +
			          std::to_string(wide.second.ok) + " run time " + std::to_string(children(kind, wide.second.specialization)) +
			          " children, padded " + std::to_string(children(kind, trimmed)) + ")");
		}
	}
	IR::ConfigureRecompiler();
}

void ComputeSelectionWordsMatchRunTime() {
	IR::ConfigureRecompiler();
	constexpr uint32_t Images = 3u;
	g_words.clear();
	PokeRecords(ImageRecords, ImagePointer, ImageTable, Images, 32u);
	for (uint32_t index = 0; index < Images; ++index)
		Poke(ImageTable + index * 32u, TextureAt(TextureAddress(index), false).dwords);
	PokeRecords(ListRecords, ListPointer, ListElements, 3u, 16u);
	for (uint32_t index = 0; index < 3u; ++index) Poke(ListElements + index * 16u, BufferElement(index));
	const auto plan_for = [](bool buffer_list, bool sampler_list) {
		auto plan = ComputePlan();
		plan.descriptor_sources.push_back(Immediate(MakeSharp(ImageRecords, 1u, 3u, 8u)));
		plan.descriptor_sources.push_back(RecordList(0u, 8u, 32u));
		IR::ImageResource image;
		image.resource_class = IR::ImageResourceClass::Sampled;
		image.read           = true;
		image.dimension      = Recompiler::Decoder::ImageDimension::Dim2D;
		image.source         = 1u;
		plan.info.images.push_back(image);
		if (buffer_list || sampler_list) {
			plan.descriptor_sources.push_back(Immediate(MakeSharp(ListRecords, 1u, 3u, 8u)));
			plan.descriptor_sources.push_back(RecordList(2u, 4u, 16u));
		}
		if (buffer_list) {
			auto& buffer  = plan.info.buffers.emplace_back();
			buffer.source = 3u;
			buffer.read   = true;
		}
		if (sampler_list) plan.info.samplers.emplace_back().source = 3u;
		IR::CompileSrtWalker(plan);
		return plan;
	};
	const IR::ResourceSpecialization::Image plain {.numeric_class = Prospero::TextureNumericClass::Float,
	                                               .dimension     = Recompiler::Decoder::ImageDimension::Dim2D};
	const std::array<uint32_t, 5> call {1u, 2u, 3u, 4u, 5u};
	for (const bool buffer_list: {false, true}) {
		const auto     plan  = plan_for(buffer_list, false);
		const auto     words = buffer_list ? 0u : static_cast<uint32_t>(call.size());
		IR::SrtRuntime runtime;
		runtime.read_specialization_memory = ReadWords;
		if (!buffer_list) runtime.call_words = call;
		Candidates live;
		live.ok = IR::MaterializeResources(plan, runtime, live.snapshot, live.specialization);
		IR::NormalizeComputeRecipe(plan, live.specialization, words);
		auto prepared = live.specialization;
		prepared.images.assign(1u, plain);
		IR::AddComputeSelectionForms(plan, prepared, words);
		const auto name = std::string(buffer_list ? "after a buffer list" : "after the call words");
		Check(live.ok && live.specialization.images.size() == 16u &&
		          (!buffer_list || live.specialization.buffers.size() == 16u) && prepared == live.specialization,
		      "compute selection form: the image form " + name + " is the run-time key");
	}
	for (const bool viewable: {true, false}) {
		auto plan    = ComputePlan();
		auto texture = TextureAt(TextureAddress(7u), false);
		if (!viewable) texture.dwords[3] = SwizzleXyzw | (10u << 28u);
		plan.descriptor_sources.push_back(Immediate(texture.dwords));
		plan.descriptor_sources.push_back(Immediate(MakeSharp(ImageRecords, 1u, 3u, 8u)));
		plan.descriptor_sources.push_back(RecordList(1u, 8u, 32u));
		IR::ImageResource image;
		image.resource_class = IR::ImageResourceClass::Sampled;
		image.read           = true;
		image.dimension      = Recompiler::Decoder::ImageDimension::Dim2D;
		image.source         = 0u;
		plan.info.images.push_back(image);
		image.source = 2u;
		plan.info.images.push_back(image);
		IR::CompileSrtWalker(plan);
		IR::SrtRuntime runtime;
		runtime.read_specialization_memory       = ReadWords;
		runtime.runtime_compute_buffer_addresses = true;
		Candidates live;
		live.ok = IR::MaterializeResources(plan, runtime, live.snapshot, live.specialization);
		IR::NormalizeComputeRecipe(plan, live.specialization);
		std::vector<IR::ResourceSpecialization::Image> kept(live.specialization.images.begin(),
		                                                    live.specialization.images.begin() + std::min<size_t>(2u, live.specialization.images.size()));
		for (size_t index = kept.size(); index < live.specialization.images.size(); ++index)
			if (live.specialization.images[index].indirect_root != 1u) kept.push_back(live.specialization.images[index]);
		if (kept.size() >= 2u) kept[1] = plain;
		auto prepared   = live.specialization;
		prepared.images = kept;
		IR::AddComputeSelectionForms(plan, prepared);
		const auto words = static_cast<uint32_t>(plan.srt_reads.size()) + (viewable ? 3u : 0u);
		Check(live.ok && live.specialization.images.size() > 2u && live.specialization.images[0].heap == viewable &&
		          live.specialization.images[1].indirect_mapping_offset == words && prepared == live.specialization,
		      std::string("compute selection form: the image form after ") +
		          (viewable ? "a heap image takes its words after the three heap words" : "a T# the heap cannot view takes no heap words") +
		          " like the run time");
	}
	const auto plan = plan_for(false, true);
	IR::SrtRuntime runtime;
	runtime.read_specialization_memory = ReadWords;
	Candidates live;
	live.ok = IR::MaterializeResources(plan, runtime, live.snapshot, live.specialization);
	IR::NormalizeComputeRecipe(plan, live.specialization);
	auto prepared = live.specialization;
	prepared.images.assign(1u, plain);
	const auto before = prepared;
	IR::AddComputeSelectionForms(plan, prepared);
	Check(live.ok && live.specialization.samplers.size() == 16u && prepared == before,
	      "compute selection form: a sampler list after the image words leaves the key as it was");
	g_words.clear();
}

void GenericSamplerFailure() {
	constexpr uint64_t SamplerTable = 0x200f00000ull;
	constexpr uint64_t SamplerKeys  = 0x200f10000ull;
	constexpr uint32_t Entries      = 32u;
	const auto         plan_for     = [](uint32_t keys) {
		IR::ResourcePlan plan;
		plan.stage                      = ShaderType::Pixel;
		plan.resource_tracking_complete = true;
		plan.srt_plan_complete          = true;
		plan.descriptor_sources.push_back(Immediate(MakeSharp(SamplerTable, Entries, 3u, 16u)));
		IR::DescriptorSource                     chosen;
		IR::DescriptorSource::IndirectDescriptor table;
		table.table_maximum        = Entries - 1u;
		table.table_source         = 0u;
		table.table_offset         = 0u;
		table.table_stride         = 16u;
		table.table_scalar         = false;
		table.selector             = IR::DescriptorSource::IndirectDescriptor::SelectorRead {.source = 2u, .stride = 4u};
		chosen.dword_count         = 4u;
		chosen.indirect_descriptor = table;
		plan.descriptor_sources.push_back(std::move(chosen));
		plan.descriptor_sources.push_back(Immediate(MakeSharp(SamplerKeys, keys, 3u, 4u)));
		plan.info.samplers.emplace_back().source = 1u;
		plan.selector_groups.assign(plan.descriptor_sources.size(), UINT32_MAX);
		plan.selector_groups[1] = 0u;
		plan.selector_keys.resize(1u);
		IR::CompileSrtWalker(plan);
		return plan;
	};
	const auto bind = [](const IR::ResourcePlan& plan, IR::SrtMemoryReader read) {
		IR::ResourceSpecialization generic;
		if (!IR::GenericGraphicsShape(plan, generic)) return false;
		IR::SrtRuntime runtime;
		runtime.read_specialization_memory = read;
		IR::ResourceSnapshot       snapshot;
		IR::ResourceSpecialization live;
		return IR::MaterializeGenericGraphics(plan, runtime, snapshot, live, generic);
	};
	g_words.clear();
	for (uint32_t entry = 0; entry < Entries; ++entry) {
		Poke(SamplerTable + entry * 16u, SamplerElement(entry));
		const std::array<uint32_t, 1> key {entry};
		Poke(SamplerKeys + entry * 4u, key);
	}
	const auto few = plan_for(4u);
	IR::ResourceSpecialization shape;
	Check(IR::HasIndirectSamplers(few) && IR::GenericGraphicsShape(few, shape) && shape.samplers.size() == 16u,
	      "generic sampler failure: a sampler chosen in a table gets the fixed form of 16 views");
	Check(bind(few, ReadWords) && !IR::GenericSamplerMaterializationFailed(),
	      "generic sampler failure: four chosen samplers bind the fixed form");
	const auto unreadable = [](void*, uint64_t, std::span<uint32_t>) { return false; };
	Check(!bind(few, unreadable) && IR::GenericSamplerMaterializationFailed(),
	      "generic sampler failure: a sampler table the generic form cannot read is a sampler failure");
	const auto many = plan_for(17u);
	Check(!bind(many, ReadWords) && !IR::GenericSamplerMaterializationFailed(),
	      "generic sampler failure: 17 distinct samplers overflow the fixed form, which the exact form serves");
	g_words.clear();
}

void GenericSamplerForm() {
	ManifestModule sister {.stage            = ShaderType::Pixel,
	                       .code_hash        = CodeHash,
	                       .user_data_count  = 4u,
	                       .push_data_cursor = IR::PushData::GraphicsStageCursor(ShaderType::Pixel),
	                       .runtime_samplers = true,
	                       .generic_graphics = true};
	sister.input        = ShaderPixelInputInfo {};
	const auto reloaded = Reload({sister});
	Check(reloaded.size() == 1u && reloaded[0].generic_graphics && reloaded[0].runtime_samplers,
	      "generic sampler form: the gg+rs module reads back from the manifest");
	auto buffers             = sister;
	buffers.runtime_samplers = false;
	buffers.runtime_buffers  = true;
	PipelineManifest written;
	written.modules = {buffers};
	PipelineManifest loaded;
	uint32_t         skipped = 0;
	Check(LoadManifest(SaveManifest(written), loaded, &skipped) && loaded.modules.empty(),
	      "generic sampler form: a generic module with run-time buffers is still refused");
	auto plain             = sister;
	plain.runtime_samplers = false;
	auto exact             = plain;
	exact.generic_graphics = false;
	struct Programs {
		std::vector<std::pair<ShaderProgramKey, int>> entries;
		auto end() { return entries.end(); }
		auto find(const ShaderProgramKey& key) {
			return std::ranges::find_if(entries, [&](const auto& entry) { return entry.first == key; });
		}
	} programs;
	programs.entries = {{ManifestShaderProgramKey(plain, false, nullptr), 1}, {ManifestShaderProgramKey(sister, false, nullptr), 2}};
	auto       lookup         = ManifestShaderProgramKey(exact, false, nullptr);
	const auto before         = lookup;
	auto       sampler_lookup = WithRuntimeSamplers(lookup);
	const auto found          = FindGenericGraphicsProgram(programs, lookup);
	const auto sampler_found  = FindGenericGraphicsProgram(programs, sampler_lookup);
	Check(found != programs.end() && found->second == 1 && lookup == before,
	      "generic sampler form: the exact draw key finds the generic program");
	Check(sampler_found != programs.end() && sampler_found->second == 2 && sampler_lookup == WithRuntimeSamplers(before),
	      "generic sampler form: the run-time sampler draw key finds the gg+rs program");
}

void GenericGraphics() {
	IR::ResourcePlan plan;
	plan.stage                      = ShaderType::Pixel;
	plan.resource_tracking_complete = true;
	plan.srt_plan_complete          = true;
	plan.descriptor_sources.emplace_back();
	plan.info.buffers.emplace_back().source = 0;
	plan.buffer_vector_access.push_back(1);
	IR::ResourceSpecialization shape;
	Check(IR::GenericGraphicsShape(plan, shape) && shape.buffers.size() == 1 &&
	          shape.buffers.front().packed_stride == (IR::RuntimeBufferStride | IR::RuntimeBufferAddressing) &&
	          !shape.buffers.front().zero_stride_oob && !shape.buffers.front().scalar_empty,
	      "generic graphics: the buffer reads its stride, swizzle and bounds at run time, without any of them in the key");
	if (shape.buffers.size() != 1) return;
	struct Draw {
		const char* name;
		Sharp       sharp;
		uint32_t    stride;
	};
	const std::array draws {
	    Draw {"structured records", MakeSharp(SourceAddress, Records, 0, 16), 16u | IR::StructuredBufferBounds},
	    Draw {"records by count", MakeSharp(SourceAddress, Records * 4u, 1, 16), 16u},
	    Draw {"exact bytes", MakeSharp(SourceAddress, Records * 4u, 3, 1), 1u | IR::ExactBufferBounds},
	};
	for (const auto& draw: draws) {
		IR::ResourceSpecialization live;
		live.buffers.emplace_back().packed_stride = draw.stride;
		IR::ResourceSnapshot snapshot;
		auto&                value = snapshot.buffers.emplace_back();
		value.dword_count          = 4;
		std::copy(draw.sharp.begin(), draw.sharp.end(), value.dwords.begin());
		Check(IR::BindGenericGraphics(plan, snapshot, live, shape),
		      std::string("generic graphics: ") + draw.name + " bind the module prepared from the code alone");
		Check(LiveBounds(draw.sharp) == (draw.stride & BoundsBits),
		      std::string("generic graphics: ") + draw.name + " reach the module in the stride word");
	}
	const auto bind = [&](const Sharp& sharp, uint32_t packed, bool zero_stride_oob) {
		IR::ResourceSpecialization live;
		live.buffers.emplace_back().packed_stride = packed;
		live.buffers.front().zero_stride_oob      = zero_stride_oob;
		IR::ResourceSnapshot snapshot;
		auto&                value = snapshot.buffers.emplace_back();
		value.dword_count          = 4;
		std::copy(sharp.begin(), sharp.end(), value.dwords.begin());
		return IR::BindGenericGraphics(plan, snapshot, live, shape);
	};
	auto swizzled = MakeSharp(SourceAddress, Records, 0, 16);
	swizzled[3] |= (1u << 21u);
	swizzled[1] |= (1u << 31u);
	Check(bind(swizzled, 16u | (1u << 14u) | (1u << 16u) | IR::StructuredBufferBounds, false),
	      "generic graphics: a swizzled buffer is served by the module prepared from the code alone");
	Check(bind(MakeSharp(SourceAddress, Records * 4u, 0, 0), 0u, true),
	      "generic graphics: a buffer of zero stride without bounds checks is served by the same module");
	auto lanes = MakeSharp(SourceAddress, Records, 0, 16);
	lanes[3] |= (1u << 23u);
	Check(!bind(lanes, 16u | (1u << 20u) | IR::StructuredBufferBounds, false),
	      "generic graphics: a buffer adding the thread index, which only compute shaders may use, keeps its own variant");
}

constexpr uint32_t Format16UInt = static_cast<uint32_t>(Prospero::BufferFormat::k16UInt);

IR::ResourcePlan BufferFormsPlan() {
	auto plan = CandidatePlan(ShaderType::Compute);
	for (uint32_t buffer = 0; buffer < 2u; ++buffer) {
		auto& source       = plan.descriptor_sources.emplace_back();
		source.dword_count = 4;
		for (uint32_t i = 0; i < 4; ++i) {
			auto& word = plan.value_storage.emplace_back(IR::ValueOpcode::GetUserData);
			word.SetArg(0, IR::Value(static_cast<IR::ScalarReg>(buffer * 4u + i)));
			source.dwords[i] = IR::Value(&word);
		}
		auto& resource     = plan.info.buffers.emplace_back();
		resource.source    = static_cast<uint32_t>(plan.descriptor_sources.size() - 1u);
		resource.read      = true;
		resource.written   = buffer == 1u;
		resource.formatted = true;
		plan.memory_info.push_back({.kind = IR::ResourceKind::Buffer, .resource = buffer, .formatted = true});
	}
	plan.buffer_vector_access = {1, 1};
	IR::CompileSrtWalker(plan);
	return plan;
}

struct BufferDispatch {
	std::array<uint32_t, 16> user_data {};

	BufferDispatch(const Sharp& read, const Sharp& written) {
		std::copy(read.begin(), read.end(), user_data.begin());
		std::copy(written.begin(), written.end(), user_data.begin() + 4);
	}

	[[nodiscard]] IR::SrtRuntime Runtime() const {
		return {.user_data = user_data, .read_specialization_memory = ReadTable, .runtime_stride = true};
	}
};

Candidates Natural(const IR::ResourcePlan& plan, const BufferDispatch& dispatch) {
	Candidates result;
	result.ok = IR::MaterializeResources(plan, dispatch.Runtime(), result.snapshot, result.specialization);
	return result;
}

Candidates Fallback(const IR::ResourcePlan& plan, const BufferDispatch& dispatch,
                    std::span<const IR::ResourceSpecialization* const> known) {
	Candidates result;
	result.ok = IR::MaterializeFallbackResources(plan, dispatch.Runtime(), result.snapshot, result.specialization, known);
	return result;
}

bool Serves(const IR::ResourcePlan& plan, const BufferDispatch& dispatch, const IR::ResourceSpecialization& target) {
	const auto live = Natural(plan, dispatch);
	if (!live.ok) return false;
	IR::ClearServeRefusal();
	IR::ResourceSnapshot bound;
	return IR::AlignResources(plan, live.snapshot, live.specialization, target, &bound) ||
	       IR::RebindComputeImages(plan, dispatch.Runtime(), live.snapshot, live.specialization, target, bound);
}

bool RefusedAt(IR::ServeRefusal::Step step, uint32_t index) {
	const auto refusal = IR::ClosestServeRefusal();
	return refusal.step == step && refusal.index == index;
}

void FallbackBufferForms() {
	IR::SetComputeIndirectFloors(1u, 1u);
	const auto plan = BufferFormsPlan();
	Check(plan.info.buffers.size() == 2u && plan.info.buffers[1].written && IR::FormattedReadComponents(plan, 1) != 0u,
	      "buffer forms: the fixture reads one formatted buffer and writes another");
	std::array<uint32_t, TableEntries> addresses {};
	for (uint32_t entry = 0; entry < TableEntries; ++entry) addresses[entry] = TextureAddress(entry);
	FillTable(addresses, {});
	const auto           index   = MakeSharp(SourceAddress, Records, 3, 2, Format16UInt);
	const auto           written = MakeSharp(TargetAddress, Records, 3, 4);
	const BufferDispatch bound(index, written);
	const BufferDispatch unbound(index, Sharp {});
	const auto           recorded = Natural(plan, bound);
	Check(recorded.ok, "buffer forms: a dispatch that writes the buffer is recorded");
	if (!recorded.ok) return;
	const std::array<const IR::ResourceSpecialization*, 1> known {&recorded.specialization};

	const auto alone = Fallback(plan, unbound, {});
	Check(alone.ok && (alone.specialization.buffers[1].packed_stride & IR::RuntimeBufferFormat) != 0u &&
	          Serves(plan, bound, alone.specialization) && Serves(plan, unbound, alone.specialization),
	      "buffer forms: a written buffer of whole-word accesses takes its format at run time, bound or unbound");
	const BufferDispatch floats_written(index, MakeSharp(TargetAddress, Records, 3, 4,
	                                                     static_cast<uint32_t>(Prospero::BufferFormat::k32Float)));
	Check(alone.ok && Serves(plan, floats_written, alone.specialization),
	      "buffer forms: that fallback serves the written buffer bound in another format");

	auto sixteen_plan = BufferFormsPlan();
	sixteen_plan.memory_info.push_back(
	    {.kind = IR::ResourceKind::Buffer, .resource = 1, .data_bits = 16, .formatted = true});
	const auto sixteen = Fallback(sixteen_plan, unbound, {});
	Check(sixteen.ok && (sixteen.specialization.buffers[1].packed_stride & IR::RuntimeBufferFormat) != 0u &&
	          Serves(sixteen_plan, bound, sixteen.specialization) && Serves(sixteen_plan, unbound, sixteen.specialization),
	      "buffer forms: a written buffer of 16-bit accesses also takes its format at run time, bound or unbound");

	auto half_plan = BufferFormsPlan();
	half_plan.memory_info.push_back(
	    {.kind = IR::ResourceKind::Buffer, .resource = 1, .data_bits = 8, .formatted = true});
	const auto half_recorded = Natural(half_plan, bound);
	Check(half_recorded.ok, "buffer forms: a dispatch that writes the byte stored buffer is recorded");
	if (!half_recorded.ok) return;
	const std::array<const IR::ResourceSpecialization*, 1> half_known {&half_recorded.specialization};
	const auto half_alone = Fallback(half_plan, unbound, {});
	Check(half_alone.ok && (half_alone.specialization.buffers[1].zero_stride_oob || half_alone.specialization.buffers[1].scalar_empty),
	      "buffer forms: without the recorded forms, a fallback built while a byte stored buffer is unbound keys it empty");
	Check(half_alone.ok && !Serves(half_plan, bound, half_alone.specialization) && RefusedAt(IR::ServeRefusal::Step::Buffer, 1),
	      "buffer forms: that fallback refuses the dispatch that binds the written buffer, at buffer slot 1");

	const auto from_unbound = Fallback(half_plan, unbound, half_known);
	const auto from_bound   = Fallback(half_plan, bound, half_known);
	Check(from_unbound.ok && from_bound.ok, "buffer forms: both fallbacks materialize");
	if (!from_unbound.ok || !from_bound.ok) return;
	const auto& taken = from_unbound.specialization.buffers[1];
	Check(!taken.zero_stride_oob && !taken.scalar_empty && taken.descriptor_format == Prospero::BufferFormat::k32UInt &&
	          IR::HasRuntimeStride(taken.packed_stride),
	      "buffer forms: the fallback takes the form the program writes the buffer with");
	Check(from_unbound.specialization == from_bound.specialization,
	      "buffer forms: the fallback built while the written buffer is unbound is the one built while it is bound");
	Check(Serves(half_plan, bound, from_unbound.specialization) && Serves(half_plan, unbound, from_unbound.specialization),
	      "buffer forms: the fallback serves the written buffer bound and unbound");

	const auto           odd_index = MakeSharp(SourceAddress, Records - 1u, 3, 2, Format16UInt);
	const BufferDispatch odd_bound(odd_index, written);
	const BufferDispatch odd_unbound(odd_index, Sharp {});
	const auto           from_even = Fallback(plan, bound, known);
	Check(from_even.ok, "buffer forms: the fallback of an even number of 16-bit elements materializes");
	if (!from_even.ok) return;
	const auto&          narrow = from_even.specialization.buffers[0];
	Check((narrow.packed_stride & IR::RuntimeBufferFormat) == 0u && narrow.descriptor_format == Prospero::BufferFormat::k16UInt &&
	          IR::HasRuntimeStride(narrow.packed_stride),
	      "buffer forms: a 16-bit buffer the program always binds in one format keeps it, with its stride read at run time");
	const auto from_odd = Fallback(plan, odd_bound, known);
	Check(from_odd.ok && from_odd.specialization == from_even.specialization,
	      "buffer forms: the fallback built for an odd number of 16-bit elements is the one built for an even number");
	Check(Serves(plan, odd_bound, from_even.specialization) && Serves(plan, odd_unbound, from_even.specialization),
	      "buffer forms: the fallback serves a 16-bit buffer that ends inside a dword");

	const BufferDispatch floats(MakeSharp(SourceAddress, Records, 3, 4, static_cast<uint32_t>(Prospero::BufferFormat::k32Float)),
	                            written);
	const auto           other_format = Natural(plan, floats);
	Check(other_format.ok, "buffer forms: a dispatch that binds the read buffer in another format is recorded");
	if (!other_format.ok) return;
	const std::array<const IR::ResourceSpecialization*, 2> formats {&recorded.specialization, &other_format.specialization};
	const auto                                             dynamic = Fallback(plan, bound, formats);
	Check(dynamic.ok && (dynamic.specialization.buffers[0].packed_stride & IR::RuntimeBufferFormat) != 0u &&
	          Serves(plan, bound, dynamic.specialization) && Serves(plan, floats, dynamic.specialization),
	      "buffer forms: a buffer the program binds in several formats keeps its format read at run time");
	Check(dynamic.ok && !Serves(plan, odd_bound, dynamic.specialization) && RefusedAt(IR::ServeRefusal::Step::Buffer, 0),
	      "buffer forms: the format read at run time refuses a 16-bit buffer that ends inside a dword, at buffer slot 0");
}

std::array<uint32_t, TableEntries> Textures(uint32_t distinct) {
	std::array<uint32_t, TableEntries> textures {};
	for (uint32_t entry = 0; entry < TableEntries; ++entry) textures[entry] = TextureAddress(entry % distinct);
	return textures;
}

void FallbackOnce() {
	IR::SetComputeIndirectFloors(1u, 1u);
	const auto plan    = BufferFormsPlan();
	const auto even    = MakeSharp(SourceAddress, Records, 3, 2, Format16UInt);
	const auto odd     = MakeSharp(SourceAddress, Records - 1u, 3, 2, Format16UInt);
	const auto written = MakeSharp(TargetAddress, Records, 3, 4);
	FillTable(Textures(TableEntries), {});
	const auto recorded = Natural(plan, BufferDispatch(even, written));
	Check(recorded.ok && OnHeap(plan, recorded.specialization),
	      "fallback once: the recorded dispatch reads its six textures through the image heap");
	if (!recorded.ok) return;
	const std::array<const IR::ResourceSpecialization*, 1> known {&recorded.specialization};

	FillTable(Textures(2), {});
	const BufferDispatch first(even, Sharp {});
	const auto           narrow = Natural(plan, first);
	const auto           alone  = Fallback(plan, first, {});
	Check(narrow.ok && alone.ok && narrow.specialization.images == recorded.specialization.images &&
	          alone.specialization.images == recorded.specialization.images,
	      "fallback once: two textures keep the image part of the variant, with or without the recorded recipe");
	FillTable(Textures(TableEntries), {});
	Check(alone.ok && Serves(plan, BufferDispatch(even, written), alone.specialization),
	      "fallback once: that fallback serves a dispatch with six textures");

	FillTable(Textures(2), {});
	const auto built = Fallback(plan, first, known);
	Check(built.ok && built.specialization.images == recorded.specialization.images,
	      "fallback once: the fallback reads the images as the recorded variant does");
	if (!built.ok) return;

	struct Step {
		const char* name;
		Sharp       read;
		Sharp       write;
		uint32_t    distinct;
	};
	const std::array steps {
	    Step {"even 16-bit elements, written buffer unbound, two candidates", even, Sharp {}, 2u},
	    Step {"odd 16-bit elements, written buffer bound, two candidates", odd, written, 2u},
	    Step {"even 16-bit elements, written buffer bound, six candidates", even, written, TableEntries},
	    Step {"odd 16-bit elements, written buffer unbound, four candidates", odd, Sharp {}, 4u},
	    Step {"even 16-bit elements, written buffer bound, one candidate", even, written, 1u},
	};
	uint32_t built_count = 1;
	uint32_t served      = 0;
	for (const auto& step: steps) {
		FillTable(Textures(step.distinct), {});
		const BufferDispatch dispatch(step.read, step.write);
		const auto           again = Fallback(plan, dispatch, known);
		const bool           same  = again.ok && again.specialization == built.specialization;
		built_count += same ? 0u : 1u;
		Check(same, std::string("fallback once: ") + step.name + ": the fallback key is the one already built");
		const bool bound = Serves(plan, dispatch, built.specialization);
		served += bound ? 1u : 0u;
		Check(bound, std::string("fallback once: ") + step.name + ": the dispatch binds the fallback already built");
	}
	Check(built_count == 1u && served == steps.size(), "fallback once: one construction serves the whole sequence");
	std::printf("fallback once: %u construction(s), %u of %zu dispatches bound\n", built_count, served, steps.size());
}

}

IR::ResourcePlan ScalarSlotsPlan() {
	IR::ResourcePlan plan;
	plan.stage                      = ShaderType::Compute;
	plan.resource_tracking_complete = true;
	plan.srt_plan_complete          = true;
	for (uint32_t buffer = 0; buffer < 3u; ++buffer) {
		auto& source       = plan.descriptor_sources.emplace_back();
		source.dword_count = 4;
		for (uint32_t i = 0; i < 4; ++i) {
			auto& word = plan.value_storage.emplace_back(IR::ValueOpcode::GetUserData);
			word.SetArg(0, IR::Value(static_cast<IR::ScalarReg>(buffer * 4u + i)));
			source.dwords[i] = IR::Value(&word);
		}
		auto& resource  = plan.info.buffers.emplace_back();
		resource.source = buffer;
		resource.read   = true;
	}
	plan.info.buffers[0].scalar    = true;
	plan.info.buffers[1].scalar    = true;
	plan.info.buffers[1].formatted = true;
	plan.info.buffers[2].written   = true;
	plan.buffer_vector_access      = {0, 0, 1};
	plan.buffer_feeds_descriptors  = {1, 0, 0};
	IR::CompileSrtWalker(plan);
	return plan;
}

void ScalarSlotsPrepareLikeRunTime() {
	const auto plan = ScalarSlotsPlan();
	struct Case {
		const char* name;
		Sharp       sharp;
	};
	const std::array cases {
	    Case {"bound", MakeSharp(SourceAddress, Records * 4u, 3)},
	    Case {"no records", MakeSharp(SourceAddress, 0u, 3)},
	    Case {"null", Sharp {}},
	    Case {"structured", MakeSharp(SourceAddress, Records, 0, 16)},
	    Case {"zero stride without bounds", MakeSharp(SourceAddress, Records * 4u, 0)},
	    Case {"another format", MakeSharp(SourceAddress, Records * 2u, 1, 0, Format16UInt)},
	};
	const auto materialize = [&](const std::array<uint32_t, 16>& user_data, bool runtime_stride, bool addresses,
	                             IR::ResourceSpecialization& key) {
		const IR::SrtRuntime runtime {.user_data = user_data, .runtime_stride = runtime_stride,
		                              .runtime_compute_buffer_addresses = addresses};
		IR::ResourceSnapshot snapshot;
		return IR::MaterializeResources(plan, runtime, snapshot, key);
	};
	const auto prepare = [&](const IR::ResourceSpecialization& recorded) {
		const ManifestModule module {.stage = ShaderType::Compute, .code_hash = CodeHash, .specialization = recorded};
		auto prepared = recorded;
		NormalizeManifestSpecialization(module, plan, true, prepared);
		return prepared;
	};
	uint32_t scalar_differences = 0;
	for (const auto& scalar: cases) {
		for (const auto& vector: cases) {
			const auto label = std::string("scalar slots ") + scalar.name + ", vector slot " + vector.name;
			std::array<uint32_t, 16> user_data {};
			std::copy(scalar.sharp.begin(), scalar.sharp.end(), user_data.begin());
			std::copy(scalar.sharp.begin(), scalar.sharp.end(), user_data.begin() + 4);
			std::copy(vector.sharp.begin(), vector.sharp.end(), user_data.begin() + 8);
			IR::ResourceSpecialization live;
			Check(materialize(user_data, true, true, live) && live.buffers.size() == 3u,
			      label + ": the dispatch materializes");
			if (live.buffers.size() != 3u) continue;
			Check(live.buffers[0].packed_stride == 0u && live.buffers[1].packed_stride == 0u &&
			          IR::HasRuntimeStride(live.buffers[2].packed_stride),
			      label + ": the scalar slots keep no stride and the vector slot reads its stride at run time");
			Check(prepare(live) == live, label + ": a recipe recorded with the run-time key prepares that key");
			for (const bool stride: {false, true}) {
				IR::ResourceSpecialization legacy;
				Check(materialize(user_data, stride, false, legacy) && legacy.buffers.size() == 3u,
				      label + ": the recipe without run-time addresses materializes");
				if (legacy.buffers.size() != 3u) continue;
				Check(prepare(legacy) == live,
				      label + (stride ? ": a recipe with run-time strides" : ": a recipe with baked strides") +
				          " prepares the run-time key");
			}
			auto old = live;
			for (uint32_t slot = 0; slot < 2u; ++slot) {
				ShaderBufferResource descriptor;
				std::copy_n(scalar.sharp.begin(), std::size(descriptor.fields), descriptor.fields);
				auto& buffer           = old.buffers[slot];
				buffer.packed_stride   = descriptor.PackedStride();
				buffer.zero_stride_oob = descriptor.OutOfBounds() == 0u && descriptor.Stride() == 0u;
				if (IR::SharesEmptyBuffers()) buffer.scalar_empty = descriptor.GetSize() == 0u;
			}
			scalar_differences += old != live ? 1u : 0u;
			Check(prepare(old) == live, label + ": a recipe recorded with raw scalar slot fields prepares the run-time key");
		}
	}
	Check(scalar_differences != 0u, "scalar slots: some recorded scalar slot fields differ from the run-time key");
}

constexpr std::array<uint32_t, 2> LoadFormatX {0xe0001000u, 0x80000201u};
constexpr std::array<uint32_t, 2> LoadTypedX {0xea201000u, 0x80000201u};

uint32_t UndecodableFormat() {
	for (uint32_t format = 1; format < 128u; ++format) {
		if (Recompiler::Format::GetFormatInfo(static_cast<Prospero::BufferFormat>(format)).type == Recompiler::Format::ComponentType::Unknown) return format;
	}
	return 0u;
}

IR::FormattedBufferDefect DefectOf(const Plan& program, const Sharp& sharp) {
	const auto slot = SourceSlot(program.plan);
	ShaderBufferResource descriptor;
	std::copy_n(sharp.begin(), std::size(descriptor.fields), descriptor.fields);
	return slot == UINT32_MAX ? IR::FormattedBufferDefect::None
	                          : IR::FindFormattedBufferDefect(&program.plan, program.plan.info.buffers[slot], slot, descriptor);
}

void TypedAccessesDoNotReadTheDescriptorFormat() {
	const auto formatted = Translate(LoadThenStore(LoadFormatX));
	const auto typed     = Translate(LoadThenStore(LoadTypedX));
	const auto raw       = Translate();
	const auto fs        = SourceSlot(formatted.plan);
	const auto ts        = SourceSlot(typed.plan);
	Check(fs != UINT32_MAX && ts != UINT32_MAX, "descriptor format: both programs plan a source buffer");
	if (fs == UINT32_MAX || ts == UINT32_MAX) return;
	Check(formatted.plan.info.buffers[fs].formatted && typed.plan.info.buffers[ts].formatted &&
	          std::ranges::any_of(formatted.plan.memory_info, [](const IR::MemoryInfo& memory) {
		          return memory.kind == IR::ResourceKind::Buffer && memory.formatted && !memory.typed;
	          }) &&
	          std::ranges::any_of(typed.plan.memory_info,
	                              [](const IR::MemoryInfo& memory) {
		                              return memory.kind == IR::ResourceKind::Buffer && memory.formatted && memory.typed;
	                              }) &&
	          std::ranges::none_of(typed.plan.memory_info,
	                               [](const IR::MemoryInfo& memory) {
		                               return memory.kind == IR::ResourceKind::Buffer && memory.formatted && !memory.typed;
	                               }),
	      "descriptor format: the fixtures read the buffer formatted from the descriptor and typed from the instruction");
	const auto bad = UndecodableFormat();
	Check(bad != 0u, "descriptor format: an undecodable format exists");
	const auto undecodable = MakeSharp(SourceAddress, Records * 4u, 3, 0, bad);
	auto       reserved    = MakeSharp(SourceAddress, Records * 4u, 3);
	reserved[3]            = (reserved[3] & ~7u) | 2u;
	const auto good        = MakeSharp(SourceAddress, Records * 4u, 3);
	Check(DefectOf(formatted, undecodable) == IR::FormattedBufferDefect::UndecodableFormat,
	      "descriptor format: a formatted access with an undecodable descriptor format is a defect");
	Check(DefectOf(typed, undecodable) == IR::FormattedBufferDefect::None,
	      "descriptor format: a typed access with an undecodable descriptor format is not a defect");
	Check(DefectOf(formatted, reserved) == IR::FormattedBufferDefect::ReservedDstSel,
	      "descriptor format: a formatted access with a reserved destination select is a defect");
	Check(DefectOf(typed, reserved) == IR::FormattedBufferDefect::None,
	      "descriptor format: a typed access with a reserved destination select is not a defect");
	Check(DefectOf(formatted, good) == IR::FormattedBufferDefect::None && DefectOf(typed, good) == IR::FormattedBufferDefect::None,
	      "descriptor format: a decodable descriptor is not a defect");
	Check(DefectOf(raw, undecodable) == IR::FormattedBufferDefect::None,
	      "descriptor format: a buffer that is not formatted is never a defect");
}

IR::ResourcePlan BufferKindsPlan() {
	IR::ResourcePlan plan;
	plan.stage                      = ShaderType::Compute;
	plan.resource_tracking_complete = true;
	plan.srt_plan_complete          = true;
	for (uint32_t buffer = 0; buffer < 6u; ++buffer) {
		plan.descriptor_sources.emplace_back().dword_count = 4;
		plan.info.buffers.emplace_back().source            = buffer;
	}
	plan.descriptor_sources[3].indirect_descriptor = IR::DescriptorSource::IndirectDescriptor {.table_maximum = 1u};
	plan.info.buffers[1].scalar                    = true;
	plan.info.buffers[2].scalar                    = true;
	plan.info.buffers[4].indirect_resources        = {5u};
	plan.info.buffers[5].indirect_root             = 4u;
	plan.buffer_vector_access                      = {1, 0, 0, 1, 1, 1};
	plan.buffer_feeds_descriptors                  = {0, 1, 0, 0, 0, 0};
	return plan;
}

void RemovedBufferFieldsAreOnlyKeptWhereTheyAreKeyed() {
	const auto plan = BufferKindsPlan();
	for (const bool oob: {false, true}) {
		for (const bool empty: {false, true}) {
			IR::ResourceSpecialization key;
			key.buffers.resize(plan.info.buffers.size());
			for (auto& buffer: key.buffers) {
				buffer.packed_stride   = 16u;
				buffer.zero_stride_oob = oob;
				buffer.scalar_empty    = empty;
			}
			key.buffers[5].indirect_root = 4u;
			IR::ReadComputeBufferAddressesAtRunTime(plan, key);
			for (uint32_t slot = 0; slot < key.buffers.size(); ++slot) {
				const auto label = "key fields: slot " + std::to_string(slot) + (oob ? " oob" : "") + (empty ? " empty" : "");
				Check(!key.buffers[slot].zero_stride_oob, label + ": the zero stride flag never stays in a compute key");
				const bool kept = (slot == 1u || slot == 2u) && empty;
				Check(key.buffers[slot].scalar_empty == kept,
				      label + ": the empty flag stays only for a direct slot with no vector access");
			}
		}
	}
}

void RemovedBufferFieldsDoNotChangeTheCode() {
	const auto code    = LoadThenStore(LoadRaw);
	const auto program = Translate(code);
	const auto slot    = SourceSlot(program.plan);
	Check(slot != UINT32_MAX && program.plan.info.buffers.size() == 2u, "key fields: the program plans a source and a target buffer");
	if (slot == UINT32_MAX) return;
	struct Form {
		const char* name;
		Sharp       source;
		Sharp       target;
	};
	const std::array forms {
	    Form {"bound", MakeSharp(SourceAddress, Records * 4u, 3), MakeSharp(TargetAddress, Records * 4u, 3)},
	    Form {"source zero stride without bounds", MakeSharp(SourceAddress, Records * 4u, 0), MakeSharp(TargetAddress, Records * 4u, 3)},
	    Form {"target zero stride without bounds", MakeSharp(SourceAddress, Records * 4u, 3), MakeSharp(TargetAddress, Records * 4u, 0)},
	    Form {"no records", MakeSharp(SourceAddress, 0u, 3), MakeSharp(TargetAddress, 0u, 3)},
	    Form {"null", Sharp {}, Sharp {}},
	};
	const auto materialize = [&](const Form& form, bool addresses, IR::ResourceSpecialization& key) {
		std::array<uint32_t, 16> user_data {};
		const auto               first  = slot == 0u ? form.source : form.target;
		const auto               second = slot == 0u ? form.target : form.source;
		std::copy(first.begin(), first.end(), user_data.begin());
		std::copy(second.begin(), second.end(), user_data.begin() + 4);
		const IR::SrtRuntime runtime {.user_data = user_data, .runtime_stride = false,
		                              .runtime_compute_buffer_addresses = addresses};
		IR::ResourceSnapshot snapshot;
		return IR::MaterializeResources(program.plan, runtime, snapshot, key);
	};
	const auto prepare = [&](const IR::ResourceSpecialization& recorded) {
		const ManifestModule module {.stage = ShaderType::Compute, .code_hash = CodeHash, .specialization = recorded};
		auto                 prepared = recorded;
		NormalizeManifestSpecialization(module, program.plan, true, prepared);
		return prepared;
	};
	std::vector<uint32_t> reference;
	bool                  raw_code_differs = false;
	std::vector<uint32_t> raw_reference;
	for (const auto& form: forms) {
		IR::ResourceSpecialization raw;
		Check(materialize(form, false, raw) && raw.buffers.size() == 2u, std::string("key fields: ") + form.name + " materializes");
		if (raw.buffers.size() != 2u) continue;
		const bool flagged = std::ranges::any_of(raw.buffers, [](const IR::ResourceSpecialization::Buffer& buffer) {
			return buffer.zero_stride_oob || buffer.scalar_empty;
		});
		const auto prepared = prepare(raw);
		Check(std::ranges::none_of(prepared.buffers,
		                           [](const IR::ResourceSpecialization::Buffer& buffer) {
			                           return buffer.zero_stride_oob || buffer.scalar_empty;
		                           }),
		      std::string("key fields: ") + form.name + ": the prepared compute key has neither field set");
		const auto spirv = Compiled(code, prepared);
		Check(!spirv.empty(), std::string("key fields: ") + form.name + " compiles");
		if (reference.empty()) reference = spirv;
		Check(spirv == reference, std::string("key fields: ") + form.name +
		                              (flagged ? " (fields set in the recorded key)" : "") +
		                              " compiles to the same SPIR-V as a descriptor that sets neither field");
		const auto raw_spirv = Compiled(code, raw);
		if (raw_reference.empty()) raw_reference = raw_spirv;
		raw_code_differs |= flagged && raw_spirv != raw_reference;
	}
	Check(raw_code_differs, "key fields: with the fields kept in a baked key the code does differ, so the check is not vacuous");
}

int main() {
	GenericSamplerForm();
	GenericGraphics();
	GraphicsAtomicsByData();
	MipCountsByData();
	const auto program = Translate();
	const auto slot    = SourceSlot(program.plan);
	Check(slot != UINT32_MAX, "the source buffer is planned");
	if (slot == UINT32_MAX) return 1;

	struct Bound {
		const char* name;
		Sharp       sharp;
		uint32_t    live;
	};
	const std::array bound {
	    Bound {"structured records", MakeSharp(SourceAddress, Records, 0, 16), IR::StructuredBufferBounds},
	    Bound {"records by count", MakeSharp(SourceAddress, Records * 4u, 1, 16), 0u},
	    Bound {"any record", MakeSharp(SourceAddress, Records * 4u, 2), 0u},
	    Bound {"exact bytes", MakeSharp(SourceAddress, Records * 4u, 3), IR::ExactBufferBounds},
	    Bound {"no records", MakeSharp(SourceAddress, 0u, 3), IR::ExactBufferBounds},
	};

	const auto first = Dispatch(program.plan, bound.front().sharp, true);
	Check(first.ok, "the first dispatch materializes");
	if (!first.ok) return 1;
	Check(IR::HasRuntimeStride(first.specialization.buffers[slot].packed_stride),
	      "the source slot reads its stride at run time");

	auto before_bounds = first.specialization;
	for (auto& buffer: before_bounds.buffers) {
		if (IR::HasRuntimeStride(buffer.packed_stride)) buffer.packed_stride = IR::RuntimeBufferStride;
	}
	auto structured                       = before_bounds;
	structured.buffers[slot].packed_stride = IR::RuntimeBufferStride | IR::StructuredBufferBounds;
	auto exact                            = before_bounds;
	exact.buffers[slot].packed_stride     = IR::RuntimeBufferStride | IR::ExactBufferBounds;
	auto fixed                            = before_bounds;
	fixed.buffers[slot].packed_stride     = 16u | IR::StructuredBufferBounds;

	std::string text;
	const auto  loaded = Reload({Recipe(program, before_bounds), Recipe(program, structured), Recipe(program, exact),
	                             Recipe(program, fixed)},
	                            &text);
	Check(text.find("st:16383") != std::string::npos, "the manifest holds a recipe recorded before the bounds");
	Check(text.find("st:2113535") != std::string::npos, "the manifest holds a recipe recorded with structured bounds");
	Check(text.find("st:4210687") != std::string::npos, "the manifest holds a recipe recorded with exact bounds");
	Check(loaded.size() == 4, "every recipe reads back");
	if (loaded.size() != 4) return 1;

	const auto runtime_recipe = std::ranges::find_if(loaded, [&](const ManifestModule& module) {
		return IR::HasRuntimeStride(module.specialization.buffers[slot].packed_stride);
	});
	Check(runtime_recipe != loaded.end(), "a recipe that reads its stride at run time reads back");
	if (runtime_recipe == loaded.end()) return 1;
	const auto precooked = Identity(*runtime_recipe);
	uint32_t   distinct  = 0;
	uint32_t   kept      = 0;
	for (const auto& module: loaded) {
		const auto stride = module.specialization.buffers[slot].packed_stride;
		if (IR::HasRuntimeStride(stride)) {
			Check((stride & BoundsBits) == 0u, "a recipe that reads its stride at run time reads back without bounds");
			distinct += Identity(module) != precooked ? 1u : 0u;
		} else {
			Check(stride == (16u | IR::StructuredBufferBounds), "a recipe with a fixed stride reads back with its bounds");
			Check(Identity(module) != precooked, "a recipe with a fixed stride stays its own variant");
			kept++;
		}
	}
	Check(distinct == 0, "recipes that differ by run-time bounds are one variant to prepare");
	Check(kept == 1, "the fixed-stride recipe is still listed");
	const auto rewritten = Reload(loaded);
	Check(rewritten.size() == 2, "the manifest written back lists the two variants left");
	Check(std::ranges::any_of(rewritten, [&](const ManifestModule& module) { return Identity(module) == precooked; }),
	      "a recipe written back keeps its identity");

	uint32_t covered = 0;
	for (const auto& entry: bound) {
		const auto request = Dispatch(program.plan, entry.sharp, true);
		Check(request.ok, std::string(entry.name) + ": the dispatch materializes");
		if (!request.ok) continue;
		const auto fallback = Dispatch(program.plan, entry.sharp, false, true);
		Check(fallback.ok && fallback.specialization == request.specialization,
		      std::string(entry.name) + ": the fallback covers a dispatch with baked strides");
		const auto stride = request.specialization.buffers[slot].packed_stride;
		Check(IR::HasRuntimeStride(stride) && (stride & BoundsBits) == 0u,
		      std::string(entry.name) + ": the bounds stay out of the key");
		Check(LiveBounds(entry.sharp) == entry.live, std::string(entry.name) + ": the stride word carries the bounds");
		const bool hit = Identity(Recipe(program, request.specialization)) == precooked;
		Check(hit, std::string(entry.name) + ": the recipe recorded before the bounds is the variant requested");
		covered += hit ? 1u : 0u;
	}

	const auto baked_structured = Dispatch(program.plan, bound[0].sharp, false);
	const auto baked_exact      = Dispatch(program.plan, bound[3].sharp, false);
	Check(baked_structured.ok && baked_exact.ok, "the fixed-stride dispatches materialize");
	if (baked_structured.ok && baked_exact.ok) {
		Check((baked_structured.specialization.buffers[slot].packed_stride & BoundsBits) == IR::StructuredBufferBounds,
		      "a fixed stride keeps structured bounds in the key");
		Check((baked_exact.specialization.buffers[slot].packed_stride & BoundsBits) == IR::ExactBufferBounds,
		      "a fixed stride keeps exact bounds in the key");
	}

	StorageImagesByData();
	RecordedViewWithoutHeapArm();
	CandidateOrder(program);
	MixedComputeTables(program);
	TablePositionsAtRunTime();
	FallbackBufferForms();
	FallbackOnce();
	ScalarSlotsPrepareLikeRunTime();
	TypedAccessesDoNotReadTheDescriptorFormat();
	RemovedBufferFieldsAreOnlyKeptWhereTheyAreKeyed();
	RemovedBufferFieldsDoNotChangeTheCode();

	{
		const auto plan = CandidatePlan(ShaderType::Compute);
		TableHeap heap;
		heap.kinds.push_back(TextureAt(TextureAddress(0), false));
		const auto live = Choose(plan, {}, &heap);
		const auto dense = Choose(plan, {});
		Check(live.ok && dense.ok && live.specialization == dense.specialization,
		      "the heap form is the variant with or without a live heap");
		if (live.ok && dense.ok) {
			const std::array<IR::ComputeVariantCandidate, 1> candidates {{{&dense.specialization, true}}};
			const IR::SrtRuntime runtime {.read_specialization_memory = ReadTable, .image_heap = &heap};
			auto snapshot = live.snapshot;
			Check(IR::ChooseComputeVariant(plan, candidates, 0u, snapshot, live.specialization, runtime,
			                               [](size_t) { return true; }).index == 0u,
			      "the one recipe of the program serves the dispatch");
		}
	}

	{
		const auto plan = CandidatePlan(ShaderType::Compute, 257u);
		TableHeap heap;
		heap.kinds.push_back(TextureAt(TextureAddress(0), false));
		const IR::SrtRuntime runtime {.read_specialization_memory = ReadTable, .image_heap = &heap};
		const auto recorded = Choose(CandidatePlan(ShaderType::Compute), {});
		const std::array<const IR::ResourceSpecialization*, 1> known {&recorded.specialization};
		IR::ResourceSnapshot snapshot;
		IR::ResourceSpecialization fallback;
		Check(IR::MaterializeFallbackResources(plan, runtime, snapshot, fallback, known) &&
		          !fallback.images.empty() && fallback.images.front().heap,
		      "a large table keeps the heap even if a dense layout was recorded");
	}

	{
		constexpr uint32_t HugeEntries = 300u;
		IR::ResourcePlan   huge_plan;
		huge_plan.stage                      = ShaderType::Compute;
		huge_plan.resource_tracking_complete = true;
		huge_plan.srt_plan_complete          = true;
		const auto immediate = [](std::span<const uint32_t> words) {
			IR::DescriptorSource source;
			source.dword_count = static_cast<uint32_t>(words.size());
			for (size_t index = 0; index < words.size(); ++index) source.dwords[index] = IR::Value(words[index]);
			return source;
		};
		const std::array<uint32_t, 2> table {static_cast<uint32_t>(TableAddress), static_cast<uint32_t>(TableAddress >> 32u)};
		const std::array<uint32_t, 4> sampler_words {0x80000012u, 0u, 0u, 0u};
		IR::DescriptorSource          chosen;
		chosen.dword_count         = 8u;
		chosen.indirect_descriptor = IR::DescriptorSource::IndirectDescriptor {
		    .table_maximum = HugeEntries - 1u,
		    .table_source  = 0u,
		    .table_offset  = 0u,
		    .table_stride  = 32u,
		    .table_scalar  = true,
		};
		huge_plan.descriptor_sources.push_back(immediate(table));
		huge_plan.descriptor_sources.push_back(std::move(chosen));
		huge_plan.descriptor_sources.push_back(immediate(sampler_words));
		IR::ImageResource image;
		image.resource_class = IR::ImageResourceClass::Sampled;
		image.read           = true;
		image.dimension      = Recompiler::Decoder::ImageDimension::Dim2D;
		image.source         = 1u;
		huge_plan.info.images.push_back(image);
		IR::SamplerResource sampler;
		sampler.source = 2u;
		huge_plan.info.samplers.push_back(sampler);
		huge_plan.info.sampled_pairs.push_back({.image = 0u, .sampler = 0u});
		IR::CompileSrtWalker(huge_plan);

		struct HugeHeap final: IR::ImageHeapSource {
			std::vector<IR::DescriptorValue> kinds {TextureAt(TextureAddress(0), false)};
			bool Acquire(const IR::ImageHeapRequest& req, IR::ImageHeapView& view) override {
				view.slots      = 0x300000000ull;
				view.slot_count = static_cast<uint32_t>(req.count);
				view.kinds      = kinds;
				return true;
			}
		} huge_heap;

		const auto tex = TextureAt(TextureAddress(0), false);
		const auto read_huge = [&](uint64_t address, std::span<uint32_t> values) {
			for (size_t i = 0; i < values.size(); ++i) {
				const auto at = address + i * 4u;
				if (at >= TableAddress && at < TableAddress + size_t {HugeEntries} * 32u) {
					values[i] = tex.dwords[((at - TableAddress) / 4u) % 8u];
				} else {
					values[i] = 0u;
				}
			}
			return true;
		};
		struct Reader {
			decltype(read_huge)* fn = nullptr;
		} reader {&read_huge};
		const auto read_cb = [](void* ctx, uint64_t address, std::span<uint32_t> values) {
			return (*static_cast<Reader*>(ctx)->fn)(address, values);
		};

		IR::ResourceSpecialization huge_known;
		huge_known.images.resize(1u + HugeEntries);
		huge_known.images[0].indirect_root = 0u;
		huge_known.images[0].dimension     = Recompiler::Decoder::ImageDimension::Dim2D;
		for (size_t i = 1; i < huge_known.images.size(); ++i) {
			huge_known.images[i].indirect_root = 0u;
			huge_known.images[i].dimension     = Recompiler::Decoder::ImageDimension::Dim2D;
		}
		const std::array<const IR::ResourceSpecialization*, 1> known_ptrs {&huge_known};
		const IR::SrtRuntime rt {.userdata = &reader, .read_specialization_memory = read_cb, .image_heap = &huge_heap};
		IR::ResourceSnapshot     fb_snap;
		IR::ResourceSpecialization fb_spec;
		Check(IR::MaterializeFallbackResources(huge_plan, rt, fb_snap, fb_spec, known_ptrs) && OnHeap(huge_plan, fb_spec),
		      "compute fallback stays on ImageHeap with a large recorded dense variant");

		auto unavailable = rt;
		unavailable.image_heap = nullptr;
		IR::ResourceSnapshot dense_snap;
		IR::ResourceSpecialization dense_spec;
		Check(IR::MaterializeFallbackResources(huge_plan, unavailable, dense_snap, dense_spec, known_ptrs) &&
		          dense_spec.images == fb_spec.images,
		      "compute fallback keeps the heap form when ImageHeap is unavailable");
	}

	{
		static constexpr uint64_t RecordBase = 0x200900000ull;
		static constexpr uint64_t RecordPtr  = 0x200901000ull;
		static constexpr uint64_t ElemBase   = 0x200910000ull;
		const auto run_record_fallback = [&](uint32_t elem_count, IR::ResourceSpecialization& out_spec) {
			IR::ResourcePlan rec_plan;
			rec_plan.stage                      = ShaderType::Compute;
			rec_plan.resource_tracking_complete = true;
			rec_plan.srt_plan_complete          = true;
			const auto immediate = [](std::span<const uint32_t> words) {
				IR::DescriptorSource source;
				source.dword_count = static_cast<uint32_t>(words.size());
				for (size_t index = 0; index < words.size(); ++index) source.dwords[index] = IR::Value(words[index]);
				return source;
			};
			const auto table_sharp = MakeSharp(RecordBase, 1u, 3u, 8u);
			const std::array<uint32_t, 4> sampler_words {0x80000012u, 0u, 0u, 0u};
			IR::DescriptorSource          chosen;
			chosen.dword_count         = 8u;
			chosen.indirect_descriptor = IR::DescriptorSource::IndirectDescriptor {
			    .pointer_table = IR::DescriptorSource::IndirectDescriptor::PointerTable {
			        .offset         = 0u,
			        .buffer         = true,
			        .element_stride = 32u,
			        .element_offset = 0u,
			    },
			    .table_source  = 0u,
			    .table_offset  = 0u,
			    .table_stride  = 8u,
			    .table_scalar  = true,
			};
			rec_plan.descriptor_sources.push_back(immediate(table_sharp));
			rec_plan.descriptor_sources.push_back(std::move(chosen));
			rec_plan.descriptor_sources.push_back(immediate(sampler_words));
			IR::ImageResource image;
			image.resource_class = IR::ImageResourceClass::Sampled;
			image.read           = true;
			image.dimension      = Recompiler::Decoder::ImageDimension::Dim2D;
			image.source         = 1u;
			rec_plan.info.images.push_back(image);
			IR::SamplerResource sampler;
			sampler.source = 2u;
			rec_plan.info.samplers.push_back(sampler);
			rec_plan.info.sampled_pairs.push_back({.image = 0u, .sampler = 0u});
			IR::CompileSrtWalker(rec_plan);

			const auto elem_sharp = MakeSharp(ElemBase, elem_count, 3u, 32u);
			struct Mem {
				Sharp    elem;
				uint32_t count = 0;
			} mem {elem_sharp, elem_count};
			const auto read_cb = [](void* ctx, uint64_t address, std::span<uint32_t> values) {
				const auto* m = static_cast<const Mem*>(ctx);
				for (size_t i = 0; i < values.size(); ++i) {
					const auto at = address + i * 4u;
					if (at == RecordBase) {
						values[i] = static_cast<uint32_t>(RecordPtr);
					} else if (at == RecordBase + 4u) {
						values[i] = static_cast<uint32_t>(RecordPtr >> 32u);
					} else if (at >= RecordPtr && at < RecordPtr + 16u) {
						values[i] = m->elem[(at - RecordPtr) / 4u];
					} else if (at >= ElemBase && at < ElemBase + size_t {m->count} * 32u) {
						const auto elem = static_cast<uint32_t>((at - ElemBase) / 32u);
						const auto tex  = TextureAt(TextureAddress(elem), false);
						values[i] = tex.dwords[((at - ElemBase) / 4u) % 8u];
					} else {
						values[i] = 0u;
					}
				}
				return true;
			};
			struct RecordHeap final: IR::ImageHeapSource {
				std::vector<IR::DescriptorValue> kinds {TextureAt(TextureAddress(0), false)};
				bool Acquire(const IR::ImageHeapRequest&, IR::ImageHeapView&) override { return false; }
				bool AcquireList(const IR::ImageHeapList& req, IR::ImageHeapView& view) override {
					view.slots      = 0x500000000ull;
					view.slot_count = static_cast<uint32_t>(req.values.size());
					view.kinds      = kinds;
					return true;
				}
			} record_heap;
			const IR::SrtRuntime rt {.userdata = &mem, .read_specialization_memory = read_cb, .image_heap = &record_heap};
			IR::ResourceSnapshot snap;
			return IR::MaterializeFallbackResources(rec_plan, rt, snap, out_spec);
		};

		IR::ResourceSpecialization large_spec;
		Check(run_record_fallback(257u, large_spec) && large_spec.images.size() == 2u &&
		          large_spec.images[0].heap && large_spec.images[1].heap,
		      "record-table compute fallback above 256 elements stays on ImageHeap");

		IR::ResourceSpecialization small_spec;
		Check(run_record_fallback(2u, small_spec) && !small_spec.images[0].heap && small_spec.images.size() > 2u,
		      "record-table compute fallback within 256 elements still spills to dense slots");
	}

	{
		constexpr uint64_t ArrayTableBase = 0x200a00000ull;
		IR::ResourcePlan   array_plan;
		array_plan.stage                      = ShaderType::Compute;
		array_plan.resource_tracking_complete = true;
		array_plan.srt_plan_complete          = true;
		const auto immediate = [](std::span<const uint32_t> words) {
			IR::DescriptorSource source;
			source.dword_count = static_cast<uint32_t>(words.size());
			for (size_t index = 0; index < words.size(); ++index) source.dwords[index] = IR::Value(words[index]);
			return source;
		};
		const auto table_sharp = MakeSharp(ArrayTableBase, 0x200000u, 3u, 0u);
		const std::array<uint32_t, 4> sampler_words {0x80000012u, 0u, 0u, 0u};
		array_plan.descriptor_sources.push_back(immediate(table_sharp));
		array_plan.descriptor_sources.push_back(immediate(sampler_words));

		struct RootKind {
			Recompiler::Decoder::ImageDimension dim;
			Prospero::TextureNumericClass       num;
		};
		const std::array<RootKind, 4> root_kinds {{
		    {Recompiler::Decoder::ImageDimension::Dim2DArray, Prospero::TextureNumericClass::Float},
		    {Recompiler::Decoder::ImageDimension::Dim2D, Prospero::TextureNumericClass::Float},
		    {Recompiler::Decoder::ImageDimension::Dim3D, Prospero::TextureNumericClass::Float},
		    {Recompiler::Decoder::ImageDimension::Dim1D, Prospero::TextureNumericClass::Float},
		}};
		for (uint32_t i = 0; i < 4u; ++i) {
			IR::DescriptorSource arr;
			arr.dword_count = 8u;
			arr.indirect_descriptor = IR::DescriptorSource::IndirectDescriptor {
			    .table_source = 0u, .table_mask = 0x1fffe0u, .table_array = true};
			const uint32_t src_idx = static_cast<uint32_t>(array_plan.descriptor_sources.size());
			array_plan.descriptor_sources.push_back(std::move(arr));
			IR::ImageResource img;
			img.source         = src_idx;
			img.resource_class = IR::ImageResourceClass::Sampled;
			img.read           = true;
			img.dimension      = root_kinds[i].dim;
			img.numeric_class  = root_kinds[i].num;
			array_plan.info.images.push_back(img);
			IR::SamplerResource smp;
			smp.source = 1u;
			array_plan.info.samplers.push_back(smp);
			array_plan.info.sampled_pairs.push_back({.image = i, .sampler = i});
		}
		IR::CompileSrtWalker(array_plan);

		const auto make_dim_tex = [](uint32_t entry, uint32_t dim_type, bool integer) {
			auto tex      = TextureAt(TextureAddress(entry), integer);
			tex.dwords[3] = SwizzleXyzw | (dim_type << 28u);
			return tex;
		};
		const std::array<IR::DescriptorValue, 4> exemplars {
		    make_dim_tex(0u, 13u, false),
		    make_dim_tex(1u, 9u, false),
		    make_dim_tex(2u, 10u, false),
		    make_dim_tex(3u, 8u, false),
		};

		struct ArrayMem {
			uint32_t                             entries = 0;
			std::array<IR::DescriptorValue, 4>   exemplars;
		};
		const auto read_array = [](void* ctx, uint64_t address, std::span<uint32_t> values) {
			const auto* m = static_cast<const ArrayMem*>(ctx);
			for (size_t i = 0; i < values.size(); ++i) {
				const auto at = address + i * 4u;
				if (at >= ArrayTableBase && at < ArrayTableBase + size_t {m->entries} * 32u) {
					const auto entry = static_cast<uint32_t>((at - ArrayTableBase) / 32u);
					const auto tex   = entry < 4u ? m->exemplars[entry] : TextureAt(TextureAddress(entry), false);
					values[i]        = tex.dwords[((at - ArrayTableBase) / 4u) % 8u];
				} else {
					values[i] = 0u;
				}
			}
			return true;
		};

		struct ArrayHeap final: IR::ImageHeapSource {
			std::array<IR::DescriptorValue, 4> exemplars;
			std::array<IR::DescriptorValue, 4> kinds;
			bool available = true;
			bool Acquire(const IR::ImageHeapRequest& req, IR::ImageHeapView& view) override {
				if (!available) return false;
				view.slots      = 0x600000000ull;
				view.slot_count = static_cast<uint32_t>(req.count);
				for (size_t i = 0; i < 4u; ++i) {
					const auto dim = i == 0u ? Recompiler::Decoder::ImageDimension::Dim2DArray
					               : i == 2u ? Recompiler::Decoder::ImageDimension::Dim3D
					               : i == 3u ? Recompiler::Decoder::ImageDimension::Dim1D
					                         : Recompiler::Decoder::ImageDimension::Dim2D;
					if (req.root->dimension == dim) {
						kinds[i]   = exemplars[i];
						view.kinds = std::span<const IR::DescriptorValue>(&kinds[i], 1u);
						return true;
					}
				}
				return false;
			}
			bool AcquireList(const IR::ImageHeapList& req, IR::ImageHeapView& view) override {
				view.slots      = 0x600000000ull;
				view.slot_count = static_cast<uint32_t>(req.table != nullptr ? req.table->slots.size() : req.values.size());
				kinds[0]        = exemplars[0];
				view.kinds      = std::span<const IR::DescriptorValue>(&kinds[0], 1u);
				return true;
			}
		} array_heap;
		array_heap.exemplars = exemplars;

		ArrayMem huge_mem {32769u, exemplars};
		const IR::SrtRuntime huge_rt {.userdata = &huge_mem, .read_specialization_memory = read_array, .image_heap = &array_heap};
		IR::ResourceSnapshot     huge_snap;
		IR::ResourceSpecialization huge_spec;
		const bool huge_ok = IR::MaterializeFallbackResources(array_plan, huge_rt, huge_snap, huge_spec);
		const bool all_heap = huge_ok && huge_spec.images.size() >= 4u &&
		    std::ranges::all_of(std::span(huge_spec.images).first(4u), [](const auto& img) {
			    return img.heap && img.table_capacity == 0u;
		    });
		Check(all_heap, "table_array compute fallback keeps ImageHeap when table bindings exceed MaxSampledImages");

		array_heap.available = false;
		IR::ResourceSnapshot refused_snap;
		IR::ResourceSpecialization refused_spec;
		Check(!IR::MaterializeFallbackResources(array_plan, huge_rt, refused_snap, refused_spec),
		      "oversized table fallback fails when the heap refuses and fixed bindings still exceed the budget");
		array_heap.available = true;

		ArrayMem small_mem {4u, exemplars};
		const IR::SrtRuntime small_rt {.userdata = &small_mem, .read_specialization_memory = read_array, .image_heap = &array_heap};
		IR::ResourceSpecialization recorded_huge;
		recorded_huge.images.resize(4u);
		for (uint32_t i = 0; i < 4u; ++i) {
			recorded_huge.images[i].dimension      = root_kinds[i].dim;
			recorded_huge.images[i].numeric_class  = root_kinds[i].num;
			recorded_huge.images[i].table          = 0u;
			recorded_huge.images[i].table_capacity = 65536u;
		}
		const std::array<const IR::ResourceSpecialization*, 1> recorded_ptrs {&recorded_huge};
		IR::ResourceSnapshot     small_snap;
		IR::ResourceSpecialization small_spec;
		const bool small_ok = IR::MaterializeFallbackResources(array_plan, small_rt, small_snap, small_spec, recorded_ptrs);
		Check(small_ok && huge_ok && small_spec.images == huge_spec.images && OnHeap(array_plan, small_spec),
		      "table_array compute fallback ignores a recorded table capacity and keeps the heap form");
		{
			IR::ResourcePlan empty_heap_plan;
			empty_heap_plan.stage                      = ShaderType::Pixel;
			empty_heap_plan.resource_tracking_complete = true;
			empty_heap_plan.srt_plan_complete          = true;
			const auto immediate = [](std::span<const uint32_t> words) {
				IR::DescriptorSource source;
				source.dword_count = static_cast<uint32_t>(words.size());
				for (size_t index = 0; index < words.size(); ++index) source.dwords[index] = IR::Value(words[index]);
				return source;
			};
			const auto empty_sharp = MakeSharp(TableAddress, 0u, 3u, 32u);
			const std::array<uint32_t, 4> sampler_words {0x80000012u, 0u, 0u, 0u};
			IR::DescriptorSource          chosen;
			chosen.dword_count         = 8u;
			chosen.indirect_descriptor = IR::DescriptorSource::IndirectDescriptor {
			    .table_maximum = 7u,
			    .table_source  = 0u,
			    .table_offset  = 0u,
			    .table_stride  = 32u,
			    .table_scalar  = true,
			};
			empty_heap_plan.descriptor_sources.push_back(immediate(empty_sharp));
			empty_heap_plan.descriptor_sources.push_back(std::move(chosen));
			empty_heap_plan.descriptor_sources.push_back(immediate(sampler_words));
			IR::ImageResource image;
			image.source         = 1u;
			image.resource_class = IR::ImageResourceClass::Sampled;
			image.read           = true;
			image.dimension      = Recompiler::Decoder::ImageDimension::Dim2D;
			empty_heap_plan.info.images.push_back(image);
			IR::SamplerResource sampler;
			sampler.source = 2u;
			empty_heap_plan.info.samplers.push_back(sampler);
			empty_heap_plan.info.sampled_pairs.push_back({.image = 0u, .sampler = 0u});
			IR::CompileSrtWalker(empty_heap_plan);

			struct NullOnlyHeap final: IR::ImageHeapSource {
				uint32_t acquisitions = 0;
				bool Acquire(const IR::ImageHeapRequest&, IR::ImageHeapView&) override {
					++acquisitions;
					return false;
				}
				bool NullSlots(IR::ImageHeapView& result) override {
					result = {.slots = 0x700000000ull, .slot_count = 1u, .kinds = {}};
					return true;
				}
			} null_only_heap;

			IR::ResourceSpecialization generic;
			const IR::SrtRuntime rt {.read_specialization_memory = ReadTable, .image_heap = &null_only_heap};
			IR::ResourceSnapshot     snap;
			IR::ResourceSpecialization live;
			Check(IR::GenericGraphicsShape(empty_heap_plan, generic) &&
			          IR::MaterializeGenericGraphics(empty_heap_plan, rt, snap, live, generic) &&
			          live == generic && live.images[0].heap && null_only_heap.acquisitions == 0u,
			      "generic graphics binds an empty heap without acquiring a live table");
			Check(snap.flattened_srt == std::vector<uint32_t> {1u, 0u, 7u},
			      "empty heap binds the shared null translation buffer");

			IR::ResourcePlan selector_plan;
			selector_plan.stage                      = empty_heap_plan.stage;
			selector_plan.resource_tracking_complete = true;
			selector_plan.srt_plan_complete          = true;
			selector_plan.descriptor_sources         = empty_heap_plan.descriptor_sources;
			selector_plan.info                       = empty_heap_plan.info;
			auto& selector = *selector_plan.descriptor_sources[1].indirect_descriptor;
			selector.table_scalar = false;
			selector.selector = IR::DescriptorSource::IndirectDescriptor::SelectorRead {.source = 3u, .stride = 4u};
			selector_plan.descriptor_sources.push_back(immediate(MakeSharp(TableAddress, 1u, 3u, 4u)));
			selector_plan.control_flow = {{.condition = IR::Value(0u), .successors = {1u, 2u}}, {.images = {0u}}, {}};
			IR::CompileSrtWalker(selector_plan);
			Check(IR::GenericGraphicsShape(selector_plan, generic) &&
			          IR::MaterializeGenericGraphics(selector_plan, {}, snap, live, generic) && live == generic,
			      "inactive selector keeps the prepared image layout");

			constexpr uint64_t NullTable = 0x200100000ull;
			const auto selection = [&](IR::ResourcePlan& plan, const Sharp& table,
			                           const Sharp& keys) {
				plan.stage                      = selector_plan.stage;
				plan.resource_tracking_complete = true;
				plan.srt_plan_complete          = true;
				plan.descriptor_sources         = selector_plan.descriptor_sources;
				plan.info                       = selector_plan.info;
				plan.selector_groups.assign(plan.descriptor_sources.size(), UINT32_MAX);
				plan.selector_groups[1] = 0u;
				plan.selector_keys.resize(1u);
				plan.descriptor_sources[0] = immediate(table);
				plan.descriptor_sources[3] = immediate(keys);
				IR::CompileSrtWalker(plan);
			};
			const IR::SrtRuntime table_rt {.read_specialization_memory = ReadTable};
			const auto           idle_binds = [&](const IR::ResourcePlan& plan, IR::ResourceSpecialization& shape) {
				IR::ResourceSnapshot       snap;
				IR::ResourceSpecialization bound;
				return IR::GenericGraphicsShape(plan, shape) && IR::MaterializeGenericGraphics(plan, table_rt, snap, bound, shape) &&
				       bound == shape && shape.images.size() == 4u && shape.images[0].indirect_search_iterations != 0u &&
				       snap.flattened_srt[shape.images[0].indirect_mapping_offset] == 0u &&
				       std::ranges::all_of(snap.images, [](const IR::DescriptorValue& value) { return IR::ImageDescriptorIsNull(value); });
			};
			IR::ResourcePlan           null_plan;
			IR::ResourceSpecialization null_generic;
			selection(null_plan, MakeSharp(NullTable, 8u, 3u, 32u), MakeSharp(NullTable, 4u, 3u, 4u));
			Check(idle_binds(null_plan, null_generic),
			      "an active selection whose candidates are all null binds the prepared selector form with no key");
			IR::ResourcePlan           keyless_plan;
			IR::ResourceSpecialization keyless_generic;
			selection(keyless_plan, MakeSharp(NullTable, 8u, 3u, 32u), MakeSharp(NullTable, 0u, 3u, 4u));
			Check(idle_binds(keyless_plan, keyless_generic),
			      "an active selection that reads no key binds the prepared selector form with no key");

			FillTable({TextureAddress(0), TextureAddress(1), TextureAddress(2), TextureAddress(3), TextureAddress(4),
			           TextureAddress(5)},
			          {false, false, false, false, false, false});
			IR::ResourcePlan typed_plan;
			selection(typed_plan, MakeSharp(TableAddress, TableEntries, 3u, 32u), MakeSharp(NullTable, 4u, 3u, 4u));
			IR::ResourceSnapshot       typed_snap;
			IR::ResourceSpecialization typed_live;
			Check(IR::MaterializeGenericGraphics(typed_plan, table_rt, typed_snap, typed_live, null_generic) &&
			          typed_snap.flattened_srt[null_generic.images[0].indirect_mapping_offset] == 1u &&
			          typed_snap.images[0].dwords[0] == TextureAddress(0),
			      "an active selection with a typed candidate keeps its key mapping");

			IR::ResourcePlan direct_plan;
			const auto texture = TextureAt(TextureAddress(0), true);
			image.source = 0u;
			direct_plan.info.images.push_back(image);
			direct_plan.descriptor_sources.push_back(immediate(texture.dwords));
			IR::ResourceSnapshot direct {.images = {texture}};
			Check(IR::SpecializeDirectResources(direct_plan, direct, live) &&
			          live.images[0].numeric_class == Prospero::TextureNumericClass::Uint,
			      "direct image specialization derives the type after binding inactive views");
		}
	}

	{
		IR::ResourcePlan ps_plan;
		ps_plan.stage                      = ShaderType::Pixel;
		ps_plan.resource_tracking_complete = true;
		ps_plan.srt_plan_complete          = true;
		ps_plan.descriptor_sources.emplace_back();
		auto& buf     = ps_plan.info.buffers.emplace_back();
		buf.source    = 0;
		buf.formatted = true;
		ps_plan.buffer_vector_access.push_back(1);
		IR::MemoryInfo mem {};
		mem.kind        = IR::ResourceKind::Buffer;
		mem.resource    = 0;
		mem.formatted   = true;
		mem.data_bits   = 32;
		mem.data_dwords = 4;
		ps_plan.memory_info.push_back(mem);
		IR::ResourceSpecialization ps_shape;
		Check(IR::GenericGraphicsShape(ps_plan, ps_shape) && !ps_shape.buffers.empty(),
		      "generic pixel shape built for empty formatted buffer binding test");

		IR::ResourceSnapshot empty_snap;
		empty_snap.buffers.push_back({.dword_count = 4});
		IR::ResourceSpecialization empty_live;
		auto&                      empty_buf = empty_live.buffers.emplace_back();
		empty_buf.packed_stride              = 0u;
		empty_buf.zero_stride_oob            = true;
		empty_buf.scalar_empty               = true;
		empty_buf.descriptor_format          = Prospero::BufferFormat::kInvalid;
		empty_buf.descriptor_swizzle         = DstSel(0, 0, 0, 0);
		Check(IR::BindGenericGraphics(ps_plan, empty_snap, empty_live, ps_shape),
		      "generic graphics binds empty buffer without stalling on buffer-stride");
	}

	{
		const auto           translated = Translate();
		IR::ResourceSnapshot snapshot;
		snapshot.buffers.resize(2);
		snapshot.buffers[0] = {.dword_count = 4};
		const auto out_sharp = MakeSharp(TargetAddress, Records, 3u, 4u);
		snapshot.buffers[1].dword_count = 4;
		std::copy(out_sharp.begin(), out_sharp.end(), snapshot.buffers[1].dwords.begin());

		IR::ResourceSpecialization empty_live;
		empty_live.buffers.resize(2);
		empty_live.buffers[0].packed_stride     = 0u;
		empty_live.buffers[0].zero_stride_oob   = true;
		empty_live.buffers[0].scalar_empty      = true;
		empty_live.buffers[1].packed_stride     = 4u | IR::ExactBufferBounds;
		empty_live.buffers[1].descriptor_format = Prospero::BufferFormat::k32UInt;
		empty_live.buffers[1].descriptor_swizzle = SwizzleXyzw;

		IR::ResourceSpecialization populated_target = empty_live;
		populated_target.buffers[0].packed_stride   = IR::RuntimeBufferStride | 4u | IR::ExactBufferBounds;
		populated_target.buffers[0].zero_stride_oob = false;
		populated_target.buffers[0].scalar_empty    = false;
		Check(IR::AlignResources(translated.plan, snapshot, empty_live, populated_target, nullptr),
		      "CompatibleComputeBuffer lets populated runtime-stride variant serve empty buffer");

		IR::ResourceSnapshot populated_snap = snapshot;
		const auto in_sharp = MakeSharp(SourceAddress, Records, 3u, 8u);
		std::copy(in_sharp.begin(), in_sharp.end(), populated_snap.buffers[0].dwords.begin());
		IR::ResourceSpecialization mismatched = populated_target;
		mismatched.buffers[0].packed_stride   = 8u | IR::ExactBufferBounds;
		mismatched.buffers[0].zero_stride_oob = false;
		mismatched.buffers[0].scalar_empty    = false;
		IR::ResourceSpecialization baked_target = populated_target;
		baked_target.buffers[0].packed_stride   = 4u | IR::ExactBufferBounds;
		Check(!IR::AlignResources(translated.plan, populated_snap, mismatched, baked_target, nullptr),
		      "CompatibleComputeBuffer still rejects mismatched non-empty baked strides");
		ShaderVertexInputInfo direct_a {};
		direct_a.logical_stage    = ShaderType::Vertex;
		direct_a.indirect_draw    = false;
		direct_a.indirect_offsets = {.vertex = 0, .instance = 0};
		ShaderVertexInputInfo direct_b = direct_a;
		direct_b.indirect_offsets      = {.vertex = 4, .instance = 7};
		std::vector<uint32_t> key_a;
		std::vector<uint32_t> key_b;
		BuildStageStaticKey(direct_a, key_a);
		BuildStageStaticKey(direct_b, key_b);
		Check(key_a != key_b, "direct vertex static key keeps indirect_offsets because its module also serves indirect draws");

		std::vector<uint32_t> key_indirect;
		ShaderVertexInputInfo indirect_b = direct_b;
		indirect_b.indirect_draw         = true;
		BuildStageStaticKey(indirect_b, key_indirect);
		Check(key_b == key_indirect, "vertex static key leaves the indirect flag to the draw words");

		direct_a.indirect_draw = true;
		direct_b.indirect_draw = true;
		BuildStageStaticKey(direct_a, key_a);
		BuildStageStaticKey(direct_b, key_b);
		Check(key_a != key_b, "indirect vertex static key distinguishes indirect_offsets");

		ShaderPixelInputInfo pixel_a {};
		pixel_a.ps_front_face          = false;
		pixel_a.ps_front_face_all_bits = false;
		pixel_a.input_num              = 0;
		pixel_a.parameter_mode         = ShaderPixelParameterMode::FirstVertex;
		ShaderPixelInputInfo pixel_b   = pixel_a;
		pixel_b.ps_front_face_all_bits = true;
		pixel_b.parameter_mode         = ShaderPixelParameterMode::Rectangle;
		BuildStageStaticKey(pixel_a, key_a);
		BuildStageStaticKey(pixel_b, key_b);
		Check(key_a == key_b, "pixel static key ignores inactive front-face-all-bits and parameter-mode");

		pixel_a.ps_front_face = true;
		pixel_b.ps_front_face = true;
		BuildStageStaticKey(pixel_a, key_a);
		BuildStageStaticKey(pixel_b, key_b);
		Check(key_a != key_b, "pixel static key keeps front-face-all-bits when front-face is enabled");

		pixel_b.ps_front_face_all_bits = false;
		pixel_a.input_num              = 1;
		pixel_b.input_num              = 1;
		BuildStageStaticKey(pixel_a, key_a);
		BuildStageStaticKey(pixel_b, key_b);
		Check(key_a == key_b, "pixel static key leaves a rectangle parameter_mode without aliased inputs to the draw words");

		pixel_a.input_num                = 2;
		pixel_b.input_num                = 2;
		pixel_a.interpolator_settings[1] = 0x400u;
		pixel_b.interpolator_settings[1] = 0x400u;
		BuildStageStaticKey(pixel_a, key_a);
		BuildStageStaticKey(pixel_b, key_b);
		Check(key_a != key_b, "pixel static key keeps a rectangle parameter_mode when inputs alias");
	}

	StorageArrayBankCovers2D();
	ComputeHeapPrecedesSelection();
	UintSelectionVariantSynthesized();
	RuntimeBufferWritesKeepResourcePlan();
	RuntimeBufferAddressWritesTrackedByInstruction();
	ComputeSelectionForm();
	ComputeSelectionMatchesRunTime();
	PaddingMatchesRunTime();
	ComputeSelectionWordsMatchRunTime();
	GenericSamplerFailure();
	std::printf("variant key coverage: %u of %zu requests are the prepared variant\n", covered, bound.size());
	if (g_failures != 0) {
		std::fprintf(stderr, "%d check(s) failed\n", g_failures);
		return 1;
	}
	std::printf("kyty_shim_variant_key_coverage: ok\n");
	return 0;
}
