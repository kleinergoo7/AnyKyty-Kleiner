#include "graphics/host_gpu/renderer/pipeline/pipelineManifest.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineShaderOptions.h"
#include "graphics/shader/recompiler/ShaderRecompiler.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "kytyShaderStoreStamp.h"

#include <fmt/format.h>
#include <magic_enum.hpp>
#include <algorithm>
#include <atomic>
#include <thread>
#include <bit>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <map>
#include <numeric>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include <zstd.h>

using namespace Libs::Graphics;
namespace Recompiler = Libs::Graphics::ShaderRecompiler;
namespace IR         = Recompiler::IR;
using Spec           = IR::ResourceSpecialization;

int RunShaderDryRun(int argc, char** argv, std::span<const uint8_t> manifest_bytes,
                    const std::unordered_map<uint64_t, std::vector<uint32_t>>& code);
int RunPrepareCoverage(int argc, char** argv);
bool SelfTestPrepareCoverage();
int RunKeyCensus(int argc, char** argv);

namespace {

std::vector<uint8_t> ReadAll(const char* path) {
	std::ifstream in(path, std::ios::binary | std::ios::ate);
	const auto size = in.tellg();
	if (size <= 0 || !in.seekg(0)) return {};
	std::vector<uint8_t> bytes(static_cast<size_t>(size));
	if (!in.read(reinterpret_cast<char*>(bytes.data()), size)) return {};
	return bytes;
}

std::unordered_map<uint64_t, std::vector<uint32_t>> ReadStore(const std::vector<uint8_t>& store) {
	std::unordered_map<uint64_t, std::vector<uint32_t>> code;
	for (size_t at = 8; at + 16 <= store.size();) {
		uint64_t digest = 0;
		uint32_t words  = 0;
		uint32_t packed = 0;
		std::memcpy(&digest, store.data() + at, 8);
		std::memcpy(&words, store.data() + at + 8, 4);
		std::memcpy(&packed, store.data() + at + 12, 4);
		at += 16;
		if (at + packed > store.size()) break;
		if (ZSTD_getFrameContentSize(store.data() + at, packed) != words * 4ull) break;
		std::vector<uint32_t> text(words);
		if (ZSTD_decompress(text.data(), words * 4ull, store.data() + at, packed) == words * 4ull)
			code.emplace(digest, std::move(text));
		at += packed;
	}
	return code;
}

constexpr uint32_t UserTagBase   = 0x08000000u;
constexpr uint32_t MemoryTagBase = 0x10000000u;
constexpr uint32_t TagStep       = 0x10000u;
constexpr uint32_t RuntimeTableDescriptors = 262144u;
constexpr uint64_t RegionLow     = 0x01000100ull;
constexpr uint64_t ImageArena    = 0x0000700000000000ull;

using Words = std::array<uint32_t, 8>;

bool g_trace = std::getenv("BENCH_TRACE") != nullptr;

struct Table {
	uint64_t           base  = 0;
	uint64_t           first = 0;
	uint64_t           step  = 32;
	std::vector<Words> entries;
};

struct Guest {
	std::unordered_map<uint64_t, uint32_t> words;
	std::unordered_map<uint32_t, uint64_t> tags;
	std::unordered_map<uint64_t, Table>    tables;
	std::unordered_set<uint32_t>           dereferenced;
	uint32_t                               tag_count = 0;
	uint32_t                               regions   = 0;
	uint64_t                               images    = 0;

	void NoteRead(uint64_t address) {
		if (address >= MemoryTagBase && address < 0x100000000ull) {
			const auto tag = static_cast<uint32_t>(MemoryTagBase + (address - MemoryTagBase) / TagStep * TagStep);
			if (tags.contains(tag)) dereferenced.insert(tag);
		} else if (address >= UserTagBase && address < UserTagBase + 64ull * TagStep) {
			dereferenced.insert(static_cast<uint32_t>(UserTagBase + (address - UserTagBase) / TagStep * TagStep));
		}
	}

	[[nodiscard]] std::optional<uint32_t> TableWord(uint64_t address) const {
		const auto found = tables.find(address >> 32u);
		if (found == tables.end()) return std::nullopt;
		const auto& table = found->second;
		if (address < table.base + table.first) return std::nullopt;
		const auto offset = address - table.base - table.first;
		const auto entry  = offset / table.step;
		const auto word   = (offset % table.step) / 4u;
		if (entry >= table.entries.size() || word >= 8u) {
			if (g_trace)
				std::fprintf(stderr, "table miss %llx entry %llu of %zu word %llu step %llu\n", static_cast<unsigned long long>(address),
				             static_cast<unsigned long long>(entry), table.entries.size(), static_cast<unsigned long long>(word),
				             static_cast<unsigned long long>(table.step));
			return 0u;
		}
		return table.entries[entry][word];
	}
	uint32_t Load(uint64_t address) {
		NoteRead(address);
		if (const auto word = TableWord(address)) return *word;
		if (const auto found = words.find(address); found != words.end()) return found->second;
		const auto tag = MemoryTagBase + tag_count++ * TagStep;
		words.emplace(address, tag);
		tags.emplace(tag, address);
		return tag;
	}
	[[nodiscard]] uint32_t Peek(uint64_t address) const {
		if (const auto word = TableWord(address)) return *word;
		const auto found = words.find(address);
		return found != words.end() ? found->second : 0u;
	}
	void     Store(uint64_t address, uint32_t value) { words[address] = value; }
	uint64_t Allocate(uint64_t) { return (uint64_t {0x40u + regions++} << 32u) | RegionLow; }
	uint64_t Image() { return ImageArena + images++ * 0x1000u; }
};

thread_local Guest* t_guest = nullptr;

IR::SrtWalkerPage WalkerPage(uint64_t, bool, const uint8_t*&) {
	return IR::SrtWalkerPage::PerLoad;
}

bool g_list  = std::getenv("BENCH_LIST") != nullptr;
bool g_spirv_all = std::getenv("BENCH_SPIRV_ALL") != nullptr;
bool g_fallback_largest = std::getenv("BENCH_FALLBACK_LARGEST") != nullptr;
uint32_t g_heap_candidates = 0;

bool WalkerRead(uint64_t address, uint32_t& value, bool, const uint8_t*) {
	if (t_guest == nullptr) return false;
	if (g_trace) std::fprintf(stderr, "read %llx\n", static_cast<unsigned long long>(address));
	const auto aligned = address & ~uint64_t {3};
	const auto shift   = static_cast<uint32_t>(address & 3u) * 8u;
	value = shift == 0 ? t_guest->Load(aligned)
	                   : (t_guest->Load(aligned) >> shift) | (t_guest->Load(aligned + 4u) << (32u - shift));
	return true;
}

bool ReadGuest(void*, uint64_t address, std::span<uint32_t> values) {
	if (t_guest == nullptr) return false;
	if (g_trace) std::fprintf(stderr, "table read %llx words %zu\n", static_cast<unsigned long long>(address), values.size());
	for (size_t i = 0; i < values.size(); ++i) values[i] = t_guest->Peek(address + i * 4u);
	return true;
}

enum class HeapMode : uint8_t { Accept, Refuse };

class FakeHeap final: public IR::ImageHeapSource {
public:
	HeapMode                                mode     = HeapMode::Accept;
	std::optional<std::vector<const IR::ImageResource*>> scalar_roots;
	std::optional<std::vector<IR::ImageResource>>        table_profiles;

	static bool SameRoot(const IR::ImageResource& root, const IR::ImageResource& request) {
		auto profile         = request;
		profile.skip_degamma = root.skip_degamma;
		return profile == root;
	}
	static bool SameProfile(const IR::ImageResource& a, const IR::ImageResource& b) {
		return a.dimension == b.dimension && a.cube == b.cube && a.depth_compare == b.depth_compare && a.r128 == b.r128 &&
		       a.mip_mode == b.mip_mode && a.sample_access_only == b.sample_access_only &&
		       a.unfiltered_access_only == b.unfiltered_access_only;
	}
	[[nodiscard]] bool Accepts(const IR::ImageHeapRequest& request) const {
		if (mode == HeapMode::Refuse) return false;
		if (request.table) {
			return !table_profiles || std::ranges::any_of(*table_profiles, [&](const auto& profile) {
				return SameProfile(profile, *request.root);
			});
		}
		return !scalar_roots || std::ranges::any_of(*scalar_roots, [&](const IR::ImageResource* root) {
			return root == request.root || SameRoot(*root, *request.root);
		});
	}
	uint32_t acquired = 0;
	uint32_t refused  = 0;

	bool Acquire(const IR::ImageHeapRequest& request, IR::ImageHeapView& view) override {
		if (g_trace && request.root != nullptr)
			std::fprintf(stderr, "heap request table %d dimension %d cube %d accepts %d\n", request.table ? 1 : 0,
			             static_cast<int>(request.root->dimension), request.root->cube ? 1 : 0, Accepts(request) ? 1 : 0);
		if (request.root == nullptr || !Accepts(request) || request.step == 0u || request.count == 0u) {
			++refused;
			return false;
		}
		auto& kinds = m_kinds.emplace_back();
		std::vector<uint32_t> seen;
		for (uint64_t entry = 0; entry < request.count; ++entry) {
			IR::DescriptorValue value {.dword_count = 8u};
			const auto at = request.base + request.first + entry * request.step;
			for (uint32_t word = 0; word < 8u; ++word) value.dwords[word] = t_guest->Peek(at + word * 4u);
			if (std::ranges::all_of(value.dwords, [](uint32_t word) { return word == 0u; })) continue;
			const auto kind = request.table ? IR::ImageTableHeapKind(*request.root, value) : IR::ImageHeapKind(*request.root, value);
			if (kind == 0u) continue;
			const auto known = std::ranges::find(seen, kind);
			if (known != seen.end()) {
				auto& exemplar = kinds[static_cast<size_t>(known - seen.begin())];
				if (request.table && !IR::ImageTableHeapExemplar(*request.root, exemplar) &&
				    IR::ImageTableHeapExemplar(*request.root, value))
					exemplar = value;
				continue;
			}
			seen.push_back(kind);
			kinds.push_back(value);
		}
		++acquired;
		if (g_trace)
			std::fprintf(stderr, "heap table %d dimension %d cube %d count %llu kinds %zu\n", request.table ? 1 : 0,
			             static_cast<int>(request.root->dimension), request.root->cube ? 1 : 0,
			             static_cast<unsigned long long>(request.count), kinds.size());
		view.slots      = 0x0000006000000000ull + acquired * 0x100000ull;
		view.slot_count = static_cast<uint32_t>(request.size / 4u);
		view.kinds      = kinds;
		return true;
	}
	bool AcquireList(const IR::ImageHeapList& list, IR::ImageHeapView& view) override {
		if (mode == HeapMode::Refuse || list.root == nullptr || list.table != nullptr || list.fixed_kinds.empty()) return false;
		++acquired;
		view.slots      = 0x0000006000000000ull + acquired * 0x100000ull;
		view.slot_count = static_cast<uint32_t>(list.values.size() + 1u);
		return true;
	}
	bool NullSlots(IR::ImageHeapView& view) override {
		view = {.slots = 0x0000005f00000000ull, .slot_count = 1u};
		return true;
	}
	void Reset() { m_kinds.clear(); }

private:
	std::deque<std::vector<IR::DescriptorValue>> m_kinds;
};

struct GroupKey {
	uint64_t              program   = 0;
	uint32_t              user_data = 0;
	std::vector<uint32_t> static_state;
	bool                  runtime_buffers  = false;
	bool                  runtime_samplers = false;
	std::vector<uint32_t> function_code;
	bool                  operator<(const GroupKey& other) const {
		return std::tie(program, user_data, static_state, runtime_buffers, runtime_samplers, function_code) <
		       std::tie(other.program, other.user_data, other.static_state, other.runtime_buffers, other.runtime_samplers,
		                other.function_code);
	}
};

uint64_t Fnv(std::span<const uint8_t> bytes) {
	uint64_t hash = 0xcbf29ce484222325ull;
	for (const auto byte: bytes) hash = (hash ^ byte) * 0x100000001b3ull;
	return hash;
}

struct Group {
	GroupKey                           key;
	std::vector<const ManifestModule*> recipes;
};

std::string IndirectKind(const IR::ResourcePlan& plan, uint32_t index) {
	const auto& indirect = *plan.descriptor_sources[index].indirect_descriptor;
	std::string users;
	for (const auto& buffer: plan.info.buffers)
		if (buffer.source == index) { users += "V"; break; }
	for (const auto& image: plan.info.images)
		if (image.source == index) { users += "T"; break; }
	for (const auto& sampler: plan.info.samplers)
		if (sampler.source == index) { users += "S"; break; }
	std::string kind = users.empty() ? "unused" : users;
	if (indirect.table_array) kind += "/table";
	if (indirect.pointer_table) kind += indirect.pointer_table->buffer ? "/records" : "/pointers";
	if (indirect.selector) kind += "/selector";
	if (indirect.table_scalar) kind += "/scalar";
	if (indirect.indexed) kind += "/indexed";
	if (!indirect.sources.empty()) kind += "/sources";
	if (indirect.workgroup_axis != UINT32_MAX) kind += "/workgroup";
	return kind;
}

uint32_t FormatBytes(Prospero::BufferFormat format) {
	using F = Prospero::BufferFormat;
	switch (format) {
		case F::k8UNorm: case F::k8SNorm: case F::k8UScaled: case F::k8SScaled: case F::k8UInt: case F::k8SInt: return 1;
		case F::k16UNorm: case F::k16SNorm: case F::k16UScaled: case F::k16SScaled: case F::k16UInt: case F::k16SInt:
		case F::k16Float: case F::k8_8UNorm: case F::k8_8SNorm: case F::k8_8UScaled: case F::k8_8SScaled:
		case F::k8_8UInt: case F::k8_8SInt: return 2;
		case F::k32_32UInt: case F::k32_32SInt: case F::k32_32Float: case F::k16_16_16_16UNorm:
		case F::k16_16_16_16SNorm: case F::k16_16_16_16UScaled: case F::k16_16_16_16SScaled:
		case F::k16_16_16_16UInt: case F::k16_16_16_16SInt: case F::k16_16_16_16Float: return 8;
		case F::k32_32_32UInt: case F::k32_32_32SInt: case F::k32_32_32Float: return 12;
		case F::k32_32_32_32UInt: case F::k32_32_32_32SInt: case F::k32_32_32_32Float: return 16;
		default: return 4;
	}
}

struct BufferShape {
	Prospero::BufferFormat format  = Prospero::BufferFormat::k32UInt;
	uint32_t               stride  = 4;
	uint32_t               records = 4096;
	uint32_t               oob     = 1;
	uint32_t               swizzle = DstSel(4, 5, 6, 7);
	bool                   null    = false;
	bool                   swizzle_enable = false;
	uint32_t               index_stride   = 0;
	bool                   add_tid        = false;
	uint64_t               base           = 0;
};

BufferShape ShapeOf(const IR::BufferResource& base, const Spec::Buffer& want) {
	BufferShape shape;
	const auto  packed = want.packed_stride;
	const bool  formatted_null = want.zero_stride_oob && (packed & IR::BufferStrideMask) == 0u &&
	                            want.descriptor_format == Prospero::BufferFormat::kInvalid;
	if (formatted_null && (want.scalar_empty || want.descriptor_swizzle == 0u)) {
		shape.null = true;
		return shape;
	}
	if (base.formatted && want.descriptor_format != Prospero::BufferFormat::kInvalid) shape.format = want.descriptor_format;
	if (base.formatted) shape.swizzle = want.descriptor_swizzle;
	const auto stride_bits = packed & IR::BufferStrideMask;
	if (want.zero_stride_oob) {
		shape.stride = 0;
	} else if (IR::HasRuntimeStride(packed)) {
		shape.stride = base.formatted ? FormatBytes(shape.format) : 16u;
	} else {
		shape.stride = stride_bits;
	}
	shape.swizzle_enable = shape.stride != 0u && ((packed >> 14u) & 1u) != 0u;
	shape.index_stride   = shape.swizzle_enable ? (packed >> 16u) & 3u : 0u;
	shape.add_tid        = ((packed >> 20u) & 1u) != 0u;
	if ((packed & IR::ExactBufferBounds) != 0u) {
		shape.oob = 3;
	} else if ((packed & IR::StructuredBufferBounds) != 0u || want.zero_stride_oob) {
		shape.oob = 0;
	} else {
		shape.oob = shape.stride != 0u || !IR::HasRuntimeStride(packed) ? 1u : 1u;
	}
	if (want.scalar_empty) shape.records = 0;
	return shape;
}

std::array<uint32_t, 4> EncodeBuffer(const BufferShape& shape) {
	if (shape.null) return {static_cast<uint32_t>(shape.base), static_cast<uint32_t>((shape.base >> 32u) & 0xffffu), 0u, 0u};
	return {static_cast<uint32_t>(shape.base),
	        static_cast<uint32_t>((shape.base >> 32u) & 0xffffu) | (shape.stride << 16u) |
	            (static_cast<uint32_t>(shape.swizzle_enable) << 31u),
	        shape.records,
	        (shape.swizzle & 0xfffu) | (static_cast<uint32_t>(shape.format) << 12u) | (shape.index_stride << 21u) |
	            (static_cast<uint32_t>(shape.add_tid) << 23u) | (1u << 24u) | (shape.oob << 28u)};
}

Prospero::ImageType TypeOf(Recompiler::Decoder::ImageDimension dimension, bool cube) {
	using D = Recompiler::Decoder::ImageDimension;
	using T = Prospero::ImageType;
	if (cube) return T::kCube;
	switch (dimension) {
		case D::Dim1D: return T::kColor1D;
		case D::Dim1DArray: return T::kColor1DArray;
		case D::Dim3D: return T::kColor3D;
		case D::Dim2DArray: return T::kColor2DArray;
		case D::Dim2DMsaa: return T::kColor2DMsaa;
		case D::Dim2DMsaaArray: return T::kColor2DMsaaArray;
		default: return T::kColor2D;
	}
}

Prospero::BufferFormat ImageFormatOf(const Spec::Image& want) {
	using F = Prospero::BufferFormat;
	if (want.srgb_decode != F::kInvalid) return want.srgb_decode;
	if (want.conversion_format != F::kInvalid) return want.conversion_format;
	switch (want.numeric_class) {
		case Prospero::TextureNumericClass::Uint: return F::k32UInt;
		case Prospero::TextureNumericClass::Sint: return F::k32SInt;
		default: return F::k8_8_8_8UNorm;
	}
}

Words EncodeImage(const Spec::Image& want, uint64_t address) {
	const auto base   = address >> 8u;
	const auto type   = TypeOf(want.dimension, want.cube);
	const auto format = ImageFormatOf(want);
	const bool msaa   = type == Prospero::ImageType::kColor2DMsaa || type == Prospero::ImageType::kColor2DMsaaArray;
	const auto last   = msaa ? 1u : (want.mip_count > 0 ? want.mip_count - 1u : 0u);
	Words      words {};
	words[0] = static_cast<uint32_t>(base);
	words[1] = static_cast<uint32_t>((base >> 32u) & 0xffu) | (static_cast<uint32_t>(format) << 20u);
	words[2] = 63u | (63u << 14u);
	words[3] = (want.shader_swizzle & 0xfffu) | (last << 16u) | (static_cast<uint32_t>(type) << 28u);
	const bool array = type == Prospero::ImageType::kColor1DArray || type == Prospero::ImageType::kColor2DArray ||
	                   type == Prospero::ImageType::kColor2DMsaaArray || type == Prospero::ImageType::kCube;
	words[4] = array || type == Prospero::ImageType::kColor3D ? 5u : 0u;
	if (msaa) words[5] = last << 4u;
	return words;
}

struct Placement {
	uint32_t                source = 0;
	std::array<uint32_t, 8> words {};
	uint32_t                count  = 0;
	uint32_t                rank   = 1;
	uint32_t                image  = UINT32_MAX;
};

struct Dispatch {
	Guest                 guest;
	std::vector<uint32_t> user_data;
	std::vector<Placement> placements;

	void Place(const Placement& placement) {
		const auto found = std::ranges::find(placements, placement.source, &Placement::source);
		if (found == placements.end()) {
			placements.push_back(placement);
		} else if (found->rank < placement.rank) {
			*found = placement;
		}
	}
	std::string            failure;
	uint32_t               unresolved = 0;
};

uint64_t NextImage(Guest& guest) {
	return guest.Image();
}

struct Composer {
	const IR::ResourcePlan&                 plan;
	bool                                    runtime_stride = true;
	uint32_t                                table_entries  = 0;
	const std::map<uint32_t, uint32_t>*     records        = nullptr;
	uint32_t                                sampler_word0  = 0;

	const IR::DescriptorSource* Source(uint32_t index) const {
		return index < plan.descriptor_sources.size() ? &plan.descriptor_sources[index] : nullptr;
	}

	struct TableUse {
		std::vector<uint32_t> table_roots;
		std::vector<uint32_t> scalar_roots;
		uint64_t              first = 0;
		uint64_t              step  = 32;
	};

	bool Bounded(const IR::DescriptorSource::IndirectDescriptor& indirect) const {
		const auto* table = Source(indirect.table_source);
		return indirect.sources.empty() && (!indirect.selector || indirect.table_scalar) &&
		       (indirect.key_count.IsEmpty() || indirect.table_maximum) && indirect.workgroup_axis == UINT32_MAX &&
		       table != nullptr && (table->dword_count == 4u || indirect.table_scalar);
	}

	static bool SameKind(const Spec::Image& a, const Spec::Image& b) {
		return a.numeric_class == b.numeric_class && a.dimension == b.dimension && a.mip_count == b.mip_count &&
		       a.conversion_format == b.conversion_format && a.shader_swizzle == b.shader_swizzle &&
		       a.srgb_decode == b.srgb_decode && a.cube == b.cube;
	}

	static std::vector<uint32_t> MappingStarts(const Spec& want) {
		std::vector<uint32_t> starts;
		for (uint32_t i = 0; i < want.images.size(); ++i) {
			const auto& image = want.images[i];
			if (image.indirect_root == i) starts.push_back(image.indirect_mapping_offset);
			if (image.table_capacity != 0u && image.table_mapping_offset != IR::RuntimeTableMapping)
				starts.push_back(image.table_mapping_offset);
		}
		for (uint32_t i = 0; i < want.samplers.size(); ++i)
			if (want.samplers[i].indirect_root == i) starts.push_back(want.samplers[i].indirect_mapping_offset);
		for (uint32_t i = 0; i < want.buffers.size(); ++i)
			if (want.buffers[i].indirect_root == i) starts.push_back(want.buffers[i].indirect_mapping_offset);
		std::ranges::sort(starts);
		starts.erase(std::unique(starts.begin(), starts.end()), starts.end());
		return starts;
	}

	static std::optional<uint32_t> NextStart(const std::vector<uint32_t>& starts, uint32_t offset) {
		const auto next = std::ranges::upper_bound(starts, offset);
		if (next == starts.end()) return std::nullopt;
		return *next;
	}

	bool PlanImageTables(Dispatch& dispatch, const Spec& want, const std::vector<uint32_t>& extra_counts) {
		std::map<uint32_t, TableUse> tables;
		const auto starts = MappingStarts(want);
		const auto roots = static_cast<uint32_t>(plan.info.images.size());
		for (uint32_t i = 0; i < roots; ++i) {
			const auto& image  = plan.info.images[i];
			const auto* source = Source(image.source);
			if (source == nullptr || !source->indirect_descriptor) continue;
			const auto& indirect = *source->indirect_descriptor;
			auto&       use      = tables[indirect.table_source];
			if (indirect.table_array) {
				use.table_roots.push_back(i);
				use.first = indirect.table_offset;
				use.step  = 32;
				continue;
			}
			if (!indirect.table_scalar || indirect.selector || indirect.pointer_table || !indirect.sources.empty()) {
				dispatch.failure = "image root " + IndirectKind(plan, image.source);
				return false;
			}
			use.scalar_roots.push_back(i);
			const uint64_t step = indirect.table_maximum ? indirect.table_stride
			                      : indirect.table_stride != 0u
			                          ? std::max<uint64_t>(uint64_t {1} << std::countr_zero(indirect.table_stride), 4u)
			                          : 4u;
			const uint64_t offset = indirect.table_maximum ? indirect.table_offset : indirect.table_offset % step;
			use.first             = (offset & ~uint64_t {3}) + (indirect.table_immediate & ~3u);
			use.step              = step;
		}
		std::map<uint32_t, uint32_t> aliases;
		{
			std::map<uint32_t, uint32_t> primary_of_table;
			for (auto it = tables.begin(); it != tables.end();) {
				const auto table_source = it->first;
				auto&      use          = it->second;
				uint32_t   wanted       = IR::ImageResource::NoImageTable;
				for (const auto root: use.table_roots) {
					if (root < want.images.size() && want.images[root].table_capacity != 0u) {
						wanted = want.images[root].table;
						break;
					}
				}
				if (wanted == IR::ImageResource::NoImageTable || !use.scalar_roots.empty()) {
					++it;
					continue;
				}
				const auto [found, inserted] = primary_of_table.try_emplace(wanted, table_source);
				if (inserted) {
					++it;
					continue;
				}
				auto& primary = tables.at(found->second);
				if (primary.first != use.first || primary.step != use.step || !primary.scalar_roots.empty()) {
					++it;
					continue;
				}
				primary.table_roots.insert(primary.table_roots.end(), use.table_roots.begin(), use.table_roots.end());
				aliases[table_source] = found->second;
				it                    = tables.erase(it);
			}
		}
		for (auto& [table_source, use]: tables) {
			const auto* source = Source(table_source);
			if (source == nullptr) {
				dispatch.failure = "image table without source";
				return false;
			}
			std::vector<Spec::Image> entries;
			std::vector<std::pair<uint32_t, uint64_t>> moves;
			uint64_t hinted_rows = 0;
			std::vector<Recompiler::Decoder::ImageDimension> picked;
			for (const auto root: use.scalar_roots) {
				const auto& indirect = *Source(plan.info.images[root].source)->indirect_descriptor;
				if (Bounded(indirect)) picked.push_back(plan.info.images[root].dimension);
				std::vector<Spec::Image> children;
				for (size_t child = roots; child < want.images.size(); ++child)
					if (want.images[child].indirect_root == root) children.push_back(want.images[child]);
				if (children.empty()) children.push_back(want.images[root]);
				const auto extra = root < extra_counts.size() ? extra_counts[root] : 0u;
				for (uint32_t copy = 0; copy < extra; ++copy) children.push_back(children.back());
				for (auto child: children) {
					child.indirect_root = IR::ImageResource::NoIndirectImage;
					child.heap          = false;
					entries.push_back(child);
				}
				const auto& form = want.images[root];
				if (form.indirect_root == root && !form.heap && form.indirect_search_iterations == 0u) {
					if (const auto next = NextStart(starts, form.indirect_mapping_offset)) {
						const uint64_t words = *next - form.indirect_mapping_offset - 1u;
						if (words > 1u && std::has_single_bit(words)) {
							const uint64_t half  = words / 2u;
							const uint64_t lead  = use.first / 4u;
							const uint64_t per   = std::max<uint64_t>(use.step / 4u, 1u);
							const uint64_t index = half > lead ? (half - lead + per - 1u) / per : 0u;
							moves.emplace_back(static_cast<uint32_t>(entries.size() - 1u), index);
							hinted_rows = std::max(hinted_rows, index + 1u);
						}
					}
				}
			}
			for (const auto root: use.table_roots) {
				const auto& form = want.images[root];
				if (form.table_capacity == 0u || form.table_mapping_offset == IR::RuntimeTableMapping) continue;
				if (const auto next = NextStart(starts, form.table_mapping_offset)) {
					const uint64_t delta = *next - form.table_mapping_offset;
					if (delta >= 1u) hinted_rows = std::max<uint64_t>(hinted_rows, std::min<uint64_t>(delta - 1u, 65536u));
				}
			}
			uint32_t slots_wanted = 0;
			for (const auto root: use.table_roots) {
				const auto& form = want.images[root];
				auto        kind = form;
				if (form.heap) {
					for (size_t child = roots; child < want.images.size(); ++child)
						if (want.images[child].indirect_root == root) kind = want.images[child];
				}
				if (std::ranges::none_of(entries, [&](const auto& entry) { return SameKind(entry, kind); })) entries.push_back(kind);
				const auto capacity = form.table_capacity;
				const bool fixed    = capacity > 256u && capacity != IR::RuntimeTableCapacity;
				slots_wanted        = std::max(slots_wanted, fixed ? capacity / 2u + 1u : 0u);
				const auto extra    = root < extra_counts.size() ? extra_counts[root] : 0u;
				slots_wanted        = std::max(slots_wanted, extra);
			}
			if (!use.table_roots.empty() && entries.size() + 1u < slots_wanted) {
				Spec::Image filler {.numeric_class = Prospero::TextureNumericClass::Float,
				                    .dimension     = Recompiler::Decoder::ImageDimension::Dim2D};
				for (const auto root: use.table_roots) {
					if (std::ranges::find(picked, want.images[root].dimension) == picked.end()) {
						filler = want.images[root];
						break;
					}
				}
				filler.indirect_root = IR::ImageResource::NoIndirectImage;
				filler.heap          = false;
				filler.table         = IR::ImageResource::NoImageTable;
				filler.table_capacity = 0;
				filler.table_mapping_offset = 0;
				filler.table_entry_mask = 0;
				while (entries.size() + 1u < slots_wanted) entries.push_back(filler);
			}
			Table region;
			region.first = use.first;
			region.step  = use.step;
			std::vector<std::optional<Spec::Image>> layout(entries.begin(), entries.end());
			for (const auto& [from, to]: moves) {
				if (to <= from || !layout[from]) continue;
				if (layout.size() <= to) layout.resize(to + 1u);
				if (layout[to]) layout.push_back(layout[to]);
				layout[to]   = layout[from];
				layout[from] = std::nullopt;
			}
			const uint64_t rows  = std::max<uint64_t>({layout.size(), hinted_rows, uint64_t {table_entries}, 1u});
			const uint64_t bytes = use.first + rows * use.step;
			region.base  = dispatch.guest.Allocate(bytes);
			for (const auto& entry: layout) region.entries.push_back(entry ? EncodeImage(*entry, NextImage(dispatch.guest)) : Words {});
			Placement table {.source = table_source, .count = source->dword_count};
			if (source->dword_count == 2u) {
				table.words[0] = static_cast<uint32_t>(region.base);
				table.words[1] = static_cast<uint32_t>(region.base >> 32u);
			} else {
				BufferShape shape {.format = Prospero::BufferFormat::k32UInt, .stride = 0,
				                   .records = static_cast<uint32_t>(bytes), .oob = 1, .base = region.base};
				const auto vsharp = EncodeBuffer(shape);
				std::copy(vsharp.begin(), vsharp.end(), table.words.begin());
			}
			table.rank = 2;
			dispatch.Place(table);
			for (const auto& [alias, primary]: aliases) {
				if (primary != table_source) continue;
				const auto* other = Source(alias);
				if (other == nullptr) continue;
				Placement copy {.source = alias, .count = other->dword_count};
				if (other->dword_count == 2u) {
					copy.words[0] = static_cast<uint32_t>(region.base);
					copy.words[1] = static_cast<uint32_t>(region.base >> 32u);
				} else {
					BufferShape shape {.format = Prospero::BufferFormat::k32UInt, .stride = 0,
					                   .records = static_cast<uint32_t>(bytes), .oob = 1, .base = region.base};
					const auto vsharp = EncodeBuffer(shape);
					std::copy(vsharp.begin(), vsharp.end(), copy.words.begin());
				}
				copy.rank = 2;
				dispatch.Place(copy);
			}
			const auto window = region.base >> 32u;
			dispatch.guest.tables.emplace(window, std::move(region));
		}
		return true;
	}

	bool PlanResources(Dispatch& dispatch, const Spec& want, const std::vector<uint32_t>& extra_counts) {
		if (want.buffers.size() < plan.info.buffers.size() || want.images.size() < plan.info.images.size() ||
		    want.samplers.size() < plan.info.samplers.size()) {
			dispatch.failure = "recipe has fewer resources than the plan";
			return false;
		}
		for (uint32_t i = 0; i < plan.info.buffers.size(); ++i) {
			const auto& buffer = plan.info.buffers[i];
			const auto* source = Source(buffer.source);
			if (source == nullptr) continue;
			if (source->indirect_descriptor) {
				dispatch.failure = "buffer root " + IndirectKind(plan, buffer.source);
				return false;
			}
			auto shape = ShapeOf(buffer, want.buffers[i]);
			if (records != nullptr && !shape.null) {
				if (const auto found = records->find(i); found != records->end()) shape.records = found->second;
			}
			const auto stride = std::max<uint32_t>(shape.stride, 1u);
			shape.base = dispatch.guest.Allocate(uint64_t {shape.records} * stride + 256u);
			const auto vsharp = EncodeBuffer(shape);
			Placement placement {.source = buffer.source, .count = 4,
			                     .rank = want.buffers[i] == Spec::Buffer {} ? 0u : 1u};
			std::copy(vsharp.begin(), vsharp.end(), placement.words.begin());
			dispatch.Place(placement);
		}
		for (uint32_t i = 0; i < plan.info.images.size(); ++i) {
			const auto& image  = plan.info.images[i];
			const auto* source = Source(image.source);
			if (source == nullptr) continue;
			if (source->indirect_descriptor) continue;
			Placement placement {.source = image.source, .count = image.r128 ? 4u : 8u, .image = i};
			placement.words = EncodeImage(want.images[i], NextImage(dispatch.guest));
			dispatch.Place(placement);
		}
		if (!PlanImageTables(dispatch, want, extra_counts)) return false;
		for (uint32_t i = 0; i < plan.info.samplers.size(); ++i) {
			const auto& sampler = plan.info.samplers[i];
			if (sampler.runtime_descriptor) continue;
			const auto* source = Source(sampler.source);
			if (source == nullptr) continue;
			if (source->indirect_descriptor) {
				if (!source->indirect_descriptor->sources.empty()) {
					Placement placement {.source = source->indirect_descriptor->sources[0], .count = 4, .rank = 0};
					dispatch.Place(placement);
					continue;
				}
				dispatch.failure = "sampler root " + IndirectKind(plan, sampler.source);
				return false;
			}
			Placement placement {.source = sampler.source, .count = 4, .rank = sampler_word0 != 0u ? 1u : 0u};
			placement.words[0] = sampler_word0;
			dispatch.Place(placement);
		}
		return true;
	}

	std::optional<std::pair<bool, uint64_t>> Provenance(const Dispatch& dispatch, uint32_t value) const {
		if (value >= UserTagBase && value < UserTagBase + 64u * TagStep && (value - UserTagBase) % TagStep == 0u &&
		    (value - UserTagBase) / TagStep < dispatch.user_data.size())
			return std::pair {true, uint64_t {(value - UserTagBase) / TagStep}};
		if (const auto found = dispatch.guest.tags.find(value); found != dispatch.guest.tags.end())
			return std::pair {false, found->second};
		return std::nullopt;
	}

	bool Compose(Dispatch& dispatch, const Spec& want, const IR::SrtRuntime& base_runtime,
	             const std::vector<uint32_t>& extra_counts = {}) {
		dispatch.user_data.resize(std::max<size_t>(plan.user_data_count, 16u));
		for (uint32_t i = 0; i < dispatch.user_data.size(); ++i) dispatch.user_data[i] = UserTagBase + i * TagStep;
		if (!PlanResources(dispatch, want, extra_counts)) return false;
		t_guest = &dispatch.guest;
		std::vector<uint32_t> flat;
		const auto walk = [&] {
			auto runtime      = base_runtime;
			runtime.user_data = dispatch.user_data;
			return IR::WalkSrt(plan, runtime, flat, nullptr);
		};
		const auto score = [&] {
			uint32_t active = 0;
			for (const auto& placement: dispatch.placements) {
				if (placement.rank == 0u || !IR::WalkedActive(plan, placement.source)) continue;
				++active;
				if (placement.image != UINT32_MAX && IR::WalkedImageActive(plan, placement.image)) ++active;
			}
			return active;
		};
		const auto wanted = [&] {
			uint32_t total = 0;
			for (const auto& placement: dispatch.placements) {
				if (placement.rank == 0u) continue;
				total += placement.image != UINT32_MAX ? 2u : 1u;
			}
			return total;
		}();
		if (!walk()) {
			dispatch.failure = "walker";
			return false;
		}
		const auto activate = [&]() -> bool {
		if (score() >= wanted) return true;
		{
			std::unordered_set<uint32_t> descriptor_words;
			for (const auto& placement: dispatch.placements) {
				if (!IR::WalkedActive(plan, placement.source)) continue;
				IR::DescriptorValue current;
				if (!IR::WalkedDescriptor(plan, placement.source, current)) continue;
				for (uint32_t word = 0; word < current.dword_count; ++word) descriptor_words.insert(current.dwords[word]);
			}
			std::vector<std::pair<bool, uint64_t>> data;
			for (uint32_t i = 0; i < dispatch.user_data.size(); ++i) {
				const auto tag = UserTagBase + i * TagStep;
				if (!dispatch.guest.dereferenced.contains(tag) && !descriptor_words.contains(tag)) data.emplace_back(true, i);
			}
			for (const auto& [tag, address]: dispatch.guest.tags) {
				if (!dispatch.guest.dereferenced.contains(tag) && !descriptor_words.contains(tag)) data.emplace_back(false, address);
			}
			std::ranges::sort(data);
			auto best = score();
			for (const auto& [user, where]: data) {
				if (best >= wanted || data.size() > 512u) break;
				auto& slot = user ? dispatch.user_data[where] : dispatch.guest.words[where];
				const auto original = slot;
				auto       chosen   = original;
				for (const uint32_t value: {1u, 0xffffffffu, 0u, 0xffu, 2u, 0x80000000u}) {
					slot = value;
					if (!walk()) continue;
					if (const auto now = score(); now > best) {
						best   = now;
						chosen = value;
					}
				}
				slot = chosen;
			}
			return walk();
		}
		};
		const auto place = [&]() -> bool {
		for (uint32_t pass = 0; pass < 8; ++pass) {
			if (!walk()) return false;
			bool     changed    = false;
			uint32_t unresolved = 0;
			if (g_trace) {
				std::fprintf(stderr, "pass %u ud", pass);
				for (const auto word: dispatch.user_data) std::fprintf(stderr, " %08x", word);
				std::fprintf(stderr, "\n");
			}
			for (const auto& placement: dispatch.placements) {
				if (!IR::WalkedActive(plan, placement.source)) continue;
				IR::DescriptorValue current;
				if (!IR::WalkedDescriptor(plan, placement.source, current)) continue;
				for (uint32_t word = 0; word < std::min(current.dword_count, placement.count); ++word) {
					if (current.dwords[word] == placement.words[word]) continue;
					const auto origin = Provenance(dispatch, current.dwords[word]);
					if (!origin) {
						++unresolved;
						continue;
					}
					if (g_trace) std::fprintf(stderr, "set source %u word %u from %08x to %08x %s %llx\n", placement.source, word, current.dwords[word], placement.words[word], origin->first ? "ud" : "mem", static_cast<unsigned long long>(origin->second));
					if (origin->first) {
						dispatch.user_data[origin->second] = placement.words[word];
					} else {
						dispatch.guest.Store(origin->second, placement.words[word]);
					}
					changed = true;
				}
			}
			dispatch.unresolved = unresolved;
			if (!changed) break;
		}
			return true;
		};
		for (uint32_t round = 0; round < 4; ++round) {
			if (!place() || !walk() || !activate()) {
				dispatch.failure = "walker";
				return false;
			}
			if (score() >= wanted) break;
		}
		if (!place()) {
			dispatch.failure = "walker";
			return false;
		}
		if (g_trace) {
			walk();
			std::fprintf(stderr, "score %u of %u\n", score(), wanted);
			for (const auto& placement: dispatch.placements) {
				IR::DescriptorValue current;
				const bool active = IR::WalkedActive(plan, placement.source);
				const bool has    = IR::WalkedDescriptor(plan, placement.source, current);
				std::fprintf(stderr, "final source %u rank %u active %d has %d %08x %08x %08x %08x\n", placement.source,
				             placement.rank, active ? 1 : 0, has ? 1 : 0, current.dwords[0], current.dwords[1],
				             current.dwords[2], current.dwords[3]);
			}
		}
		return true;
	}
};

std::string DescribeDifference(const Spec& got, const Spec& want) {
	std::set<std::string> fields;
	if (got.buffers.size() != want.buffers.size()) fields.insert("buffer-count");
	for (size_t i = 0; i < std::min(got.buffers.size(), want.buffers.size()); ++i) {
		const auto& a = got.buffers[i];
		const auto& b = want.buffers[i];
		if (a.packed_stride != b.packed_stride) fields.insert("buffer-stride");
		if (a.descriptor_format != b.descriptor_format) fields.insert("buffer-format");
		if (a.descriptor_swizzle != b.descriptor_swizzle) fields.insert("buffer-swizzle");
		if (a.zero_stride_oob != b.zero_stride_oob) fields.insert("buffer-oob");
		if (a.scalar_empty != b.scalar_empty) fields.insert("buffer-empty");
		if (a.indirect_root != b.indirect_root || a.indirect_mapping_offset != b.indirect_mapping_offset ||
		    a.indirect_search_iterations != b.indirect_search_iterations)
			fields.insert("buffer-indirect");
	}
	if (got.images.size() != want.images.size()) fields.insert("image-count");
	for (size_t i = 0; i < std::min(got.images.size(), want.images.size()); ++i) {
		const auto& a = got.images[i];
		const auto& b = want.images[i];
		if (a.numeric_class != b.numeric_class) fields.insert("image-n");
		if (a.dimension != b.dimension) fields.insert("image-d");
		if (a.mip_count != b.mip_count) fields.insert("image-m");
		if (a.conversion_format != b.conversion_format) fields.insert("image-cf");
		if (a.shader_swizzle != b.shader_swizzle) fields.insert("image-sw");
		if (a.srgb_decode != b.srgb_decode) fields.insert("image-sd");
		if (a.indirect_root != b.indirect_root) fields.insert("image-ir");
		if (a.indirect_mapping_offset != b.indirect_mapping_offset) fields.insert("image-im");
		if (a.indirect_search_iterations != b.indirect_search_iterations) fields.insert("image-is");
		if (a.table != b.table) fields.insert("image-t");
		if (a.table_capacity != b.table_capacity) fields.insert("image-tc");
		if (a.table_mapping_offset != b.table_mapping_offset) fields.insert("image-tm");
		if (a.table_entry_mask != b.table_entry_mask) fields.insert("image-te");
		if (a.cube != b.cube) fields.insert("image-cube");
		if (a.skip_degamma != b.skip_degamma) fields.insert("image-dg");
		if (a.fmask != b.fmask) fields.insert("image-fmask");
		if (a.heap != b.heap) fields.insert("image-heap");
	}
	if (got.samplers.size() != want.samplers.size()) fields.insert("sampler-count");
	else if (got.samplers != want.samplers) fields.insert("sampler-indirect");
	std::string text;
	for (const auto& field: fields) text += (text.empty() ? "" : "+") + field;
	return text.empty() ? "same" : text;
}

struct Family {
	int                        variants = 0;
	std::set<uint64_t>         programs;
	std::map<std::string, int> refusals;
	std::vector<std::string>   examples;

	void Merge(const Family& other) {
		variants += other.variants;
		programs.insert(other.programs.begin(), other.programs.end());
		for (const auto& [kind, count]: other.refusals) refusals[kind] += count;
		for (const auto& example: other.examples)
			if (examples.size() < 4) examples.push_back(example);
	}
};

struct Tally {
	std::map<std::string, int> outcomes;
	std::map<std::string, int> differences;
	int                        translated = 0;
	int                        failed     = 0;
	int                        missing    = 0;
	int                        recipes    = 0;
	size_t                     buffer_recipes_saved = 0;
	size_t                     buffer_surplus       = 0;
	size_t                     buffer_recipes_shared = 0;
	size_t                     buffer_variety        = 0;
	std::map<std::string, int> buffer_variety_causes;
	std::map<std::string, int> buffer_causes;
	size_t                     buffer_image_recipes_saved = 0;
	int                        exact      = 0;
	int                        benched    = 0;
	int                        unbenched  = 0;
	std::map<std::string, int> left_out;
	std::map<std::string, int> left_out_waits;
	std::set<uint64_t>         unbenched_programs;
	int                        fallbacks  = 0;
	int                        served_by_fallback = 0;
	uint64_t                   table_serves = 0, table_descriptors = 0, table_descriptors_max = 0;
	int                        variants   = 0;
	size_t                     generated      = 0;
	size_t                     truncated      = 0;
	std::map<std::string, int> no_effect;
	size_t                     spirv_natural  = 0;
	size_t                     spirv_fallback = 0;
	int                        spirv_programs = 0;
	std::map<std::string, int>    unrealized;
	std::map<std::string, int>    verdicts[3];
	std::map<std::string, Family> waits[3];
	std::vector<const ManifestModule*>                  dead;
	std::vector<std::pair<const ManifestModule*, Spec>> normalized;
	std::vector<ManifestModule>                         fallback_recipes;
	std::map<std::string, int>                          image_roots;
	std::map<std::string, int>                          variant_families;
	std::map<std::string, int>                          kept_roots;
	std::map<std::string, int>                          kept_programs;
	std::map<std::string, size_t>                       recipes_if_data;
	int                                                 image_recipes_before = 0;
	int                                                 image_recipes_after  = 0;
	int                                                 runtime_keys         = 0;
	int                                                 runtime_keys_agree   = 0;
	std::map<std::string, int>                          runtime_key_differences;

	void Merge(const Tally& other) {
		runtime_keys += other.runtime_keys;
		runtime_keys_agree += other.runtime_keys_agree;
		for (const auto& [kind, count]: other.runtime_key_differences) runtime_key_differences[kind] += count;
		for (const auto& [kind, count]: other.image_roots) image_roots[kind] += count;
		for (const auto& [kind, count]: other.kept_roots) kept_roots[kind] += count;
		for (const auto& [kind, count]: other.variant_families) variant_families[kind] += count;
		for (const auto& [kind, count]: other.kept_programs) kept_programs[kind] += count;
		for (const auto& [kind, count]: other.recipes_if_data) recipes_if_data[kind] += count;
		image_recipes_before += other.image_recipes_before;
		image_recipes_after += other.image_recipes_after;
		for (const auto& [kind, count]: other.outcomes) outcomes[kind] += count;
		for (const auto& [kind, count]: other.differences) differences[kind] += count;
		translated += other.translated;
		failed += other.failed;
		missing += other.missing;
		recipes += other.recipes;
		buffer_recipes_saved += other.buffer_recipes_saved;
		buffer_surplus += other.buffer_surplus;
		buffer_recipes_shared += other.buffer_recipes_shared;
		buffer_variety += other.buffer_variety;
		for (const auto& [kind, count]: other.buffer_variety_causes) buffer_variety_causes[kind] += count;
		for (const auto& [kind, count]: other.buffer_causes) buffer_causes[kind] += count;
		buffer_image_recipes_saved += other.buffer_image_recipes_saved;
		exact += other.exact;
		benched += other.benched;
		unbenched += other.unbenched;
		for (const auto& [kind, count]: other.left_out) left_out[kind] += count;
		for (const auto& [kind, count]: other.left_out_waits) left_out_waits[kind] += count;
		unbenched_programs.insert(other.unbenched_programs.begin(), other.unbenched_programs.end());
		fallbacks += other.fallbacks;
		served_by_fallback += other.served_by_fallback;
		table_serves += other.table_serves;
		table_descriptors += other.table_descriptors;
		table_descriptors_max = std::max(table_descriptors_max, other.table_descriptors_max);
		variants += other.variants;
		generated += other.generated;
		truncated += other.truncated;
		for (const auto& [kind, count]: other.no_effect) no_effect[kind] += count;
		spirv_natural += other.spirv_natural;
		spirv_fallback += other.spirv_fallback;
		spirv_programs += other.spirv_programs;
		for (const auto& [kind, count]: other.unrealized) unrealized[kind] += count;
		dead.insert(dead.end(), other.dead.begin(), other.dead.end());
		normalized.insert(normalized.end(), other.normalized.begin(), other.normalized.end());
		fallback_recipes.insert(fallback_recipes.end(), other.fallback_recipes.begin(), other.fallback_recipes.end());
		for (uint32_t scenario = 0; scenario < 3; ++scenario) {
			for (const auto& [kind, count]: other.verdicts[scenario]) verdicts[scenario][kind] += count;
			for (const auto& [kind, family]: other.waits[scenario]) waits[scenario][kind].Merge(family);
		}
	}
};

enum class HeapPolicy : uint8_t { Recipe, Accept, Refuse };

struct Mutation {
	std::string                  family;
	std::string                  detail;
	Spec                         target;
	uint32_t                     entries = 0;
	HeapPolicy                   heap    = HeapPolicy::Recipe;
	std::map<uint32_t, uint32_t> records;
	uint32_t                     sampler_word0 = 0;
};

struct Realized {
	Dispatch             dispatch;
	FakeHeap             heap;
	IR::SrtRuntime       runtime;
	IR::ResourceSnapshot snapshot;
	Spec                 natural;
};

void ConfigureHeap(const IR::ResourcePlan& plan, const Spec& target, HeapPolicy policy, FakeHeap& heap) {
	heap.Reset();
	heap.mode = policy == HeapPolicy::Refuse ? HeapMode::Refuse : HeapMode::Accept;
	heap.scalar_roots.reset();
	heap.table_profiles.reset();
	if (policy != HeapPolicy::Recipe) return;
	heap.scalar_roots.emplace();
	heap.table_profiles.emplace();
	for (uint32_t root = 0; root < plan.info.images.size() && root < target.images.size(); ++root) {
		const auto* source = &plan.descriptor_sources[plan.info.images[root].source];
		if (!target.images[root].heap || !source->indirect_descriptor) continue;
		heap.scalar_roots->push_back(&plan.info.images[root]);
		if (source->indirect_descriptor->table_array)
			heap.table_profiles->push_back(IR::ImageTableHeapProfile(plan.info.images[root], false));
	}
}

bool Realize(const IR::ResourcePlan& plan, bool stride_at_run_time, const Mutation& mutation, Realized& out) {
	Composer composer {.plan = plan, .runtime_stride = stride_at_run_time, .table_entries = mutation.entries,
	                   .records = &mutation.records, .sampler_word0 = mutation.sampler_word0};
	ConfigureHeap(plan, mutation.target, mutation.heap, out.heap);
	out.runtime = {.read_specialization_memory = ReadGuest, .image_heap = &out.heap, .runtime_stride = stride_at_run_time};
	std::vector<uint32_t> extra;
	for (uint32_t root = 0; g_heap_candidates != 0u && root < plan.info.images.size() && root < mutation.target.images.size(); ++root) {
		if (!mutation.target.images[root].heap) continue;
		extra.resize(root + 1u, 0u);
		extra[root] = g_heap_candidates;
	}
	if (!composer.Compose(out.dispatch, mutation.target, out.runtime, extra)) {
		t_guest = nullptr;
		return false;
	}
	out.runtime.user_data = out.dispatch.user_data;
	t_guest               = &out.dispatch.guest;
	const bool done       = IR::MaterializeResources(plan, out.runtime, out.snapshot, out.natural);
	t_guest               = nullptr;
	return done;
}

std::string RefusalText(const IR::ServeRefusal& refusal) {
	std::string text = IR::ServeRefusalName(refusal.step);
	if (refusal.index != UINT32_MAX) text += " slot " + std::to_string(refusal.index);
	if (refusal.rebound) text += " after-rebind";
	return text;
}

struct Verdict {
	std::string kind;
	std::string refusal;
	uint64_t    table_descriptors = 0;
};

uint64_t TableDescriptors(const Spec& target, const IR::ResourceSnapshot& snapshot) {
	std::set<std::tuple<uint32_t, Recompiler::Decoder::ImageDimension, bool, Prospero::TextureNumericClass, bool>> written;
	uint64_t descriptors = 0;
	for (const auto& view: target.images) {
		if (view.table_capacity == 0u ||
		    !written.emplace(view.table, view.dimension, view.cube, view.numeric_class, view.skip_degamma).second)
			continue;
		if (view.table_capacity != IR::RuntimeTableCapacity) {
			descriptors += view.table_capacity;
		} else if (view.table < snapshot.image_tables.size() && snapshot.image_tables[view.table]) {
			descriptors += std::max<size_t>(1u, snapshot.image_tables[view.table]->slots.size());
		}
	}
	return descriptors;
}

Verdict Serve(const IR::ResourcePlan& plan, const std::vector<Spec>& ready, size_t fallback, bool fallback_ready, bool calls,
              Realized& realized) {
	t_guest = &realized.dispatch.guest;
	const auto& natural = realized.natural;
	std::vector<IR::ComputeModuleState> states;
	for (size_t index = 0; index < ready.size(); ++index) {
		states.push_back({.specialization = &ready[index],
		                  .push_start     = IR::PushData::StartFor(0u, 0u),
		                  .pipeline_ready = index != fallback || fallback_ready});
	}
	Verdict verdict;
	size_t  exact = SIZE_MAX;
	for (size_t index = 0; index < ready.size() && exact == SIZE_MAX; ++index)
		if (ready[index] == natural) exact = index;
	size_t shared = SIZE_MAX;
	for (size_t index = 0; exact == SIZE_MAX && index < ready.size() && shared == SIZE_MAX; ++index)
		if (IR::SharesModuleCode(plan, realized.snapshot, natural, ready[index])) shared = index;
	const auto found = exact != SIZE_MAX ? exact : shared;
	if (found != SIZE_MAX && states[found].pipeline_ready) {
		verdict.kind = exact != SIZE_MAX ? "exacte" : "partagée";
	} else {
		auto resources = realized.snapshot;
		IR::ClearServeRefusal();
		const auto choice = IR::ServeComputeDispatch(plan, states, found, SIZE_MAX, calls, resources, natural,
		                                             realized.runtime, 0u);
		if (choice.index != SIZE_MAX) {
			verdict.kind = choice.index == fallback ? "servie par le repli" : "servie par une recette";
			if (choice.index == fallback) verdict.table_descriptors = TableDescriptors(ready[choice.index], resources);
		} else {
			verdict.kind    = "ATTENTE";
			verdict.refusal = "align " + RefusalText(choice.align) + " / rebind " + RefusalText(choice.rebind);
		}
	}
	t_guest = nullptr;
	return verdict;
}

bool DirectBuffer(const IR::ResourcePlan& plan, uint32_t index) {
	const auto& buffer = plan.info.buffers[index];
	return buffer.source < plan.descriptor_sources.size() && !plan.descriptor_sources[buffer.source].indirect_descriptor &&
	       index < plan.buffer_vector_access.size() && plan.buffer_vector_access[index];
}

bool Narrow(Prospero::BufferFormat format) {
	return format != Prospero::BufferFormat::kInvalid && FormatBytes(format) < 4u;
}

Spec::Buffer PopulatedForm(const IR::BufferResource& buffer, const Spec::Buffer& current,
                           const std::set<Prospero::BufferFormat>& seen, bool runtime_stride) {
	Spec::Buffer form {};
	form.packed_stride = runtime_stride ? IR::RuntimeBufferStride : 4u;
	if (buffer.formatted) {
		form.descriptor_format  = seen.empty() ? Prospero::BufferFormat::k32UInt : *seen.begin();
		form.descriptor_swizzle = current.descriptor_swizzle != 0u ? current.descriptor_swizzle : DstSel(4, 0, 0, 1);
	}
	return form;
}

std::vector<uint32_t> ChildrenOf(const Spec& spec, uint32_t roots, uint32_t root) {
	std::vector<uint32_t> children;
	for (uint32_t child = roots; child < spec.images.size(); ++child)
		if (spec.images[child].indirect_root == root) children.push_back(child);
	return children;
}

Spec ResizeChildren(const Spec& spec, uint32_t roots, uint32_t root, size_t count) {
	Spec out = spec;
	out.images.resize(roots);
	for (uint32_t other = 0; other < roots; ++other) {
		auto children = ChildrenOf(spec, roots, other);
		if (children.empty()) continue;
		if (other != root) {
			for (const auto child: children) out.images.push_back(spec.images[child]);
			continue;
		}
		for (size_t i = 0; i < count; ++i) out.images.push_back(spec.images[children[std::min(i, children.size() - 1u)]]);
	}
	return out;
}

std::vector<Mutation> Mutations(const IR::ResourcePlan& plan, const Spec& base, uint32_t entries,
                                const std::vector<Spec>& ready, bool runtime_stride, uint32_t limit, size_t* truncated) {
	std::vector<Mutation> out;
	const auto roots = static_cast<uint32_t>(plan.info.images.size());
	const auto make  = [&](std::string family) {
		Mutation mutation {.family = std::move(family), .target = base, .entries = entries};
		return mutation;
	};
	std::vector<std::set<Prospero::BufferFormat>> seen(plan.info.buffers.size());
	for (const auto& spec: ready)
		for (uint32_t i = 0; i < std::min(spec.buffers.size(), seen.size()); ++i)
			if (spec.buffers[i].descriptor_format != Prospero::BufferFormat::kInvalid) seen[i].insert(spec.buffers[i].descriptor_format);
	std::optional<uint32_t> first_formatted;
	std::optional<uint32_t> first_raw;
	uint32_t                formatted = 0;
	uint32_t                raw       = 0;
	for (uint32_t i = 0; i < plan.info.buffers.size() && i < base.buffers.size(); ++i) {
		if (!DirectBuffer(plan, i)) continue;
		const auto& buffer  = plan.info.buffers[i];
		const auto& current = base.buffers[i];
		const bool  empty   = current.scalar_empty || (current.zero_stride_oob && (current.packed_stride & IR::BufferStrideMask) == 0u);
		if (buffer.formatted) {
			++formatted;
			if (!first_formatted) first_formatted = i;
			std::vector<Prospero::BufferFormat> formats(seen[i].begin(), seen[i].end());
			for (const auto format: {Prospero::BufferFormat::k32UInt, Prospero::BufferFormat::k16UInt,
			                         Prospero::BufferFormat::k32Float, Prospero::BufferFormat::k16Float,
			                         Prospero::BufferFormat::k8UNorm, Prospero::BufferFormat::k8UInt,
			                         Prospero::BufferFormat::k32_32UInt, Prospero::BufferFormat::k16_16Float,
			                         Prospero::BufferFormat::k8_8_8_8UNorm, Prospero::BufferFormat::k32_32_32_32Float})
				if (std::ranges::find(formats, format) == formats.end()) formats.push_back(format);
			uint32_t taken = 0;
			for (const auto format: formats) {
				if (format == current.descriptor_format || taken == 6) continue;
				++taken;
				auto mutation = make(seen[i].contains(format) ? "buffer-format-seen" : "buffer-format-new");
				mutation.detail = fmt::format("slot {} {}{}{}{} {}->{}", i, buffer.written ? "written " : "", buffer.atomic ? "atomic " : "",
				                              buffer.scalar ? "scalar " : "", Narrow(current.descriptor_format) ? "narrow " : "",
				                              static_cast<uint32_t>(current.descriptor_format), static_cast<uint32_t>(format));
				auto& target  = mutation.target.buffers[i];
				if (empty) target = PopulatedForm(buffer, current, seen[i], runtime_stride);
				target.descriptor_format = format;
				out.push_back(std::move(mutation));
			}
			if (!empty && Narrow(current.descriptor_format)) {
				auto mutation = make("buffer-odd-length");
				mutation.records[i] = 4095;
				out.push_back(std::move(mutation));
			}
		} else {
			++raw;
			if (!first_raw) first_raw = i;
		}
		{
			const bool other_seen = std::ranges::any_of(ready, [&](const Spec& spec) {
				if (spec.buffers.size() <= i) return false;
				const auto& form = spec.buffers[i];
				const bool  other_empty = form.scalar_empty || (form.zero_stride_oob && (form.packed_stride & IR::BufferStrideMask) == 0u);
				return other_empty != empty;
			});
			auto mutation = make(other_seen ? "buffer-empty-seen" : "buffer-empty-new");
			auto& target  = mutation.target.buffers[i];
			if (empty) {
				target = PopulatedForm(buffer, current, seen[i], runtime_stride);
			} else {
				target.scalar_empty = true;
			}
			out.push_back(std::move(mutation));
		}
		if (!empty) {
			for (const auto [family, bits]: {std::pair {"buffer-bounds-exact", IR::ExactBufferBounds},
			                                 std::pair {"buffer-bounds-structured", IR::StructuredBufferBounds}}) {
				auto mutation = make(family);
				auto& target  = mutation.target.buffers[i];
				target.packed_stride = (target.packed_stride & ~(IR::ExactBufferBounds | IR::StructuredBufferBounds)) | bits;
				if (IR::HasRuntimeStride(target.packed_stride) || (target.packed_stride & IR::BufferStrideMask) == 0u)
					target.packed_stride = (target.packed_stride & ~IR::BufferStrideMask) | 16u | bits;
				out.push_back(std::move(mutation));
			}
			auto mutation = make("buffer-stride");
			auto& target  = mutation.target.buffers[i];
			const auto stride = target.packed_stride & IR::BufferStrideMask;
			if (stride != 0u && stride != IR::RuntimeBufferStride) {
				target.packed_stride = (target.packed_stride & ~IR::BufferStrideMask) | std::min<uint32_t>(stride * 2u, 8192u);
			} else {
				target.packed_stride = (target.packed_stride & ~IR::BufferStrideMask) | 12u;
			}
			out.push_back(std::move(mutation));
		}
	}
	std::optional<uint32_t> first_dense;
	bool                    indirect_images = false;
	for (uint32_t root = 0; root < roots && root < base.images.size(); ++root) {
		const auto& source = plan.descriptor_sources[plan.info.images[root].source];
		if (!source.indirect_descriptor) continue;
		indirect_images = true;
		const auto& form = base.images[root];
		const auto children = ChildrenOf(base, roots, root);
		if (form.indirect_root == root && !form.heap && form.indirect_search_iterations == 0u && children.size() >= 2u) {
			if (!first_dense) first_dense = root;
			const auto count = children.size();
			std::set<size_t> counts_seen;
			for (const auto& spec: ready) {
				if (spec.images.size() <= root || spec.images[root].indirect_root != root || spec.images[root].heap) continue;
				counts_seen.insert(ChildrenOf(spec, roots, root).size());
			}
			for (const auto seen_count: counts_seen) {
				if (seen_count == count || seen_count < 2u) continue;
				auto mutation   = make("dense-count-seen");
				mutation.target = ResizeChildren(base, roots, root, seen_count);
				out.push_back(std::move(mutation));
			}
			if (count >= 3u) {
				auto mutation   = make("dense-count-less");
				mutation.target = ResizeChildren(base, roots, root, count - 1u);
				out.push_back(std::move(mutation));
			}
			for (const size_t next: {std::max<size_t>(1u, count / 2u), count + 1u, count * 2u + 1u}) {
				auto mutation   = make(next < count ? "dense-count-fewer" : "dense-count-more");
				mutation.target = ResizeChildren(base, roots, root, next);
				out.push_back(std::move(mutation));
			}
			{
				auto cube  = make("dense-cube");
				auto& edge = cube.target.images[children.back()];
				edge.cube  = !edge.cube;
				out.push_back(std::move(cube));
			}
			auto mutation = make("dense-kind");
			auto& last    = mutation.target.images[children.back()];
			last.numeric_class = last.numeric_class == Prospero::TextureNumericClass::Float ? Prospero::TextureNumericClass::Uint
			                                                                             : Prospero::TextureNumericClass::Float;
			out.push_back(std::move(mutation));
		}
		if (form.table_capacity != 0u) {
			std::set<uint32_t> capacities;
			for (const auto& spec: ready)
				if (spec.images.size() > root && spec.images[root].table_capacity != 0u) capacities.insert(spec.images[root].table_capacity);
			for (const auto capacity: capacities) {
				if (capacity == form.table_capacity) continue;
				auto mutation = make("table-slots-seen");
				for (auto& image: mutation.target.images)
					if (image.table == form.table && image.table_capacity != 0u) image.table_capacity = capacity;
				out.push_back(std::move(mutation));
			}
			for (const uint32_t capacity: {form.table_capacity * 2u, std::max(256u, form.table_capacity / 2u)}) {
				if (capacity == form.table_capacity || capacity > 65536u || capacities.contains(capacity)) continue;
				auto mutation = make(capacity > form.table_capacity ? "table-slots-more" : "table-slots-fewer");
				for (auto& image: mutation.target.images)
					if (image.table == form.table && image.table_capacity != 0u) image.table_capacity = capacity;
				out.push_back(std::move(mutation));
			}
			auto mutation    = make("table-size");
			mutation.entries = std::max<uint32_t>(entries * 2u, 65536u);
			out.push_back(std::move(mutation));
		}
	}
	{
		std::vector<uint32_t> table_roots;
		for (uint32_t root = 0; root < roots && root < base.images.size(); ++root)
			if (base.images[root].table_capacity != 0u) table_roots.push_back(root);
		std::set<uint32_t> indices;
		for (const auto root: table_roots) indices.insert(base.images[root].table);
		if (indices.size() >= 2u) {
			auto mutation       = make("table-share");
			uint32_t capacity   = 0;
			const auto shared   = *indices.begin();
			for (const auto root: table_roots) capacity = std::max(capacity, base.images[root].table_capacity);
			for (auto& image: mutation.target.images) {
				if (image.table_capacity == 0u) continue;
				image.table          = shared;
				image.table_capacity = capacity;
			}
			out.push_back(std::move(mutation));
		}
		std::map<uint32_t, uint32_t> users;
		for (const auto root: table_roots) users[base.images[root].table]++;
		for (const auto& [index, count]: users) {
			if (count < 2u) continue;
			auto       mutation = make("table-split");
			const auto fresh    = *indices.rbegin() + 1u;
			bool       moved    = false;
			for (const auto root: table_roots) {
				if (base.images[root].table != index) continue;
				if (!moved) {
					moved = true;
					continue;
				}
				mutation.target.images[root].table = fresh;
				break;
			}
			out.push_back(std::move(mutation));
			break;
		}
	}
	for (uint32_t root = 0; root < roots && root < base.images.size(); ++root) {
		const auto& source = plan.descriptor_sources[plan.info.images[root].source];
		if (source.indirect_descriptor) continue;
		const auto& form = base.images[root];
		const auto  image_mutation = [&](std::string family, auto&& change) {
			auto mutation = make(std::move(family));
			change(mutation.target.images[root]);
			const auto& changed = mutation.target.images[root];
			const bool  seen_form = std::ranges::any_of(ready, [&](const Spec& spec) {
				if (spec.images.size() <= root) return false;
				const auto& other = spec.images[root];
				return other.numeric_class == changed.numeric_class && other.dimension == changed.dimension &&
				       other.cube == changed.cube && other.mip_count == changed.mip_count &&
				       other.srgb_decode == changed.srgb_decode && other.shader_swizzle == changed.shader_swizzle;
			});
			mutation.family += seen_form ? "-seen" : "-new";
			out.push_back(std::move(mutation));
		};
		image_mutation("image-cube", [](Spec::Image& image) {
			image.cube      = !image.cube;
			image.dimension = image.cube ? Recompiler::Decoder::ImageDimension::Dim2DArray : image.dimension;
		});
		image_mutation("image-dimension", [](Spec::Image& image) {
			using D = Recompiler::Decoder::ImageDimension;
			image.dimension = image.dimension == D::Dim2D ? D::Dim2DArray : image.dimension == D::Dim2DArray ? D::Dim2D : D::Dim2D;
			image.cube      = false;
		});
		image_mutation("image-mips", [](Spec::Image& image) { image.mip_count = image.mip_count + 3u; });
		image_mutation("image-class", [](Spec::Image& image) {
			image.numeric_class = image.numeric_class == Prospero::TextureNumericClass::Float ? Prospero::TextureNumericClass::Uint
			                                                                                 : Prospero::TextureNumericClass::Float;
			image.conversion_format = Prospero::BufferFormat::kInvalid;
		});
		image_mutation("image-srgb", [](Spec::Image& image) {
			image.srgb_decode = image.srgb_decode == Prospero::BufferFormat::kInvalid ? Prospero::BufferFormat::k8Srgb
			                                                                           : Prospero::BufferFormat::kInvalid;
			image.numeric_class = Prospero::TextureNumericClass::Float;
		});
		image_mutation("image-swizzle", [](Spec::Image& image) { image.shader_swizzle = DstSel(5, 4, 6, 7); });
		(void)form;
	}
	if (!plan.info.samplers.empty()) {
		auto mutation          = make("sampler-degamma");
		mutation.sampler_word0 = 1u << 31u;
		out.push_back(std::move(mutation));
	}
	if (indirect_images) {
		auto accept = make("heap-accept");
		accept.heap = HeapPolicy::Accept;
		out.push_back(std::move(accept));
		auto refuse = make("heap-refuse");
		refuse.heap = HeapPolicy::Refuse;
		out.push_back(std::move(refuse));
	}
	const auto combine = [&](std::string family, HeapPolicy heap, bool format, bool dense, bool empty, bool slots) {
		auto mutation = make(std::move(family));
		mutation.heap = heap;
		if (format && first_formatted) {
			auto& target = mutation.target.buffers[*first_formatted];
			const auto& current = base.buffers[*first_formatted];
			if (current.scalar_empty || current.zero_stride_oob)
				target = PopulatedForm(plan.info.buffers[*first_formatted], current, seen[*first_formatted], runtime_stride);
			target.descriptor_format = target.descriptor_format == Prospero::BufferFormat::k32UInt ? Prospero::BufferFormat::k16UInt
			                                                                                      : Prospero::BufferFormat::k32UInt;
			target.packed_stride = (target.packed_stride & ~IR::BufferStrideMask) |
			                       (runtime_stride ? IR::RuntimeBufferStride : FormatBytes(target.descriptor_format));
		}
		if (empty && first_raw) mutation.target.buffers[*first_raw].scalar_empty = !mutation.target.buffers[*first_raw].scalar_empty;
		if (dense && first_dense) {
			const auto children = ChildrenOf(mutation.target, roots, *first_dense);
			mutation.target     = ResizeChildren(mutation.target, roots, *first_dense, children.size() + 1u);
		}
		if (slots) {
			for (auto& image: mutation.target.images)
				if (image.table_capacity != 0u && image.table_capacity < 65536u) image.table_capacity *= 2u;
		}
		out.push_back(std::move(mutation));
	};
	if (first_formatted && first_dense) combine("buffer-format+dense-count", HeapPolicy::Recipe, true, true, false, false);
	if (first_formatted && first_dense) combine("buffer-format+dense-count+heap-refuse", HeapPolicy::Refuse, true, true, false, false);
	if (first_raw && indirect_images) combine("buffer-empty+heap-refuse", HeapPolicy::Refuse, false, false, true, false);
	if (first_formatted && indirect_images) combine("buffer-format+table-slots+heap-refuse", HeapPolicy::Refuse, true, false, false, true);
	if (first_formatted && first_raw) combine("buffer-format+buffer-empty", HeapPolicy::Recipe, true, false, true, false);
	const auto singles = out.size();
	const auto seen_family = [](const std::string& family) {
		return family.find("-seen") != std::string::npos || family.starts_with("heap");
	};
	uint64_t pick = base.buffers.size() * 0x9e3779b97f4a7c15ull + base.images.size() + 1u;
	const auto next = [&](size_t bound) {
		pick = pick * 6364136223846793005ull + 1442695040888963407ull;
		return static_cast<size_t>((pick >> 33u) % bound);
	};
	for (uint32_t combo = 0; singles >= 2u && combo < 24u; ++combo) {
		const size_t parts = 2u + (combo % 2u);
		std::vector<size_t> chosen;
		for (size_t attempt = 0; chosen.size() < parts && attempt < 16u; ++attempt) {
			const auto index = next(singles);
			if (std::ranges::any_of(chosen, [&](size_t other) { return out[other].family == out[index].family; })) continue;
			chosen.push_back(index);
		}
		if (chosen.size() < 2u) continue;
		Mutation mixed {.target = base, .entries = entries};
		std::vector<std::string> names;
		bool all_seen = true;
		bool resized  = false;
		for (const auto index: chosen) {
			const auto& part = out[index];
			names.push_back(part.family);
			all_seen = all_seen && seen_family(part.family);
			if (part.target.images.size() != base.images.size()) {
				if (resized) continue;
				resized = true;
				auto roots_kept = std::vector<Spec::Image>(mixed.target.images.begin(), mixed.target.images.begin() + roots);
				mixed.target.images = part.target.images;
				for (uint32_t root = 0; root < roots; ++root)
					if (!(roots_kept[root] == base.images[root])) mixed.target.images[root] = roots_kept[root];
			} else {
				for (size_t image = 0; image < base.images.size() && image < mixed.target.images.size(); ++image)
					if (!(part.target.images[image] == base.images[image])) mixed.target.images[image] = part.target.images[image];
			}
			for (size_t buffer = 0; buffer < base.buffers.size(); ++buffer)
				if (!(part.target.buffers[buffer] == base.buffers[buffer])) mixed.target.buffers[buffer] = part.target.buffers[buffer];
			for (const auto& [buffer, records]: part.records) mixed.records[buffer] = records;
			mixed.entries = std::max(mixed.entries, part.entries);
			if (part.heap != HeapPolicy::Recipe) mixed.heap = part.heap;
			mixed.sampler_word0 |= part.sampler_word0;
		}
		std::ranges::sort(names);
		mixed.family = "mix-" + std::to_string(names.size()) + (all_seen ? "-seen" : "-new") +
		               (mixed.heap == HeapPolicy::Refuse ? "+heap-refuse" : "");
		for (const auto& name: names) mixed.detail += name + " ";
		out.push_back(std::move(mixed));
	}
	if (truncated != nullptr) *truncated += out.size() > limit ? out.size() - limit : 0u;
	if (out.size() > limit) {
		std::stable_partition(out.begin(), out.end(), [](const Mutation& mutation) {
			return mutation.family.find("-seen") != std::string::npos || mutation.family.starts_with("heap");
		});
		out.resize(limit);
	}
	return out;
}

std::string SpecText(const ManifestModule& recipe, const Spec& specialization) {
	PipelineManifest single;
	single.modules.push_back(recipe);
	single.modules.back().specialization = specialization;
	const auto bytes = SaveManifest(single);
	std::string text(bytes.begin(), bytes.end());
	std::string out;
	for (const char* key: {" sb=", " si=", " ss="}) {
		const auto at = text.find(key);
		if (at == std::string::npos) continue;
		const auto end = text.find_first_of(" \n", at + 1);
		out += text.substr(at, end - at);
	}
	return out;
}

std::string BufferSlotClass(const IR::ResourcePlan& plan, uint32_t index) {
	if (index >= plan.info.buffers.size()) return "child";
	const auto& base = plan.info.buffers[index];
	if (base.indirect_root != IR::BufferResource::NoIndirectBuffer || !base.indirect_resources.empty()) return "indirect-root";
	if (base.source < plan.descriptor_sources.size() && plan.descriptor_sources[base.source].indirect_descriptor)
		return "indirect-source";
	if (index >= plan.buffer_vector_access.size() || !plan.buffer_vector_access[index]) return "scalar";
	if (index < plan.buffer_feeds_descriptors.size() && plan.buffer_feeds_descriptors[index]) return "feeds-descriptors";
	return "direct";
}

void CountBufferSurplus(const IR::ResourcePlan& plan, const std::vector<std::pair<uint32_t, Spec>>& all, Tally& tally,
                        bool ignore_images) {
	std::vector<std::pair<uint32_t, Spec>> recipes;
	for (const auto& [cursor, spec]: all) {
		auto found = std::ranges::find_if(recipes, [&](const auto& seen) {
			return seen.first == cursor && seen.second.buffers == spec.buffers &&
			       (ignore_images || (seen.second.images == spec.images && seen.second.samplers == spec.samplers));
		});
		if (found == recipes.end()) recipes.emplace_back(cursor, spec);
	}
	if (!ignore_images) {
		bool indirect = false, feeds = false;
		for (uint32_t i = 0; i < plan.info.buffers.size(); ++i) {
			const auto slot = BufferSlotClass(plan, i);
			indirect |= slot == "indirect-root" || slot == "indirect-source";
			feeds |= slot == "feeds-descriptors";
		}
		if (indirect) tally.outcomes["programs-with-indirect-buffers"]++;
		if (feeds) tally.outcomes["programs-with-vector-descriptor-feeding-buffers"]++;
		for (const auto& [cursor, spec]: recipes) {
			if (spec.buffers.size() > plan.info.buffers.size()) tally.outcomes["recipes-with-indirect-children"]++;
			for (uint32_t i = 0; i < spec.buffers.size(); ++i) {
				const auto slot = BufferSlotClass(plan, i);
				if ((spec.buffers[i].packed_stride & IR::RuntimeBufferAddressing) != 0u) tally.outcomes["slots-runtime-" + slot]++;
				else tally.outcomes["slots-static-" + slot]++;
			}
		}
	}
	auto& surplus = ignore_images ? tally.buffer_variety : tally.buffer_surplus;
	auto& causes_out = ignore_images ? tally.buffer_variety_causes : tally.buffer_causes;
	std::vector<std::vector<const Spec*>> buckets;
	std::vector<std::pair<uint32_t, const Spec*>> heads;
	for (const auto& [cursor, spec]: recipes) {
		auto found = std::ranges::find_if(heads, [&](const auto& head) {
			return head.first == cursor &&
			       (ignore_images || (head.second->images == spec.images && head.second->samplers == spec.samplers));
		});
		if (found == heads.end()) {
			heads.emplace_back(cursor, &spec);
			buckets.push_back({&spec});
		} else {
			buckets[static_cast<size_t>(found - heads.begin())].push_back(&spec);
		}
	}
	for (const auto& bucket: buckets) {
		if (bucket.size() < 2u) continue;
		surplus += bucket.size() - 1u;
		std::set<std::string> causes;
		const auto& first = *bucket.front();
		for (const auto* spec: bucket) {
			if (spec->buffers.size() != first.buffers.size()) causes.insert("children-count");
			const auto count = std::min(spec->buffers.size(), first.buffers.size());
			for (uint32_t i = 0; i < count; ++i) {
				const auto& a = first.buffers[i];
				const auto& b = spec->buffers[i];
				if (a == b) continue;
				const auto slot = BufferSlotClass(plan, i);
				if (a.packed_stride != b.packed_stride) causes.insert(slot + ":packed_stride");
				if (a.descriptor_format != b.descriptor_format) causes.insert(slot + ":format");
				if (a.descriptor_swizzle != b.descriptor_swizzle) causes.insert(slot + ":swizzle");
				if (a.zero_stride_oob != b.zero_stride_oob) causes.insert(slot + ":zero_stride_oob");
				if (a.scalar_empty != b.scalar_empty) causes.insert(slot + ":scalar_empty");
				if (a.indirect_root != b.indirect_root) causes.insert(slot + ":indirect_root");
				if (a.indirect_mapping_offset != b.indirect_mapping_offset) causes.insert(slot + ":mapping_offset");
				if (a.indirect_search_iterations != b.indirect_search_iterations) causes.insert(slot + ":search_iterations");
			}
		}
		for (const auto& cause: causes) causes_out[cause] += static_cast<int>(bucket.size() - 1u);
	}
}

struct Bench {
	const std::unordered_map<uint64_t, std::vector<uint32_t>>& code;
	const std::unordered_set<uint64_t>&                         runtime_stride;
	bool                                                         count_buffer_recipes = false;
	std::string                                                  emit_recipes;
	bool                                                         emit_first_only = false;
	bool                                                         verbose = false;
	bool                                                         serve   = false;
	bool                                                         rebuild = false;
	bool                                                         vary    = true;
	std::string                                                  spirv_dir;
	std::function<void(IR::ResourcePlan&)>                       adjust_plan;
	size_t                                                       bases_per_program = 3;
	uint32_t                                                     variant_limit     = 4000;
	bool                                                         leave_one_out     = false;
	const std::map<uint64_t, std::vector<Spec>>*                 shared_recipes    = nullptr;
	bool                                                         fresh_fallback    = false;

	bool IsShared(uint64_t program, const Spec& spec) const {
		if (shared_recipes == nullptr) return true;
		const auto found = shared_recipes->find(program);
		return found != shared_recipes->end() && std::ranges::find(found->second, spec) != found->second.end();
	}

	static std::vector<uint8_t> DataImages(const IR::ResourcePlan& plan, const Spec& spec) {
		return IR::ComputeDataImages(plan, spec);
	}

	static Spec WithoutDataImages(const IR::ResourcePlan& plan, const Spec& spec, std::string_view also = {}) {
		const auto roots = plan.info.images.size();
		const auto data  = DataImages(plan, spec);
		auto       kept  = spec;
		kept.images.clear();
		for (size_t index = 0; index < spec.images.size(); ++index) {
			const auto root = index < roots ? static_cast<uint32_t>(index) : spec.images[index].indirect_root;
			if (root < roots && data[root] != 0u) continue;
			if (root < roots && !also.empty() && (KeptImageClass(plan, root) == also || KeptImageLabel(plan, root) == also)) continue;
			kept.images.push_back(spec.images[index]);
		}
		return kept;
	}

	static std::string_view KeptImageClass(const IR::ResourcePlan& plan, uint32_t index) {
		const auto& image  = plan.info.images[index];
		const auto* source = image.source < plan.descriptor_sources.size() ? &plan.descriptor_sources[image.source] : nullptr;
		if (IR::ComputeHeapImage(plan, index) || IR::ComputeBankImage(plan, index)) return "no-host-view";
		if (image.atomic) return "atomic";
		if (image.resource_class == IR::ImageResourceClass::Storage) return "storage";
		if (image.mip_mode != IR::ImageMipMode::None) return "dynamic-mip";
		if (source != nullptr && source->indirect_descriptor) return "indirect-form";
		return "other";
	}

	static std::string KeptImageLabel(const IR::ResourcePlan& plan, uint32_t index) {
		return std::string(KeptImageClass(plan, index)) + "[" + KeptImageDetail(plan, index) + "]";
	}

	static std::string KeptImageDetail(const IR::ResourcePlan& plan, uint32_t index) {
		const auto& image    = plan.info.images[index];
		const auto* source   = image.source < plan.descriptor_sources.size() ? &plan.descriptor_sources[image.source] : nullptr;
		const auto* indirect = source != nullptr && source->indirect_descriptor ? &*source->indirect_descriptor : nullptr;
		std::string detail;
		const auto  tag = [&](bool hit, std::string_view name) {
            if (!hit) return;
            if (!detail.empty()) detail += '+';
            detail += name;
		};
		tag(indirect != nullptr, "indirect");
		tag(source != nullptr && source->dword_count != 8u, source != nullptr ? fmt::format("dwords{}", source->dword_count) : "");
		tag(image.r128, "r128");
		tag(image.depth_compare, "depth");
		tag(image.mip_mode != IR::ImageMipMode::None, "mip");
		tag(image.cube, "cube");
		tag(image.atomic64, "atomic64");
		tag(image.paired_view != IR::ImageResource::NoIndirectImage, "paired");
		tag(image.dimension == Recompiler::Decoder::ImageDimension::Unknown, "unknown-dimension");
		tag(image.resource_class == IR::ImageResourceClass::Sampled && image.written, "written");
		if (indirect != nullptr) {
			tag(indirect->selector.has_value(), "selector");
			tag(indirect->pointer_table.has_value(), "pointer-table");
			tag(indirect->workgroup_axis != UINT32_MAX, "workgroup-axis");
			tag(!indirect->table_scalar, "vector-table");
			tag(indirect->table_array, "table-array");
			tag(!indirect->sources.empty(), "sources");
			tag(std::ranges::any_of(plan.info.buffers, [&](const auto& buffer) { return buffer.source == image.source; }),
			    "shared-buffer");
			tag(std::ranges::any_of(plan.info.samplers, [&](const auto& sampler) { return sampler.source == image.source; }),
			    "shared-sampler");
			tag(std::ranges::any_of(plan.info.images,
			                        [&](const auto& other) {
				                        return other.source == image.source &&
				                               (other.resource_class != IR::ImageResourceClass::Sampled || other.written ||
				                                other.atomic || other.r128 || other.mip_mode != IR::ImageMipMode::None);
			                        }) &&
			        image.resource_class == IR::ImageResourceClass::Sampled,
			    "shared-image");
		}
		return detail.empty() ? "plain" : detail;
	}

	static void CountImageRoots(const IR::ResourcePlan& plan, const Group& group, Tally& tally) {
		const auto           roots = plan.info.images.size();
		std::vector<uint8_t> unviewable(roots, 0u);
		for (const auto* module: group.recipes) {
			const auto data = DataImages(plan, module->specialization);
			for (uint32_t root = 0; root < roots; ++root)
				unviewable[root] |= data[root] == 0u && (IR::ComputeHeapImage(plan, root) || IR::ComputeBankImage(plan, root));
		}
		const bool keyed = std::ranges::any_of(std::views::iota(0u, static_cast<uint32_t>(roots)), [&](uint32_t index) {
			return unviewable[index] != 0u || (!IR::ComputeHeapImage(plan, index) && !IR::ComputeBankImage(plan, index));
		});
		if (roots != 0u) ++tally.image_roots["programs-with-images"];
		if (keyed) ++tally.image_roots["programs-keeping-image-fields"];
		std::set<std::string_view> classes;
		for (uint32_t index = 0; index < roots; ++index) {
			const bool data = IR::ComputeHeapImage(plan, index) || IR::ComputeBankImage(plan, index);
			if (data && unviewable[index] == 0u) continue;
			const auto kept_class = KeptImageClass(plan, index);
			classes.insert(kept_class);
			++tally.kept_roots[KeptImageLabel(plan, index)];
			if (g_list)
				std::printf("kept-image %016llx root %u %s\n", static_cast<unsigned long long>(group.key.program), index,
				            KeptImageLabel(plan, index).c_str());
		}
		for (const auto kept_class: classes) ++tally.kept_programs[std::string(kept_class)];
		for (uint32_t index = 0; index < roots; ++index)
			if (unviewable[index] != 0u) ++tally.image_roots["no-host-view"];
		for (uint32_t index = 0; index < roots; ++index) {
			const auto& image = plan.info.images[index];
			const auto* source = image.source < plan.descriptor_sources.size() ? &plan.descriptor_sources[image.source] : nullptr;
			const char* kind = IR::ComputeHeapImage(plan, index)              ? "heap"
			                   : IR::ComputeBankImage(plan, index)            ? "bank"
			                   : image.atomic                                 ? "atomic"
			                   : image.resource_class == IR::ImageResourceClass::Storage ? "storage"
			                   : image.mip_mode != IR::ImageMipMode::None     ? "dynamic-mip"
			                   : image.paired_view != IR::ImageResource::NoIndirectImage ? "paired-view"
			                   : source != nullptr && source->indirect_descriptor ? "indirect-form"
			                                                                      : "other";
			++tally.image_roots[kind];
		}
		std::vector<IR::ResourceSpecialization> before, after;
		for (const auto* module: group.recipes) {
			const auto& spec = module->specialization;
			auto        kept = WithoutDataImages(plan, spec);
			for (uint32_t index = 0; index < roots && index < spec.images.size(); ++index) {
				const auto& image = plan.info.images[index];
				if (image.resource_class != IR::ImageResourceClass::Storage) continue;
				const auto& view  = spec.images[index];
				const auto  stem  = std::string(image.atomic ? "atomic" : "storage");
				++tally.image_roots[stem + "-recipes"];
				if (view.conversion_format != Prospero::BufferFormat::kInvalid)
					++tally.image_roots[stem + "-conversion-" + std::to_string(static_cast<uint32_t>(view.conversion_format))];
				if (view.shader_swizzle != IR::ShaderImageIdentitySwizzle) ++tally.image_roots[stem + "-swizzled"];
				if (view.cube) ++tally.image_roots[stem + "-cube"];
				if (view.dimension != image.dimension) ++tally.image_roots[stem + "-other-dimension"];
				if (view.mip_count != 1u) ++tally.image_roots[stem + "-mips"];
				if (view.indirect_root != IR::ImageResource::NoIndirectImage) ++tally.image_roots[stem + "-banked-or-indirect"];
			}
			if (std::ranges::find(before, spec) == before.end()) before.push_back(spec);
			if (std::ranges::find(after, kept) == after.end()) after.push_back(std::move(kept));
		}
		tally.image_recipes_before += static_cast<int>(before.size());
		tally.image_recipes_after += static_cast<int>(after.size());
	}

	void Run(const Group& group, Tally& tally) const {
		const auto& key   = group.key;
		const auto& first = *group.recipes.front();
		const auto  text  = code.find(first.code_hash);
		if (text == code.end()) {
			++tally.missing;
			return;
		}
		auto input = std::get<ShaderComputeInputInfo>(first.input);
		auto options = StageCompileOptions(input, 0u);
		const std::vector<uint32_t> user_data(first.user_data_count);
		options.shader_hash                 = key.program;
		options.user_data                   = user_data;
		options.native_ray_tracing          = true;
		options.dump_ir                     = false;
		options.runtime_buffer_descriptors  = first.runtime_buffers;
		options.runtime_sampler_descriptors = first.runtime_samplers;
		std::optional<Recompiler::TranslateResult> translated_program;
		std::optional<Recompiler::ShaderSource>    kept_source;
		try {
			auto source = Recompiler::PrepareShaderSource(text->second, options);
			if (source.unsupported_call_pc != UINT32_MAX ||
			    (!source.calls.empty() && !Recompiler::LinkShaderSource(source, first.function_code))) {
				++tally.failed;
				return;
			}
			translated_program = Recompiler::TranslateProgram(source.linked ? source.linked->decoded : source.decoded, options);
			kept_source        = std::move(source);
		} catch (const std::exception&) {
			++tally.failed;
			return;
		}
		const bool calls = kept_source->HasCalls();
		const auto emit = [&](const Spec& shape, const std::string& name) -> size_t {
			if (spirv_dir.empty()) return 0;
			auto       copy   = Recompiler::TranslateProgram(kept_source->linked ? kept_source->linked->decoded : kept_source->decoded, options);
			const auto result = Recompiler::CompileProgram(std::move(copy), options, shape, 0);
			if (result.spirv.empty()) return 0;
			const auto words = std::as_bytes(std::span(key.static_state));
			const auto calls = std::as_bytes(std::span(key.function_code));
			const auto tag   = Fnv({reinterpret_cast<const uint8_t*>(words.data()), words.size()}) ^
			                 (Fnv({reinterpret_cast<const uint8_t*>(calls.data()), calls.size()}) * 31u) ^ key.user_data ^
			                 (key.runtime_buffers ? 0x100000000ull : 0u) ^ (key.runtime_samplers ? 0x200000000ull : 0u);
			std::ofstream out(spirv_dir + "/" + fmt::format("{:016x}.{:016x}", key.program, tag) + "." + name + ".spv",
			                  std::ios::binary);
			out.write(reinterpret_cast<const char*>(result.spirv.data()), static_cast<std::streamsize>(result.spirv.size() * 4u));
			return result.spirv.size();
		};
		auto plan = IR::ExtractResourcePlan(translated_program->program);
		if (adjust_plan) adjust_plan(plan);
		++tally.translated;
		CountImageRoots(plan, group, tally);
		if (count_buffer_recipes) {
			using Recipe = std::pair<uint32_t, Spec>;
			std::vector<Recipe> before;
			std::vector<Recipe> after;
			std::vector<Recipe> full;
			std::vector<Recipe> combined;
			std::vector<std::string> classes {"atomic", "storage", "dynamic-mip", "indirect-form", "no-host-view", "other"};
			for (uint32_t root = 0; root < plan.info.images.size(); ++root) {
				if ((IR::ComputeHeapImage(plan, root) || IR::ComputeBankImage(plan, root))) continue;
				auto label = KeptImageLabel(plan, root);
				if (std::ranges::find(classes, label) == classes.end()) classes.push_back(std::move(label));
			}
			std::vector<std::vector<Recipe>> combined_without(classes.size());
			for (const auto* recipe: group.recipes) {
				Recipe shape {recipe->push_data_cursor, recipe->specialization};
				if (std::ranges::find(before, shape) == before.end()) before.push_back(shape);
				if (IR::ResourceSpecializationFits(translated_program->program, shape.second))
					IR::ReadComputeBufferAddressesAtRunTime(plan, shape.second);
				Recipe without_images {shape.first, WithoutDataImages(plan, shape.second)};
				if (std::ranges::find(combined, without_images) == combined.end()) combined.push_back(std::move(without_images));
				for (size_t kind = 0; kind < classes.size(); ++kind) {
					Recipe without_class {shape.first, WithoutDataImages(plan, shape.second, classes[kind])};
					auto&  list = combined_without[kind];
					if (std::ranges::find(list, without_class) == list.end()) list.push_back(std::move(without_class));
				}
				if (std::ranges::find(after, shape) == after.end()) after.push_back(shape);
				if (IR::ResourceSpecializationFits(translated_program->program, recipe->specialization)) {
					shape.second = recipe->specialization;
					NormalizeManifestSpecialization(*recipe, plan, runtime_stride.contains(key.program), shape.second);
				}
				if (std::ranges::find(full, shape) == full.end()) full.push_back(std::move(shape));
			}
			tally.buffer_recipes_saved += before.size() - after.size();
			tally.buffer_recipes_shared += after.size() - full.size();
			CountBufferSurplus(plan, full, tally, false);
			CountBufferSurplus(plan, full, tally, true);
			if (!emit_recipes.empty()) {
				auto emit_options = StageCompileOptions(input, 32u);
				emit_options.shader_hash                 = key.program;
				emit_options.user_data                   = user_data;
				emit_options.native_ray_tracing          = true;
				emit_options.dump_ir                     = false;
				emit_options.runtime_buffer_descriptors  = first.runtime_buffers;
				emit_options.runtime_sampler_descriptors = first.runtime_samplers;
				const auto& decoded = kept_source->linked ? kept_source->linked->decoded : kept_source->decoded;
				for (uint32_t n = 0; n < (emit_first_only ? std::min<size_t>(full.size(), 1u) : full.size()); ++n) {
					if (!IR::ResourceSpecializationFits(translated_program->program, full[n].second)) continue;
					auto copy = Recompiler::TranslateProgram(decoded, emit_options);
					const auto result = Recompiler::CompileProgram(std::move(copy), emit_options, full[n].second, full[n].first);
					if (result.spirv.empty()) {
						tally.outcomes["emit-failed"]++;
						continue;
					}
					std::ofstream out(emit_recipes + "/" + fmt::format("{:016x}.u{}.c{}.{}", key.program, key.user_data,
					                                                  key.function_code.size(), n) + ".spv",
					                  std::ios::binary);
					out.write(reinterpret_cast<const char*>(result.spirv.data()),
					          static_cast<std::streamsize>(result.spirv.size() * 4u));
					tally.outcomes["emitted"]++;
					tally.generated += result.spirv.size();
				}
			}
			tally.buffer_image_recipes_saved += before.size() - combined.size();
			for (size_t kind = 0; kind < classes.size(); ++kind)
				tally.recipes_if_data[classes[kind]] += combined.size() - combined_without[kind].size();
			return;
		}
		if (verbose) {
			for (uint32_t b = 0; b < plan.control_flow.size(); ++b) {
				const auto& block = plan.control_flow[b];
				std::string sources;
				for (const auto source: block.sources) sources += " " + std::to_string(source);
				std::string images;
				for (const auto image: block.images) images += " " + std::to_string(image);
				std::string next;
				for (const auto successor: block.successors) next += " " + std::to_string(successor);
				const auto* condition = block.condition.IsEmpty() ? nullptr : block.condition.TryInstruction();
				std::printf("block %u condition %s successors%s sources%s images%s\n", b,
				            condition != nullptr ? std::string(magic_enum::enum_name(condition->GetOpcode())).c_str() : (block.condition.IsEmpty() ? "none" : "immediate"),
				            next.c_str(), sources.c_str(), images.c_str());
			}
			for (uint32_t i = 0; i < plan.info.images.size(); ++i) {
				const auto& image = plan.info.images[i];
				const auto& source = plan.descriptor_sources[image.source];
				if (!source.indirect_descriptor) continue;
				const auto& in = *source.indirect_descriptor;
				std::printf("image %u source %u %s table_source %u (dwords %u) offset %u immediate %u stride %u maximum %d mask %x key_count %d record_bytes %u\n",
				            i, image.source, IndirectKind(plan, image.source).c_str(), in.table_source,
				            plan.descriptor_sources[in.table_source].dword_count, in.table_offset, in.table_immediate,
				            in.table_stride, in.table_maximum ? static_cast<int>(*in.table_maximum) : -1, in.table_mask,
				            in.key_count.IsEmpty() ? 0 : 1, in.table_record_bytes);
			}
		}
		const bool stride_at_run_time = runtime_stride.contains(key.program);
		FakeHeap   heap;
		std::vector<Spec>                       ready;
		std::vector<std::tuple<Spec, uint32_t, const ManifestModule*>> bases;
		std::vector<std::tuple<Spec, uint32_t, const ManifestModule*>> every;
		std::vector<Spec>                                              shared_ready;
		std::vector<Spec>                                              unreproduced;
		bool                                                           emitted_all = false;
		for (const auto* recipe: group.recipes) {
			++tally.recipes;
			if (!IR::ResourceSpecializationFits(translated_program->program, recipe->specialization)) {
				tally.outcomes["recipe-does-not-fit"]++;
				tally.dead.push_back(recipe);
				continue;
			}
			auto expected = recipe->specialization;
			if (g_list) {
				std::string tables;
				for (uint32_t root = 0; root < plan.info.images.size() && root < expected.images.size(); ++root) {
					const auto& image = expected.images[root];
					if (image.table_capacity != 0u) tables += fmt::format(" r{}:t{}c{}", root, image.table, image.table_capacity);
					if (image.heap) tables += fmt::format(" r{}:heap", root);
				}
				const bool runtime = std::ranges::any_of(expected.buffers, [](const auto& buffer) {
					return (buffer.packed_stride & IR::RuntimeBufferFormat) != 0u;
				});
				std::printf("recipe-tables %016llx images %zu%s%s\n", static_cast<unsigned long long>(key.program),
				            expected.images.size(), tables.c_str(), runtime ? " fallback" : "");
			}
			if (stride_at_run_time) IR::ReadStridesAtRunTime(plan, expected);
			IR::ShareNullBufferVariants(plan, expected, stride_at_run_time);
			if (std::ranges::find(ready, expected) == ready.end()) ready.push_back(expected);
			if (IsShared(key.program, recipe->specialization) && std::ranges::find(shared_ready, expected) == shared_ready.end())
				shared_ready.push_back(expected);
			if (rebuild) tally.normalized.emplace_back(recipe, expected);
			const bool tables = std::ranges::any_of(plan.info.images, [&](const auto& image) {
				const auto& source = plan.descriptor_sources[image.source];
				return source.indirect_descriptor && source.indirect_descriptor->table_array;
			});
			const std::vector<uint32_t> sizes = tables ? std::vector<uint32_t> {0u, 65536u}
			                                           : std::vector<uint32_t> {0u};
			std::string failure;
			uint32_t    unresolved   = 0;
			bool        materialized = false;
			Spec        natural;
			Spec        game_key;
			bool        game_keyed     = false;
			uint32_t    chosen_entries = 0;
			IR::ResourceSnapshot kept;
			std::vector<Placement> kept_placements;
			for (const auto entries: sizes) {
				Dispatch dispatch;
				Composer composer {.plan = plan, .runtime_stride = stride_at_run_time, .table_entries = entries};
				ConfigureHeap(plan, expected, HeapPolicy::Recipe, heap);
				IR::SrtRuntime runtime {.read_specialization_memory = ReadGuest, .image_heap = &heap,
				                        .runtime_stride = stride_at_run_time};
				if (!composer.Compose(dispatch, expected, runtime)) {
					failure = "compose:" + dispatch.failure;
					t_guest = nullptr;
					break;
				}
				runtime.user_data = dispatch.user_data;
				t_guest           = &dispatch.guest;
				IR::ResourceSnapshot snapshot;
				Spec                 attempt;
				const bool done = IR::MaterializeResources(plan, runtime, snapshot, attempt);
				auto       game = runtime;
				game.runtime_compute_buffer_addresses = true;
				IR::ResourceSnapshot game_snapshot;
				Spec                 game_attempt;
				auto       recorded_roots    = std::exchange(heap.scalar_roots, std::nullopt);
				auto       recorded_profiles = std::exchange(heap.table_profiles, std::nullopt);
				const bool game_done = done && IR::MaterializeResources(plan, game, game_snapshot, game_attempt);
				heap.scalar_roots    = std::move(recorded_roots);
				heap.table_profiles  = std::move(recorded_profiles);
				t_guest = nullptr;
				if (g_trace)
					std::fprintf(stderr, "entries %u materialized %d difference %s\n", entries, done ? 1 : 0,
					             done ? DescribeDifference(attempt, expected).c_str() : "-");
				if (!done) {
					if (!materialized) failure = "materialize-failed";
					continue;
				}
				if (!materialized || attempt == expected) {
					chosen_entries  = entries;
					kept            = snapshot;
					kept_placements = dispatch.placements;
					natural      = std::move(attempt);
					game_key     = std::move(game_attempt);
					game_keyed   = game_done;
					unresolved   = dispatch.unresolved;
					materialized = true;
					failure.clear();
				}
				if (natural == expected) break;
			}
			if (!materialized) {
				tally.outcomes[failure]++;
				if (g_list) std::printf("failed %016llx %s\n", static_cast<unsigned long long>(key.program), failure.c_str());
				continue;
			}
			if (g_spirv_all && !emitted_all) emitted_all = emit(natural, "all") != 0u;
			{
				const auto& runtime_key  = game_key;
				auto        recorded_key = expected;
				std::string refusal;
				++tally.runtime_keys;
				if (!game_keyed) {
					tally.runtime_key_differences[(calls ? "calls " : "") + std::string("run-time key not materialized")]++;
				} else if (!ResolveManifestSpecialization(*recipe, translated_program->program, plan, recorded_key, refusal)) {
					tally.runtime_key_differences[(calls ? "calls " : "") + std::string("recorded recipe refused: ") + refusal]++;
				} else if (runtime_key == recorded_key) {
					++tally.runtime_keys_agree;
				} else {
					const auto difference = DescribeDifference(runtime_key, recorded_key);
					tally.runtime_key_differences[(calls ? "calls " : "") + difference]++;
					if (g_list) {
						const bool kept = std::ranges::any_of(std::views::iota(0u, static_cast<uint32_t>(plan.info.images.size())),
						                                      [&](uint32_t root) {
							                                      return !IR::ComputeHeapImage(plan, root) &&
							                                             !IR::ComputeBankImage(plan, root);
						                                      });
						std::printf("runtime-key-differs %016llx %s%s%s\n", static_cast<unsigned long long>(key.program),
						            difference.c_str(), kept ? " keeps-image-fields" : "", calls ? " calls" : "");
					}
				}
			}
			if (natural == expected) {
				++tally.exact;
				tally.outcomes["exact"]++;
				if (bases.size() < bases_per_program) bases.emplace_back(expected, chosen_entries, recipe);
				if (leave_one_out) every.emplace_back(expected, chosen_entries, recipe);
				if (shared_recipes != nullptr && g_list) std::printf("recipe %016llx %s reproduced\n", static_cast<unsigned long long>(key.program),
				                                                   IsShared(key.program, recipe->specialization) ? "shared" : "new");
				continue;
			}
			const auto difference = DescribeDifference(natural, expected);
			tally.differences[difference]++;
			if (g_list)
				std::printf("differs %016llx %s unresolved %u\n", static_cast<unsigned long long>(key.program), difference.c_str(),
				            unresolved);
			tally.outcomes[unresolved != 0 ? "differs-unresolved" : "differs"]++;
			unreproduced.push_back(expected);
			if (shared_recipes != nullptr && g_list)
				std::printf("recipe %016llx %s not-reproduced %s\n", static_cast<unsigned long long>(key.program),
				            IsShared(key.program, recipe->specialization) ? "shared" : "new", difference.c_str());
			if (verbose) {
				std::printf("program %016llx difference %s unresolved %u buffers %zu/%zu images %zu/%zu\n",
				            static_cast<unsigned long long>(key.program), difference.c_str(), unresolved,
				            natural.buffers.size(), expected.buffers.size(), natural.images.size(), expected.images.size());
				uint32_t shown = 0;
				for (size_t i = 0; i < std::min(natural.buffers.size(), expected.buffers.size()) && shown < 6; ++i) {
					if (natural.buffers[i] == expected.buffers[i]) continue;
					Spec a, b;
					a.buffers = {natural.buffers[i]};
					b.buffers = {expected.buffers[i]};
					std::printf("  buffer %zu want%s got%s\n", i, SpecText(*recipe, b).c_str(), SpecText(*recipe, a).c_str());
					const auto source = plan.info.buffers[i].source;
					const auto placed = std::ranges::find(kept_placements, source, &Placement::source);
					std::printf("    source %u formatted %d scalar %d live %08x %08x %08x %08x placed %08x %08x %08x %08x\n", source,
					            plan.info.buffers[i].formatted ? 1 : 0, plan.info.buffers[i].scalar ? 1 : 0,
					            kept.buffers[i].dwords[0], kept.buffers[i].dwords[1], kept.buffers[i].dwords[2], kept.buffers[i].dwords[3],
					            placed != kept_placements.end() ? placed->words[0] : 0u, placed != kept_placements.end() ? placed->words[1] : 0u,
					            placed != kept_placements.end() ? placed->words[2] : 0u, placed != kept_placements.end() ? placed->words[3] : 0u);
					++shown;
				}
				for (size_t i = 0; i < std::min(natural.images.size(), expected.images.size()) && shown < 12; ++i) {
					if (natural.images[i] == expected.images[i]) continue;
					Spec a, b;
					a.images = {natural.images[i]};
					b.images = {expected.images[i]};
					std::printf("  image %zu want%s got%s\n", i, SpecText(*recipe, b).c_str(), SpecText(*recipe, a).c_str());
					++shown;
				}
			}
		}
		if (!serve) return;
		if (ready.empty() || bases.empty()) {
			++tally.unbenched;
			tally.unbenched_programs.insert(key.program);
			if (g_list)
				std::printf("unbenched %016llx recipes %zu ready %zu calls %d\n", static_cast<unsigned long long>(key.program),
				            group.recipes.size(), ready.size(), calls ? 1 : 0);
			return;
		}
		++tally.benched;
		for (const auto& [left, left_entries, left_recipe]: every) {
			if (shared_recipes != nullptr && IsShared(key.program, left_recipe->specialization)) continue;
			Realized dispatch;
			const Mutation original {.family = "base", .target = left, .entries = left_entries};
			if (!Realize(plan, stride_at_run_time, original, dispatch)) continue;
			std::vector<Spec> others;
			for (const auto& spec: ready)
				if (!(spec == left)) others.push_back(spec);
			if (shared_recipes != nullptr) others = shared_ready;
			size_t     left_fallback = SIZE_MAX;
			Spec       fallback_shape;
			for (const auto& [other, other_entries, other_recipe]: every) {
				if (other == left || calls || !IsShared(key.program, other_recipe->specialization)) continue;
				Realized first;
				const Mutation from {.family = "base", .target = other, .entries = other_entries};
				if (!Realize(plan, stride_at_run_time, from, first) || !IR::GenericComputeVariants() ||
				    !IR::NeedsComputeFallback(plan, first.natural))
					break;
				std::vector<const Spec*> recorded;
				for (const auto& spec: others) recorded.push_back(&spec);
				IR::ResourceSnapshot snapshot;
				t_guest          = &first.dispatch.guest;
				const bool built = IR::MaterializeFallbackResources(plan, first.runtime, snapshot, fallback_shape, recorded);
				t_guest          = nullptr;
				if (built && !(fallback_shape == first.natural)) {
					left_fallback = others.size();
					others.push_back(fallback_shape);
				}
				break;
			}
			if (others.empty()) continue;
			const auto verdict = Serve(plan, others, left_fallback, true, calls, dispatch);
			tally.left_out[verdict.kind]++;
			if (verdict.kind != "ATTENTE") continue;
			const auto difference = left_fallback != SIZE_MAX ? DescribeDifference(left, fallback_shape) : std::string("no-fallback");
			tally.left_out_waits[difference]++;
			if (g_list)
				std::printf("leftout %016llx %s | %s\n", static_cast<unsigned long long>(key.program), verdict.refusal.c_str(),
				            difference.c_str());
		}
		auto   with_fallback = ready;
		size_t fallback      = SIZE_MAX;
		{
			auto chosen_base = bases.begin();
			if (g_fallback_largest)
				for (auto it = bases.begin(); it != bases.end(); ++it)
					if (std::get<0>(*it).images.size() > std::get<0>(*chosen_base).images.size()) chosen_base = it;
			const auto& [first_base, first_entries, first_recipe] = *chosen_base;
			Realized first;
			const Mutation original {.family = "base", .target = first_base, .entries = first_entries};
			if (!calls && Realize(plan, stride_at_run_time, original, first) && IR::GenericComputeVariants() &&
			    IR::NeedsComputeFallback(plan, first.natural)) {
				std::vector<const Spec*> recorded;
				if (!fresh_fallback)
					for (const auto& spec: ready) recorded.push_back(&spec);
				IR::ResourceSnapshot fallback_snapshot;
				Spec                 shape;
				t_guest = &first.dispatch.guest;
				const bool built = IR::MaterializeFallbackResources(plan, first.runtime, fallback_snapshot, shape, recorded);
				t_guest = nullptr;
				if (built && shape != first.natural) {
					const auto found = std::ranges::find(with_fallback, shape);
					fallback         = static_cast<size_t>(found - with_fallback.begin());
					if (found == with_fallback.end()) {
						with_fallback.push_back(shape);
						++tally.fallbacks;
						const bool written_runtime = std::ranges::any_of(
						    std::views::iota(0u, static_cast<uint32_t>(std::min(shape.buffers.size(), plan.info.buffers.size()))),
						    [&](uint32_t i) {
							    return plan.info.buffers[i].written && (shape.buffers[i].packed_stride & IR::RuntimeBufferFormat) != 0u;
						    });
						const bool banked = std::ranges::any_of(shape.images, [](const Spec::Image& image) {
							return image.indirect_root != IR::ImageResource::NoIndirectImage &&
							       image.indirect_mapping_offset == IR::RuntimeImageBank;
						});
						if ((written_runtime || banked) && !spirv_dir.empty()) {
							tally.spirv_natural += emit(first.natural, "natural");
							tally.spirv_fallback += emit(shape, "fallback");
							++tally.spirv_programs;
						}
						if (rebuild) {
							auto added           = *first_recipe;
							added.specialization = shape;
							added.from_assets    = false;
							tally.fallback_recipes.push_back(std::move(added));
						}
					}
				}
			}
		}
		if (g_trace) {
			for (const auto& mem: plan.memory_info) {
				if (mem.kind != IR::ResourceKind::Buffer || !mem.formatted) continue;
				std::fprintf(stderr, "formatted access buffer %u bits %u dwords %u typed %d written %d read %d\n", mem.resource,
				             mem.data_bits, mem.data_dwords, mem.typed ? 1 : 0,
				             mem.resource < plan.info.buffers.size() && plan.info.buffers[mem.resource].written ? 1 : 0,
				             mem.resource < plan.info.buffers.size() && plan.info.buffers[mem.resource].read ? 1 : 0);
			}
		}
		if (g_list) {
			for (const auto& spec: unreproduced) {
				std::string nearest = "none";
				size_t      fewest  = SIZE_MAX;
				for (const auto& other: ready) {
					if (other == spec) continue;
					const auto text   = DescribeDifference(spec, other);
					const auto fields = static_cast<size_t>(std::ranges::count(text, '+')) + 1u;
					if (fields < fewest) {
						fewest  = fields;
						nearest = text;
					}
				}
				std::printf("unreproduced %016llx fallback %s | nearest %s\n", static_cast<unsigned long long>(key.program),
				            fallback != SIZE_MAX ? DescribeDifference(spec, with_fallback[fallback]).c_str() : "none",
				            nearest.c_str());
			}
		}
		tally.served_by_fallback += fallback != SIZE_MAX;
		for (const auto& [base, entries, base_recipe]: bases) {
			Realized base_realized;
			const Mutation original {.family = "base", .target = base, .entries = entries};
			if (!Realize(plan, stride_at_run_time, original, base_realized)) continue;
			for (const auto& mutation:
			     Mutations(plan, base, entries, ready, stride_at_run_time, vary ? variant_limit : 0u, &tally.truncated)) {
				++tally.generated;
				Realized realized;
				if (!Realize(plan, stride_at_run_time, mutation, realized)) {
					tally.unrealized[mutation.family]++;
					continue;
				}
				if (realized.natural == base_realized.natural) {
					tally.no_effect[mutation.family]++;
					continue;
				}
				++tally.variants;
				++tally.variant_families[mutation.family];
				for (uint32_t scenario = 0; scenario < 3; ++scenario) {
					const auto verdict = Serve(plan, scenario == 0 ? ready : with_fallback, scenario == 0 ? SIZE_MAX : fallback,
					                           scenario == 1, calls, realized);
					tally.verdicts[scenario][verdict.kind]++;
					if (scenario == 1 && verdict.table_descriptors != 0u) {
						tally.table_serves++;
						tally.table_descriptors += verdict.table_descriptors;
						tally.table_descriptors_max = std::max(tally.table_descriptors_max, verdict.table_descriptors);
					}
					if (verdict.kind != "ATTENTE") continue;
					auto& family = tally.waits[scenario][mutation.family];
					family.variants++;
					family.programs.insert(key.program);
					family.refusals[verdict.refusal]++;
					if (family.examples.size() < 4)
						family.examples.push_back(fmt::format("{:016x}", key.program));
					if (g_trace && scenario == 1 && fallback != SIZE_MAX) {
						const auto roots = static_cast<uint32_t>(plan.info.images.size());
						const auto describe = [&](const Spec& spec) {
							std::string text;
							for (uint32_t root = 0; root < roots && root < spec.images.size(); ++root) {
								const auto& image = spec.images[root];
								if (image.indirect_root != root && image.table_capacity == 0u) {
									const auto& info = plan.info.images[root];
									text += fmt::format(" r{}:direct/class{}/w{}/a{}/mip{}/r128{}/d{}/n{}c{}/cf{}/sd{}/sw{:x}", root,
									                    static_cast<int>(info.resource_class), info.written ? 1 : 0, info.atomic ? 1 : 0,
									                    static_cast<int>(info.mip_mode), info.r128 ? 1 : 0, static_cast<int>(image.dimension),
									                    static_cast<int>(image.numeric_class), image.cube ? 1 : 0,
									                    static_cast<int>(image.conversion_format), static_cast<int>(image.srgb_decode),
									                    image.shader_swizzle);
									continue;
								}
								text += fmt::format(" r{}:{}{}/ir{}/im{}/is{}/tc{}/tm{}/n{}c{}", root, image.heap ? "heap" : "",
								                    image.table_capacity != 0u ? "table" : "", image.indirect_root,
								                    image.indirect_mapping_offset, image.indirect_search_iterations,
								                    image.table_capacity, image.table_mapping_offset,
								                    ChildrenOf(spec, roots, root).size(), static_cast<int>(image.numeric_class));
								if (image.heap || image.table_capacity != 0u) {
									const auto children = ChildrenOf(spec, roots, root);
									const auto& view    = children.empty() ? image : spec.images[children.front()];
									text += fmt::format("[d{}cube{}dg{}cf{}sw{:x}sd{}m{}te{:x}t{}n{}]", static_cast<int>(view.dimension),
									                    view.cube ? 1 : 0, view.skip_degamma ? 1 : 0,
									                    static_cast<int>(view.conversion_format), view.shader_swizzle,
									                    static_cast<int>(view.srgb_decode), view.mip_count, image.table_entry_mask,
									                    image.table, static_cast<int>(view.numeric_class));
								}
							}
							return text + fmt::format(" images={} flat={}", spec.images.size(), 0);
						};
						std::fprintf(stderr, "%s %s\n  natural %s flat %zu\n  fallback%s\n", mutation.family.c_str(), verdict.refusal.c_str(),
						             describe(realized.natural).c_str(), realized.snapshot.flattened_srt.size(),
						             describe(with_fallback[fallback]).c_str());
					}
					if (g_list)
						std::printf("wait %u %016llx %s %s | %s | fallback %d\n", scenario, static_cast<unsigned long long>(key.program),
						            mutation.family.c_str(), verdict.refusal.c_str(), mutation.detail.c_str(),
						            fallback != SIZE_MAX ? 1 : 0);
				}
			}
		}
	}
};

constexpr std::array<uint32_t, 31> SelfTestWords {
    0xf4080600u, 0xfa000100u, 0x7e080d00u, 0x060808f0u, 0x100808ffu, 0x3c800000u, 0x7e0a02f0u, 0x340c0084u,
    0x7e100280u, 0x7e120280u, 0x7e140280u, 0x7e160280u, 0xbe830380u, 0xbf0a0203u, 0xbf84000du, 0x8f248503u,
    0xf40c0200u, 0x48000000u, 0xbf8cc07fu, 0xf09c0f08u, 0x00c20004u, 0xbf8c3f70u, 0x3a100108u, 0x3a120309u,
    0x3a14050au, 0x3a16070bu, 0x80038103u, 0xbf82fff1u, 0xe0781000u, 0x80010806u, 0xbf810000u,
};

int SelfTest(uint32_t threads) {
	int  failures = 0;
	const auto check = [&](bool condition, const std::string& what) {
		if (condition) return;
		std::fprintf(stderr, "FAILED: %s\n", what.c_str());
		++failures;
	};
	IR::ConfigureRecompiler();
	IR::SetSrtWalkerGuestMemory({.page = WalkerPage, .read = WalkerRead});
	ShaderComputeInputInfo info {};
	info.wave_size          = 64;
	info.host_subgroup_size = 64;
	info.threads_num[0]     = 64;
	info.threads_num[1]     = 1;
	info.threads_num[2]     = 1;
	info.thread_ids_num     = 1;
	constexpr uint64_t TablesProgram    = 0x5e1fu;
	constexpr uint64_t HeapProgram      = 0x5e2fu;
	constexpr uint64_t TableOnlyProgram = 0x5e3fu;
	std::unordered_map<uint64_t, std::vector<uint32_t>> code;
	code[TablesProgram]    = {SelfTestWords.begin(), SelfTestWords.end()};
	code[HeapProgram]      = {SelfTestWords.begin(), SelfTestWords.end()};
	code[TableOnlyProgram] = {SelfTestWords.begin(), SelfTestWords.end()};
	auto options = StageCompileOptions(info, 0u);
	const std::vector<uint32_t> zeros(16);
	options.shader_hash        = TablesProgram;
	options.user_data          = zeros;
	options.native_ray_tracing = true;
	options.dump_ir            = false;
	const auto source          = Recompiler::PrepareShaderSource(code[TablesProgram], options);
	auto       translated      = Recompiler::TranslateProgram(source.decoded, options);
	const auto adjust          = [](IR::ResourcePlan& plan) {
		if (plan.info.images.size() != 1 || plan.info.buffers.empty()) return;
		auto& indirect = plan.descriptor_sources[plan.info.images.front().source].indirect_descriptor;
		if (!indirect) return;
		indirect->table_source = plan.info.buffers.front().source;
		indirect->table_array  = true;
		indirect->table_mask   = 0x3ffffu;
		indirect->table_offset = 0;
	};
	auto plan = IR::ExtractResourcePlan(translated.program);
	adjust(plan);
	const auto record = [&](uint64_t program, uint32_t textures, bool heap_accepts, uint32_t bounds) {
		constexpr uint64_t Table = 0x0000004100000100ull;
		Guest    guest;
		FakeHeap heap;
		heap.mode = heap_accepts ? HeapMode::Accept : HeapMode::Refuse;
		const Spec::Image texture {.numeric_class = Prospero::TextureNumericClass::Float,
		                           .dimension     = Recompiler::Decoder::ImageDimension::Dim2D};
		for (uint32_t entry = 0; entry < textures; ++entry) {
			const auto words = EncodeImage(texture, guest.Image());
			for (uint32_t word = 0; word < 8u; ++word) guest.Store(Table + entry * 32u + word * 4u, words[word]);
		}
		std::vector<uint32_t> user(16);
		user[0] = user[4] = static_cast<uint32_t>(Table);
		user[1] = user[5] = static_cast<uint32_t>(Table >> 32u);
		user[2] = textures;
		user[6] = textures * 32u;
		user[7] = 0xfacu | (20u << 12u) | (1u << 24u) | (bounds << 28u);
		IR::SrtRuntime runtime {.user_data = user, .read_specialization_memory = ReadGuest, .image_heap = &heap,
		                        .runtime_stride = true};
		IR::ResourceSnapshot snapshot;
		ManifestModule       module {.stage = ShaderType::Compute, .code_hash = program, .user_data_count = 16};
		module.input = info;
		t_guest      = &guest;
		const bool done = IR::MaterializeResources(plan, runtime, snapshot, module.specialization);
		t_guest = nullptr;
		check(done, fmt::format("recipe with {} textures materializes", textures));
		return module;
	};
	std::vector<ManifestModule> modules;
	modules.push_back(record(TablesProgram, 3u, true, 3u));
	modules.push_back(record(TablesProgram, 300u, true, 3u));
	modules.push_back(record(TablesProgram, 3u, true, 3u));
	modules.push_back(record(HeapProgram, 3u, true, 3u));
	const auto refused = record(TableOnlyProgram, 3u, false, 3u);
	if (g_trace) {
		for (const auto& module: modules) std::fprintf(stderr, "recipe%s\n", SpecText(module, module.specialization).c_str());
		std::fprintf(stderr, "refused recipe%s\n", SpecText(refused, refused.specialization).c_str());
		for (uint32_t i = 0; i < plan.info.images.size(); ++i)
			std::fprintf(stderr, "image %u kind %s\n", i, plan.descriptor_sources[plan.info.images[i].source].indirect_descriptor ? IndirectKind(plan, plan.info.images[i].source).c_str() : "direct");
	}
	check(std::ranges::all_of(modules,
	                          [](const ManifestModule& module) {
		                          return !module.specialization.images.empty() && module.specialization.images[0].heap &&
		                                 module.specialization.images[0].table_capacity == 0u;
	                          }),
	      "every table recipe recorded while the heap accepts takes the heap form, without a capacity tier");
	check(std::ranges::all_of(modules,
	                          [&](const ManifestModule& module) {
		                          return module.specialization == modules.front().specialization;
	                          }),
	      "table size and table contents leave one module");
	check(!refused.specialization.images.empty() && !refused.specialization.images[0].heap &&
	          refused.specialization.images[0].table_capacity != 0u,
	      "a table the heap refuses takes the exact path with its descriptors, not a null heap slot");
	std::unordered_set<uint64_t> runtime_stride {TablesProgram, HeapProgram};
	std::vector<Group> groups(2);
	for (const auto& module: modules) {
		auto& group = groups[module.code_hash == TablesProgram ? 0 : 1];
		group.key   = {.program = module.ProgramHash(), .user_data = module.user_data_count};
		BuildStageStaticKey(std::get<ShaderComputeInputInfo>(module.input), group.key.static_state);
		group.recipes.push_back(&module);
	}
	const Bench bench {.code = code, .runtime_stride = runtime_stride, .serve = true, .adjust_plan = adjust,
	                   .bases_per_program = 1};
	Tally tables;
	Tally heap_only;
	bench.Run(groups[0], tables);
	bench.Run(groups[1], heap_only);
	const std::array<const Tally*, 2> tallies {&tables, &heap_only};
	check(tables.recipes == 3 && tables.exact == 3 && heap_only.recipes == 1 && heap_only.exact == 1,
	      "every synthetic recipe is reproduced exactly");
	const auto refusing = [](const std::string& family) { return family.find("heap-refuse") != std::string::npos; };
	if (g_trace) {
		for (const auto* tally: tallies) {
			std::fprintf(stderr, "generated %zu variants %d fallbacks %d served by fallback %d; without effect:", tally->generated,
			             tally->variants, tally->fallbacks, tally->served_by_fallback);
			for (const auto& [family, count]: tally->no_effect) std::fprintf(stderr, " %s %d", family.c_str(), count);
			std::fprintf(stderr, "; not realized:");
			for (const auto& [family, count]: tally->unrealized) std::fprintf(stderr, " %s %d", family.c_str(), count);
			std::fprintf(stderr, "\n");
		}
	}
	check(std::ranges::all_of(tallies, [](const Tally* tally) { return tally->generated > 10; }),
	      "the bench produces varied dispatches");
	check(std::ranges::all_of(tallies,
	                          [](const Tally* tally) {
		                          return tally->no_effect.contains("heap-accept") && tally->variant_families.contains("heap-refuse");
	                          }),
	      "the heap accepting the table leaves the module unchanged, the heap refusing it takes the exact path");
	check(std::ranges::all_of(tallies,
	                          [&](const Tally* tally) {
		                          return std::ranges::all_of(tally->variant_families,
		                                                     [&](const auto& family) { return refusing(family.first); });
	                          }),
	      "no change of image descriptors or table size makes another module, only a refusing heap does");
	check(std::ranges::all_of(tallies, [](const Tally* tally) { return tally->fallbacks == 0 && tally->served_by_fallback == 0; }),
	      "no program needs a fallback variant");
	check(std::ranges::all_of(tallies,
	                          [&](const Tally* tally) {
		                          return std::ranges::all_of(tally->waits, [&](const auto& waits) {
			                          return std::ranges::all_of(waits, [&](const auto& family) { return refusing(family.first); });
		                          });
	                          }),
	      "no dispatch waits for a module, with or without a fallback, unless the heap refuses its table");
	for (uint32_t scenario = 0; scenario < 3; ++scenario) {
		for (const auto* tally: tallies) {
			for (const auto& [family, stats]: tally->waits[scenario]) {
				std::printf("scenario %u %s waits %d (%s)\n", scenario, family.c_str(), stats.variants,
				            stats.refusals.empty() ? "" : stats.refusals.begin()->first.c_str());
			}
		}
	}
	check(SelfTestPrepareCoverage(), "prepare coverage handles linked compute functions and distinguishes function codes");
	(void)threads;
	if (failures == 0) std::printf("kyty_shim_variant_bench: ok\n");
	return failures == 0 ? 0 : 1;
}

}

int main(int argc, char** argv) {
	if (argc >= 2 && std::string_view(argv[1]) == "--self-test") return SelfTest(1);
	if (argc >= 2 && std::string_view(argv[1]) == "--dry-run") {
		if (argc < 5) {
			std::fprintf(stderr, "usage: kyty_variant_bench --dry-run MANIFEST CODE REFERENCE.shaders "
			                     "[--history LOG]... [--threads N] [--cold] [--table-limit N] "
			                     "[--sampler-limit N] [--rt-oracle N] [--rt-emulation] [--no-native-rt] [--spirv DIR]\n");
			return 2;
		}
		return RunShaderDryRun(argc, argv, ReadAll(argv[2]), ReadStore(ReadAll(argv[3])));
	}
	if (argc >= 2 && std::string_view(argv[1]) == "--prepare-coverage") return RunPrepareCoverage(argc, argv);
	if (argc >= 2 && std::string_view(argv[1]) == "--census") {
		IR::SetSrtWalkerGuestMemory({.page = WalkerPage, .read = WalkerRead});
		return RunKeyCensus(argc, argv);
	}
	if (argc < 3) {
		std::fprintf(stderr, "usage: kyty_variant_bench manifest store [--program H] [--threads N] [--serve] [--bases N] [--count-buffer-recipes] [--emit-recipes dir [--largest N] [--first-recipe] [--programs list]]\n");
		return 2;
	}
	uint64_t only    = 0;
	uint32_t threads = 1;
	bool     serve   = false;
	bool     count_buffer_recipes = false;
	std::string emit_recipes;
	std::unordered_set<uint64_t> programs;
	size_t      largest = 0;
	bool        first_recipe = false;
	size_t   bases   = 3;
	std::string rebuild;
	std::string spirv;
	int         max_waits     = -1;
	bool        gate_seen     = false;
	bool        leave_one_out = false;
	bool        fresh_fallback = false;
	std::string against;
	uint32_t    gate_scenario = 1;
	std::string baseline;
	std::string write_baseline;
	double      max_ratio     = 0.05;
	double      min_covered   = 0.85;
	int         max_unbenched = -1;
	for (int i = 3; i < argc; ++i) {
		const std::string_view arg = argv[i];
		if (arg == "--program" && i + 1 < argc) only = std::stoull(argv[++i], nullptr, 16);
		else if (arg == "--threads" && i + 1 < argc) threads = static_cast<uint32_t>(std::stoul(argv[++i]));
		else if (arg == "--serve") serve = true;
		else if (arg == "--count-buffer-recipes") count_buffer_recipes = true;
		else if (arg == "--emit-recipes" && i + 1 < argc) {
			count_buffer_recipes = true;
			emit_recipes         = argv[++i];
		} else if (arg == "--largest" && i + 1 < argc) {
			largest = std::stoul(argv[++i]);
		} else if (arg == "--first-recipe") {
			first_recipe = true;
		} else if (arg == "--programs" && i + 1 < argc) {
			std::ifstream list(argv[++i]);
			std::string   line;
			while (std::getline(list, line))
				if (!line.empty()) programs.insert(std::stoull(line, nullptr, 16));
		}
		else if (arg == "--bases" && i + 1 < argc) bases = std::stoul(argv[++i]);
		else if (arg == "--rebuild" && i + 1 < argc) rebuild = argv[++i];
		else if (arg == "--spirv" && i + 1 < argc) spirv = argv[++i];
		else if (arg == "--max-waits" && i + 1 < argc) max_waits = std::stoi(argv[++i]);
		else if (arg == "--gate-seen") gate_seen = true;
		else if (arg == "--leave-one-out") leave_one_out = true;
		else if (arg == "--fresh-fallback") fresh_fallback = true;
		else if (arg == "--runtime-tables") IR::SetRuntimeImageTableLimit(RuntimeTableDescriptors);
		else if (arg == "--heap-candidates" && i + 1 < argc) g_heap_candidates = static_cast<uint32_t>(std::stoul(argv[++i]));
		else if (arg == "--against" && i + 1 < argc) against = argv[++i];
		else if (arg == "--baseline" && i + 1 < argc) baseline = argv[++i];
		else if (arg == "--write-baseline" && i + 1 < argc) write_baseline = argv[++i];
		else if (arg == "--max-ratio" && i + 1 < argc) max_ratio = std::stod(argv[++i]);
		else if (arg == "--min-covered" && i + 1 < argc) min_covered = std::stod(argv[++i]);
		else if (arg == "--max-unbenched" && i + 1 < argc) max_unbenched = std::stoi(argv[++i]);
		else if (arg == "--gate-scenario" && i + 1 < argc) gate_scenario = std::min<uint32_t>(std::stoul(argv[++i]), 2u);
	}
	IR::ConfigureRecompiler();
	IR::SetSrtWalkerGuestMemory({.page = WalkerPage, .read = WalkerRead});
	const auto manifest_bytes = ReadAll(argv[1]);
	const auto code           = ReadStore(ReadAll(argv[2]));
	PipelineManifest manifest;
	uint32_t         skipped = 0;
	if (!LoadManifest(manifest_bytes, manifest, &skipped)) return 3;
	std::unordered_set<uint64_t> runtime_stride;
	for (const auto& module: manifest.modules) {
		if (module.stage != ShaderType::Compute) continue;
		if (std::ranges::any_of(module.specialization.buffers,
		                        [](const auto& buffer) { return IR::HasRuntimeStride(buffer.packed_stride); }))
			runtime_stride.insert(module.ProgramHash());
	}
	std::map<uint64_t, std::vector<Spec>> shared;
	if (!against.empty()) {
		PipelineManifest reference;
		uint32_t         reference_skipped = 0;
		if (!LoadManifest(ReadAll(against.c_str()), reference, &reference_skipped)) return 3;
		for (const auto& module: reference.modules)
			if (module.stage == ShaderType::Compute) shared[module.ProgramHash()].push_back(module.specialization);
	}
	if (largest != 0u) {
		std::vector<std::pair<size_t, uint64_t>> sizes;
		std::unordered_set<uint64_t>             seen;
		for (const auto& module: manifest.modules) {
			if (module.stage != ShaderType::Compute || !seen.insert(module.ProgramHash()).second) continue;
			const auto found = code.find(module.code_hash);
			if (found != code.end()) sizes.emplace_back(found->second.size(), module.ProgramHash());
		}
		std::ranges::sort(sizes, std::greater {});
		for (size_t i = 0; i < sizes.size() && programs.size() < largest; ++i) programs.insert(sizes[i].second);
	}
	std::map<GroupKey, Group> grouped;
	for (const auto& module: manifest.modules) {
		if (module.stage != ShaderType::Compute) continue;
		if (only != 0u && module.ProgramHash() != only) continue;
		if (!programs.empty() && !programs.contains(module.ProgramHash())) continue;
		const auto& input = std::get<ShaderComputeInputInfo>(module.input);
		GroupKey key {.program = module.ProgramHash(), .user_data = module.user_data_count,
		              .runtime_buffers = module.runtime_buffers, .runtime_samplers = module.runtime_samplers,
		              .function_code = module.function_code};
		BuildStageStaticKey(input, key.static_state);
		auto& group = grouped[key];
		group.key   = key;
		group.recipes.push_back(&module);
	}
	std::vector<const Group*> groups;
	for (const auto& [key, group]: grouped) groups.push_back(&group);
	{
		std::map<uint64_t, std::pair<int, int>> queues;
		uint32_t recorded_async = 0;
		for (const auto& module: manifest.modules) {
			if (module.stage != ShaderType::Compute) continue;
			const auto& input = std::get<ShaderComputeInputInfo>(module.input);
			auto&       entry = queues[module.ProgramHash()];
			(input.async_compute ? entry.first : entry.second)++;
			recorded_async += input.async_compute;
		}
		uint32_t both = 0, kept = 0;
		for (const auto& [program, counts]: queues) {
			if (counts.first == 0 || counts.second == 0) continue;
			++both;
		}
		std::printf("queues: %u recipes recorded on the asynchronous queue; %u programs recorded on both queues, of which %u "
		            "depend on the queue and keep two keys\n", recorded_async, both, kept);
	}
	std::printf("modules %zu skipped %u compute groups %zu\n", manifest.modules.size(), skipped, groups.size());
	const Bench           bench {.code = code, .runtime_stride = runtime_stride,
	                             .count_buffer_recipes = count_buffer_recipes, .emit_recipes = emit_recipes, .emit_first_only = first_recipe, .verbose = only != 0u && !serve,
	                             .serve = serve || !rebuild.empty() || !spirv.empty(), .rebuild = !rebuild.empty(),
	                             .vary = serve, .spirv_dir = spirv, .bases_per_program = bases,
	                             .leave_one_out = leave_one_out, .shared_recipes = against.empty() ? nullptr : &shared,
	                             .fresh_fallback = fresh_fallback};
	std::atomic<size_t>   next {0};
	std::vector<Tally>    tallies(std::max(threads, 1u));
	std::vector<std::thread> workers;
	for (uint32_t worker = 0; worker < tallies.size(); ++worker) {
		workers.emplace_back([&, worker] {
			for (size_t index = next++; index < groups.size(); index = next++) bench.Run(*groups[index], tallies[worker]);
		});
	}
	for (auto& worker: workers) worker.join();
	Tally total;
	for (const auto& tally: tallies) total.Merge(tally);
	if (count_buffer_recipes) {
		const size_t before = std::accumulate(groups.begin(), groups.end(), size_t {0},
		    [](size_t count, const Group* group) { return count + group->recipes.size(); });
		std::printf("compute recipes %zu -> %zu across %zu groups (%d translated, %d failed, %d missing code)\n",
		            before, before - total.buffer_recipes_saved, groups.size(), total.translated, total.failed, total.missing);
		std::printf("with run-time strides and shared empty buffers %zu; buffer-induced surplus %zu\n",
		            before - total.buffer_recipes_saved - total.buffer_recipes_shared, total.buffer_surplus);
		for (const auto& [kind, count]: total.outcomes) std::printf("%6d %s\n", count, kind.c_str());
		if (!emit_recipes.empty()) std::printf("emitted words %zu\n", total.generated);
		std::vector<std::pair<int, std::string>> causes;
		for (const auto& [kind, count]: total.buffer_causes) causes.emplace_back(count, kind);
		std::ranges::sort(causes, std::greater {});
		for (const auto& [count, kind]: causes) std::printf("%6d %s\n", count, kind.c_str());
		std::printf("buffer variety with images and samplers ignored %zu\n", total.buffer_variety);
		causes.clear();
		for (const auto& [kind, count]: total.buffer_variety_causes) causes.emplace_back(count, kind);
		std::ranges::sort(causes, std::greater {});
		for (const auto& [count, kind]: causes) std::printf("%6d %s\n", count, kind.c_str());
		std::printf("compute recipes with heap and bank images left out of the key %zu -> %zu; %d of %d programs with images keep image fields\n",
		            before, before - total.buffer_image_recipes_saved, total.image_roots["programs-keeping-image-fields"],
		            total.image_roots["programs-with-images"]);
		std::printf("compute image roots:");
		for (const auto& [kind, count]: total.image_roots) std::printf(" %s %d", kind.c_str(), count);
		std::printf("\n");
		std::printf("programs keeping image fields, by reason:");
		for (const auto& [kind, count]: total.kept_programs) std::printf(" %s %d", kind.c_str(), count);
		std::printf("\nrecipes saved if a reason became data:");
		for (const auto& [kind, count]: total.recipes_if_data)
			if (kind.find('[') == std::string::npos) std::printf(" %s %zu", kind.c_str(), count);
		std::printf("\nimage roots kept in the key, and recipes saved if they became data:\n");
		for (const auto& [kind, count]: total.kept_roots) std::printf("%6d %6zu %s\n", count, total.recipes_if_data[kind], kind.c_str());
		return 0;
	}
	std::printf("translated %d failed %d missing code %d recipes %d exact %d\n", total.translated, total.failed,
	            total.missing, total.recipes, total.exact);
	std::printf("compute image roots:");
	for (const auto& [kind, count]: total.image_roots) std::printf(" %s %d", kind.c_str(), count);
	std::printf("; distinct recipes %d, with heap and bank images left out of the key %d\n", total.image_recipes_before,
	            total.image_recipes_after);
	for (const auto& [kind, count]: total.outcomes) std::printf("%6d %s\n", count, kind.c_str());
	std::printf("recorded recipes normalized to the run-time key: %d of %d equal the key materialized from their "
	            "descriptors\n", total.runtime_keys_agree, total.runtime_keys);
	{
		std::vector<std::pair<int, std::string>> ranked;
		for (const auto& [kind, count]: total.runtime_key_differences) ranked.emplace_back(count, kind);
		std::ranges::sort(ranked, std::greater {});
		for (const auto& [count, kind]: ranked) std::printf("%6d run-time key differs: %s\n", count, kind.c_str());
	}
	std::printf("differences:\n");
	std::vector<std::pair<int, std::string>> sorted;
	for (const auto& [kind, count]: total.differences) sorted.emplace_back(count, kind);
	std::ranges::sort(sorted, std::greater {});
	for (const auto& [count, kind]: sorted) std::printf("%6d %s\n", count, kind.c_str());
	if (!rebuild.empty()) {
		std::unordered_map<const ManifestModule*, const Spec*> normalized;
		for (const auto& [module, spec]: total.normalized) normalized.emplace(module, &spec);
		const std::unordered_set<const ManifestModule*> dead(total.dead.begin(), total.dead.end());
		PipelineManifest rebuilt;
		rebuilt.tessellation_layouts = manifest.tessellation_layouts;
		std::unordered_map<uint64_t, uint32_t> identities;
		std::vector<uint32_t>                  remap(manifest.modules.size(), ManifestPipeline::NoStage);
		uint32_t dropped_dead = 0, merged = 0, compute_before = 0, compute_after = 0, added = 0;
		const auto identity = [&](const ManifestModule& module) {
			std::vector<uint32_t> state;
			std::visit([&](const auto& input) { BuildStageStaticKey(input, state); }, module.input);
			return ManifestModuleIdentity(module, state);
		};
		const auto keep = [&](ManifestModule module) -> uint32_t {
			const auto [found, inserted] = identities.try_emplace(identity(module), static_cast<uint32_t>(rebuilt.modules.size()));
			if (inserted) rebuilt.modules.push_back(std::move(module));
			return found->second;
		};
		for (uint32_t index = 0; index < manifest.modules.size(); ++index) {
			auto module = manifest.modules[index];
			if (module.stage == ShaderType::Compute) {
				++compute_before;
				if (dead.contains(&manifest.modules[index])) {
					++dropped_dead;
					continue;
				}
				if (const auto found = normalized.find(&manifest.modules[index]); found != normalized.end())
					module.specialization = *found->second;
				if (const auto text = code.find(module.code_hash); text != code.end()) {
					auto& input         = std::get<ShaderComputeInputInfo>(module.input);
							}
			}
			const auto before = rebuilt.modules.size();
			remap[index]      = keep(std::move(module));
			if (rebuilt.modules.size() == before) ++merged;
		}
		for (auto module: total.fallback_recipes) {
			const auto before = rebuilt.modules.size();
			keep(std::move(module));
			added += rebuilt.modules.size() != before;
		}
		for (const auto& module: rebuilt.modules) compute_after += module.stage == ShaderType::Compute;
		uint32_t pipelines_dropped = 0;
		for (auto pipeline: manifest.pipelines) {
			bool valid = true;
			for (auto& stage: pipeline.stages) {
				if (stage == ManifestPipeline::NoStage) continue;
				if (stage >= remap.size() || remap[stage] == ManifestPipeline::NoStage) {
					valid = false;
					break;
				}
				stage = remap[stage];
			}
			if (valid) {
				rebuilt.pipelines.push_back(pipeline);
			} else {
				++pipelines_dropped;
			}
		}
		const auto bytes = SaveManifest(rebuilt);
		std::ofstream out(rebuild, std::ios::binary);
		out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
		std::printf("rebuild: modules %zu -> %zu, compute %u -> %u (%u recipes that no longer fit dropped, %u merged "
		            "as equivalent, %u fallback variants added), pipelines %zu -> %zu, written to %s\n",
		            manifest.modules.size(), rebuilt.modules.size(), compute_before, compute_after, dropped_dead, merged,
		            added, manifest.pipelines.size(), rebuilt.pipelines.size(), rebuild.c_str());
		if (pipelines_dropped != 0) std::printf("rebuild: %u pipelines dropped with a removed stage\n", pipelines_dropped);
	}
	if (!spirv.empty())
		std::printf("spirv: %d programs whose fallback stores at a run-time format, words natural %zu fallback %zu\n",
		            total.spirv_programs, total.spirv_natural, total.spirv_fallback);
	if (!serve) {
		if (max_waits >= 0 || !baseline.empty() || !write_baseline.empty()) {
			std::fprintf(stderr, "a gate needs --serve\n");
			return 2;
		}
		return 0;
	}
	int no_effect = 0;
	for (const auto& [family, count]: total.no_effect) no_effect += count;
	int unrealized = 0;
	for (const auto& [family, count]: total.unrealized) unrealized += count;
	std::printf("\ncoverage: compute programs %zu, translated %d, varied %d, without a reproduced recipe %d, "
	            "failed %d; recipes %d, reproduced %d, dead %zu\n",
	            groups.size(), total.translated, total.benched, total.unbenched, total.failed, total.recipes, total.exact,
	            total.dead.size());
	std::printf("mutations: generated %zu, truncated %zu, not realized %d, without effect %d, counted %d; fallback "
	            "variants built %d\n",
	            total.generated, total.truncated, unrealized, no_effect, total.variants, total.fallbacks);
	const int per_program = total.benched != 0 ? (total.variants + total.benched - 1) / total.benched : 0;
	for (uint32_t scenario = 0; scenario < 3; ++scenario) {
		const auto unknown = [&](const char* name, int waits, const char* why, const std::set<uint64_t>& programs) {
			if (waits == 0) return;
			auto& family = total.waits[scenario][name];
			family.variants += waits;
			family.refusals[why] += waits;
			family.programs.insert(programs.begin(), programs.end());
			for (const auto program: programs)
				if (family.examples.size() < 4) family.examples.push_back(fmt::format("{:016x}", program));
		};
		unknown("unbenched", total.unbenched * per_program, "no reproduced recipe, each counts as the mean variations of a program",
		        total.unbenched_programs);
		unknown("unrealized", unrealized, "mutation not realized", {});
		unknown("truncated", static_cast<int>(total.truncated), "mutation beyond the per-program limit", {});
	}
	std::printf("unbenched programs count %d waits each, %d in all\n", per_program, total.unbenched * per_program);
	if (total.table_serves != 0u) {
		std::printf("scenario 1: %llu dispatches served by a fallback with image tables write %.0f table descriptors each on "
		            "average, %llu at most\n",
		            static_cast<unsigned long long>(total.table_serves),
		            static_cast<double>(total.table_descriptors) / static_cast<double>(total.table_serves),
		            static_cast<unsigned long long>(total.table_descriptors_max));
	}
	if (leave_one_out) {
		std::printf("\nleave one out, each reproduced recipe served by the other recipes and a fallback built from another one:\n");
		for (const auto& [kind, count]: total.left_out) std::printf("%7d %s\n", count, kind.c_str());
		std::vector<std::pair<int, std::string>> waits;
		for (const auto& [kind, count]: total.left_out_waits) waits.emplace_back(count, kind);
		std::ranges::sort(waits, std::greater {});
		for (const auto& [count, kind]: waits) std::printf("  ATTENTE %6d %s\n", count, kind.c_str());
	}
	for (const auto& [family, count]: total.no_effect) std::printf("  without effect %s %d\n", family.c_str(), count);
	for (const auto& [family, count]: total.unrealized) std::printf("  not realized %s %d\n", family.c_str(), count);
	constexpr std::array<const char*, 3> scenarios {"recipes only, before the fallback exists",
	                                                "recipes and the fallback variant built from the first dispatch",
	                                                "recipes and the fallback variant still compiling"};
	for (uint32_t scenario = 0; scenario < 3; ++scenario) {
		std::printf("\n== scenario %u: %s ==\n", scenario, scenarios[scenario]);
		for (const auto& [kind, count]: total.verdicts[scenario]) std::printf("%7d %s\n", count, kind.c_str());
		std::vector<std::pair<int, std::string>> families;
		for (const auto& [kind, family]: total.waits[scenario]) families.emplace_back(family.variants, kind);
		std::ranges::sort(families, std::greater {});
		for (const auto& [count, kind]: families) {
			const auto& family = total.waits[scenario].at(kind);
			std::printf("  ATTENTE %-40s %6d variants %5zu programs", kind.c_str(), count, family.programs.size());
			std::vector<std::pair<int, std::string>> refusals;
			for (const auto& [refusal, times]: family.refusals) refusals.emplace_back(times, refusal);
			std::ranges::sort(refusals, std::greater {});
			for (size_t i = 0; i < std::min<size_t>(refusals.size(), 2u); ++i)
				std::printf(" | %d %s", refusals[i].first, refusals[i].second.c_str());
			std::printf(" | e.g.");
			for (const auto& example: family.examples) std::printf(" %s", example.c_str());
			std::printf("\n");
		}
	}
	const auto counted = [&](uint32_t scenario, bool seen_only, bool unknown = true) {
		int waits = 0;
		for (const auto& [family, stats]: total.waits[scenario]) {
			const bool blind = family == "unbenched" || family == "unrealized" || family == "truncated";
			if (blind && !unknown) continue;
			if (!seen_only || blind || family.find("-seen") != std::string::npos || family.starts_with("heap"))
				waits += stats.variants;
		}
		return waits;
	};
	for (uint32_t scenario = 0; scenario < 3; ++scenario)
		std::printf("scenario %u: %d waits, %d on recorded values with the programs the bench cannot see, %d without them\n",
		            scenario, counted(scenario, false), counted(scenario, true), counted(scenario, true, false));
	const auto manifest_hash = Fnv(manifest_bytes);
	if (!write_baseline.empty()) {
		std::ofstream out(write_baseline);
		out << "version 2\n";
		out << "stamp " << fmt::format("{:016x}", static_cast<uint64_t>(KYTY_SHADER_STORE_STAMP)) << '\n';
		out << "manifest " << fmt::format("{:016x}", manifest_hash) << ' ' << manifest_bytes.size() << ' ' << argv[1] << '\n';
		out << "options bases " << bases << " limit " << bench.variant_limit << '\n';
		for (uint32_t scenario = 0; scenario < 3; ++scenario)
			out << "waits " << scenario << ' ' << counted(scenario, false, false) << ' ' << counted(scenario, true, false) << '\n';
		out << "covered " << total.benched << ' ' << groups.size() << '\n';
		out << "blind " << total.unbenched << ' ' << unrealized << ' ' << total.truncated << '\n';
		std::printf("baseline written to %s\n", write_baseline.c_str());
	}
	int status = 0;
	const double covered = groups.empty() ? 0.0 : static_cast<double>(total.benched) / static_cast<double>(groups.size());
	std::printf("\ngate: coverage %.3f (minimum %.3f), programs without a reproduced recipe %d (maximum %d)\n", covered,
	            min_covered, total.unbenched, max_unbenched);
	if (covered < min_covered || (max_unbenched >= 0 && total.unbenched > max_unbenched)) {
		std::printf("gate: coverage fail\n");
		status = 5;
	}
	const int waits = counted(gate_scenario, gate_seen, false);
	if (!baseline.empty()) {
		std::ifstream in(baseline);
		std::string   line;
		std::array<std::array<int, 2>, 3> reference {{{-1, -1}, {-1, -1}, {-1, -1}}};
		int           version          = 0;
		int           baseline_blind   = -1;
		uint64_t      baseline_manifest = 0;
		size_t        baseline_bases = 0, baseline_limit = 0;
		int           baseline_benched = -1, baseline_groups = -1;
		std::string   baseline_stamp;
		while (std::getline(in, line)) {
			std::istringstream fields(line);
			std::string        word;
			fields >> word;
			if (word == "waits") {
				uint32_t scenario = 0;
				int      all = 0, seen = 0;
				if (fields >> scenario >> all >> seen && scenario < 3) reference[scenario] = {all, seen};
			} else if (word == "manifest") {
				std::string hash;
				fields >> hash;
				baseline_manifest = std::stoull(hash, nullptr, 16);
			} else if (word == "options") {
				std::string name;
				fields >> name >> baseline_bases >> name >> baseline_limit;
			} else if (word == "covered") {
				fields >> baseline_benched >> baseline_groups;
			} else if (word == "stamp") {
				fields >> baseline_stamp;
			} else if (word == "version") {
				fields >> version;
			} else if (word == "blind") {
				fields >> baseline_blind;
			}
		}
		std::printf("gate: baseline %s, stamp %s, manifest %016llx, bases %zu, limit %zu, covered %d of %d\n", baseline.c_str(),
		            baseline_stamp.c_str(), static_cast<unsigned long long>(baseline_manifest), baseline_bases, baseline_limit,
		            baseline_benched, baseline_groups);
		if (version != 2) {
			std::printf("gate: the baseline has version %d, this bench writes version 2\n", version);
			return 2;
		}
		if (reference[gate_scenario][0] < 0 || baseline_manifest != manifest_hash || baseline_bases != bases ||
		    baseline_limit != bench.variant_limit) {
			std::printf("gate: the baseline was not made on this manifest with these options\n");
			return 2;
		}
		if (baseline_groups != static_cast<int>(groups.size()) || total.benched < baseline_benched) {
			std::printf("gate: coverage differs from the baseline, %d of %zu varied against %d of %d\n", total.benched,
			            groups.size(), baseline_benched, baseline_groups);
			if (status == 0) status = 5;
		}
		const auto blind_limit = max_unbenched >= 0 ? max_unbenched : baseline_blind;
		std::printf("gate: %d groups without a reproduced recipe, limit %d\n", total.unbenched, blind_limit);
		if (blind_limit >= 0 && total.unbenched > blind_limit && status == 0) status = 5;
		for (uint32_t scenario = 0; scenario < 3; ++scenario) {
			const int  waits_now = counted(scenario, gate_seen, false);
			const int  before    = reference[scenario][gate_seen ? 1 : 0];
			const bool gated     = scenario == gate_scenario;
			const auto limit     = gated ? static_cast<int>(before * max_ratio) : before;
			const bool pass      = waits_now <= limit;
			std::printf("gate: scenario %u%s, %d waits on what the bench sees against %d in the baseline, limit %d (%s): %s\n",
			            scenario, gate_seen ? " on recorded values" : "", waits_now, before, limit,
			            gated ? fmt::format("ratio {:.3f}", max_ratio).c_str() : "no regression", pass ? "pass" : "fail");
			if (!pass && status == 0) status = 4;
		}
	}
	if (max_waits >= 0) {
		std::printf("gate: %d waits in scenario %u%s, threshold %d: %s\n", waits, gate_scenario,
		            gate_seen ? " on recorded values" : "", max_waits, waits <= max_waits ? "pass" : "fail");
		if (waits > max_waits && status == 0) status = 4;
	}
	if (baseline.empty() && max_waits < 0 && write_baseline.empty()) {
		std::printf("gate: no baseline and no threshold\n");
		if (status == 0) status = 6;
	}
	return status;
}
