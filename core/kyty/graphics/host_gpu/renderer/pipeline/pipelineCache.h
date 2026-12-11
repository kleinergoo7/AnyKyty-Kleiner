#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PIPELINECACHE_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PIPELINECACHE_H_

#include "common/abi.h"
#include "graphics/host_gpu/memoryTelemetry.h"
#include "common/assert.h"
#include "common/common.h"
#include "common/file.h"
#include "common/frameProfile.h"
#include "common/threadSafety.h"
#include "common/uniqueFunction.h"
#include "graphics/host_gpu/renderer/colorRenderTarget.h"
#include "graphics/host_gpu/renderer/depthRenderTarget.h"
#include "graphics/host_gpu/renderer/pipeline/driverCacheLoadPolicy.h"
#include "graphics/host_gpu/renderer/pipeline/manifestStartup.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineStoreTypes.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineWaitCause.h"
#include "graphics/host_gpu/renderer/pipeline/compileScheduling.h"
#include "graphics/host_gpu/renderer/pipeline/foregroundCompile.h"
#include "graphics/host_gpu/renderer/renderTarget.h"
#include "common/skipLog.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "graphics/shader/rectListShader.h"
#include "graphics/shader/shader.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <functional>
#include <iosfwd>
#include <span>
#if defined(ANYPS5_KYTY)
#include <source_location>
#endif
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <unordered_map>
#include <unordered_set>
#include <array>
#include <vector>

namespace Libs::Graphics {

struct KYTY_CAPABILITY("programs lock") ProgramSpinLock {
	std::atomic_flag flag;
};

struct DeferredHeapRequest;

enum class AheadRefusal : uint8_t {
	None,
	Read,
	Stage,
	Compiling,
	Shape,
	Calls,
	ImageHeap,
	Materialize,
	Variant,
	GpuVariant,
	Count
};

enum class StaleRead : uint8_t {
	None,
	Failed,
	ZeroTest,
	CpuWrite,
	GpuWrite,
	Strict,
	AroundGpuWrite,
	Count
};

class GuestReadLog {
public:
	void Clear() {
		m_entries.clear();
		m_bytes.clear();
		m_flat_loads.clear();
		m_words.clear();
		m_refresh.clear();
		m_stage       = 0;
		m_plan        = nullptr;
		m_failed      = false;
		m_refusal     = AheadRefusal::None;
		m_stale       = StaleRead::None;
		m_gpu_written = false;
		m_around      = false;
#if defined(ANYPS5_KYTY)
		m_deferred_words     = 0;
		m_deferred_gpu_words = 0;
#endif
	}
	bool               Read(uint64_t address, void* data, uint64_t size, bool strict);
	bool               ReadCallBytes(uint64_t address, std::span<uint32_t> values);
	void               RecordLoad(uint64_t address, uint32_t value, uint32_t flat_slot);
	void               RecordLoads(std::span<const uint64_t> loads);
	void SetStage(uint32_t stage, const ShaderRecompiler::IR::ResourcePlan* plan = nullptr) {
		m_stage = stage;
		m_plan  = plan;
	}
	void Fail(AheadRefusal why = AheadRefusal::Read) {
		if (!m_failed) m_refusal = why;
		m_failed = true;
	}
	[[nodiscard]] bool         Failed() const { return m_failed; }
	[[nodiscard]] AheadRefusal Refusal() const { return m_refusal; }
	[[nodiscard]] StaleRead    Stale() const { return m_stale; }
	[[nodiscard]] bool MayHaveReadGpuWrites() const { return m_gpu_written; }
	[[nodiscard]] bool ReadAroundGpuWrites() const { return m_around; }
	void               NoteAroundLoads(std::span<uint64_t> addresses);
	[[nodiscard]] bool StillValid() const;
	[[nodiscard]] bool HasDescriptorRefresh() const { return !m_refresh.empty(); }
	void RefreshDescriptorWords(std::span<ShaderRecompiler::IR::ResourceSnapshot>          resources,
	                            std::span<const ShaderRecompiler::IR::ResourcePlan* const> plans,
	                            std::span<std::vector<DeferredHeapRequest>>                heap_requests = {}) const;
#if defined(ANYPS5_KYTY)
	void RefreshFlatLoads(std::span<ShaderRecompiler::IR::ResourceSnapshot> resources, bool gpu_copies = false,
	                      const ShaderRecompiler::IR::CompiledShaderInfo* program = nullptr) const;
	void                   NoteDeferredLoads(std::span<uint64_t> addresses);
	[[nodiscard]] uint32_t DeferredWords() const { return m_deferred_words; }
	[[nodiscard]] uint32_t DeferredGpuWords() const { return m_deferred_gpu_words; }
#else
	void RefreshFlatLoads(std::span<ShaderRecompiler::IR::ResourceSnapshot> resources,
	                      bool gpu_copies = false) const;
#endif

	[[nodiscard]] bool     DwordAligned() const;
	[[nodiscard]] size_t   WordCount() const { return m_bytes.size() / 4u; }
	[[nodiscard]] uint32_t WordAt(size_t index) const;
	void                   SetWord(size_t index, uint32_t value);
	[[nodiscard]] bool     SameReads(const GuestReadLog& other) const;
	[[nodiscard]] bool     CollectChanges(std::vector<std::pair<uint32_t, uint32_t>>& changed) const;
	[[nodiscard]] bool     FirstMismatch(uint32_t& index, uint64_t& address, uint32_t& size, uint32_t& old_value,
	                                     uint32_t& new_value) const;

private:
	static constexpr uint64_t StrictCheckBytes = 64;
	struct Entry {
		uint64_t address = 0;
		uint32_t size    = 0;
		uint32_t offset  = 0;
		bool     strict  = false;
		bool     zero_test = false;
		bool     around    = false;
		uint64_t watched = 0;
		uint32_t words_begin = 0;
		uint32_t words_end   = 0;
	};
	struct Word {
		uint32_t offset = 0;
		uint32_t stage  = 0;
		uint32_t source = 0;
		uint32_t word   = 0;
		uint32_t mask   = 0;
	};
	void ReadNow(const Entry& entry, uint8_t* bytes) const;
	[[nodiscard]] bool OnlyRefreshableBitsChanged(const Entry& entry) const;
	struct FlatLoad {
		uint64_t address = 0;
		uint32_t stage   = 0;
		uint32_t slot    = 0;
		uint32_t count   = 1;
		bool     unread  = false;
#if defined(ANYPS5_KYTY)
		bool deferred = false;
#endif
	};
	void                  Append(uint64_t address, const void* data, uint32_t size, bool strict,
	                             bool zero_test = false);
	void                  AddFlatLoad(uint64_t address, uint32_t flat_slot);
	[[nodiscard]] bool ZeroTestHolds(const Entry& entry) const;
	std::vector<Entry>    m_entries;
	std::vector<uint8_t>  m_bytes;
	std::vector<FlatLoad> m_flat_loads;
	std::vector<Word>     m_words;
	mutable std::vector<uint32_t> m_refresh;
	struct CheckedPage {
		uint64_t       page    = UINT64_MAX;
		bool           owned   = false;
		const uint8_t* backing = nullptr;
	};
	mutable std::array<CheckedPage, 8> m_checked {};
	uint32_t              m_stage       = 0;
	const ShaderRecompiler::IR::ResourcePlan* m_plan = nullptr;
	bool                  m_failed      = false;
	AheadRefusal          m_refusal     = AheadRefusal::None;
	mutable StaleRead     m_stale       = StaleRead::None;
	bool                  m_gpu_written = false;
	bool                  m_around      = false;
#if defined(ANYPS5_KYTY)
	uint32_t         m_deferred_words     = 0;
	mutable uint32_t m_deferred_gpu_words = 0;
#endif
};

struct DeferredHeapRequest {
	enum class Kind : uint8_t { Null, Table, List };
	Kind                                               kind = Kind::Null;
	ShaderRecompiler::IR::ImageResource                root;
	std::vector<uint32_t>                              fixed_kinds;
	std::vector<ShaderRecompiler::IR::DescriptorValue> values;
	ShaderRecompiler::IR::ImageHeapRequest             table;
	const void*                                        owner    = nullptr;
	uint32_t                                           resource = 0;
	uint32_t                                           offset   = UINT32_MAX;
};

struct ProgramResolution {
	static constexpr uint32_t MaxStages = 4;

	std::array<ShaderRecompiler::IR::ResourceSnapshot, MaxStages>       resources;
	std::array<ShaderRecompiler::IR::ResourceSpecialization, MaxStages> specializations;
	std::array<const ShaderRecompiler::IR::ResourcePlan*, MaxStages>    plans {};
	std::array<std::shared_ptr<const ShaderRecompiler::IR::ResourcePlan>, MaxStages> held_plans {};
	GuestReadLog                                                        reads;
	std::array<std::vector<DeferredHeapRequest>, MaxStages>             heap_requests;
	uint32_t                                                            stages = 0;
	bool                                                                refreshed_words = false;
	bool                                                                translate_only  = false;

	void Reset() {
		reads.Clear();
		for (auto& requests: heap_requests) requests.clear();
		for (auto& plan: held_plans) plan.reset();
		plans.fill(nullptr);
		stages          = 0;
		refreshed_words = false;
	}
	[[nodiscard]] bool AcquireDeferredHeap(ShaderRecompiler::IR::ImageHeapSource& heap);
#if defined(ANYPS5_KYTY)
	[[nodiscard]] bool Revalidate(bool gpu_flat_loads = false,
	                              const ShaderRecompiler::IR::CompiledShaderInfo* program = nullptr) {
		if (!reads.StillValid()) {
			return false;
		}
		refreshed_words = reads.HasDescriptorRefresh();
		reads.RefreshDescriptorWords(std::span(resources).first(stages), std::span(plans).first(stages),
		                             std::span(heap_requests).first(stages));
		reads.RefreshFlatLoads(std::span(resources).first(stages), gpu_flat_loads, program);
		return true;
	}
#else
	[[nodiscard]] bool Revalidate(bool gpu_flat_loads = false) {
		if (!reads.StillValid()) {
			return false;
		}
		refreshed_words = reads.HasDescriptorRefresh();
		reads.RefreshDescriptorWords(std::span(resources).first(stages), std::span(plans).first(stages),
		                             std::span(heap_requests).first(stages));
		reads.RefreshFlatLoads(std::span(resources).first(stages), gpu_flat_loads);
		return true;
	}
#endif
};

class DeferredImageHeap final: public ShaderRecompiler::IR::ImageHeapSource {
public:
	static constexpr uint32_t Slots = UINT32_MAX;

	explicit DeferredImageHeap(std::vector<DeferredHeapRequest>& requests, bool allow_tables = true)
	    : m_requests(requests), m_allow_tables(allow_tables) {}

	bool Acquire(const ShaderRecompiler::IR::ImageHeapRequest& request, ShaderRecompiler::IR::ImageHeapView& view) override;
	bool AcquireList(const ShaderRecompiler::IR::ImageHeapList& list, ShaderRecompiler::IR::ImageHeapView& view) override;
	bool NullSlots(ShaderRecompiler::IR::ImageHeapView& view) override;
	[[nodiscard]] bool Refused() const noexcept { return m_refused; }

private:
	DeferredHeapRequest& Add(DeferredHeapRequest::Kind kind, ShaderRecompiler::IR::ImageHeapView& view);

	std::vector<DeferredHeapRequest>& m_requests;
	bool                              m_allow_tables = true;
	bool                              m_refused      = false;
};

[[nodiscard]] bool PlaceDeferredHeap(const ShaderModule& module, const ShaderRecompiler::IR::ResourceSnapshot& resources,
                                     std::vector<DeferredHeapRequest>& requests);

class CommandScheduler;
struct GpuGuestWrite;
struct GraphicContext;
#if defined(ANYPS5_KYTY)
class RenderContext;
#endif
struct ShaderParams;
struct ManifestModule;
struct PipelineManifest;
class CommandBuffer;

namespace HW {
class Context;
class UserConfig;
class Shader;
}

namespace ShaderRecompiler {
struct CompileOptions;
struct ShaderSource;
struct TranslateResult;
}

namespace ShaderRecompiler::IR {
class ImageHeapSource;
}

namespace ShaderRecompiler::Spirv {
struct Profile;
}

#pragma pack(push, 1)

struct PipelineStaticParameters {
	bool                       negative_one_to_one      = false;
	bool                       depth_clip_enable        = true;
	vk::PrimitiveTopology      topology                 = vk::PrimitiveTopology::ePointList;
	uint32_t                   patch_control_points     = 0;
	bool                       primitive_restart_enable = false;
	uint32_t                   samples                  = 1;
	bool                       sample_shading_enable    = false;
	bool                       alpha_to_coverage_enable = false;
	uint32_t                   color_mask[RENDER_COLOR_ATTACHMENTS_MAX]           = {};
	bool                       provoking_vtx_last                                 = false;
	vk::PolygonMode            polygon_mode                                       = vk::PolygonMode::eFill;
	uint8_t                    color_srcblend[RENDER_COLOR_ATTACHMENTS_MAX]       = {};
	uint8_t                    color_comb_fcn[RENDER_COLOR_ATTACHMENTS_MAX]       = {};
	uint8_t                    color_destblend[RENDER_COLOR_ATTACHMENTS_MAX]      = {};
	uint8_t                    alpha_srcblend[RENDER_COLOR_ATTACHMENTS_MAX]       = {};
	uint8_t                    alpha_comb_fcn[RENDER_COLOR_ATTACHMENTS_MAX]       = {};
	uint8_t                    alpha_destblend[RENDER_COLOR_ATTACHMENTS_MAX]      = {};
	bool                       separate_alpha_blend[RENDER_COLOR_ATTACHMENTS_MAX] = {};
	bool                       blend_enable[RENDER_COLOR_ATTACHMENTS_MAX]         = {};
#if defined(ANYPS5_KYTY)
	uint32_t                   merged_hull                                        = 0;
#endif
	uint32_t                   mesh_layer_base                                    = 0;
	uint32_t                   mesh_layer_count                                   = 0;
	uint32_t                   mesh_corner_count                                  = 3;
};

struct PipelineRenderingState {
	std::array<vk::Format, RENDER_COLOR_ATTACHMENTS_MAX> color_formats {};
	vk::Format                                           depth_format   = vk::Format::eUndefined;
	vk::Format                                           stencil_format = vk::Format::eUndefined;
	uint32_t                                             color_count    = 0;
};

struct PipelineVertexInputState {
	struct Binding {
		uint32_t stride   = 0;
		uint8_t  instance = 0;
	};
	struct Attribute {
		uint32_t offset  = 0;
		uint8_t  binding = 0;
	};

	std::array<Binding, ShaderVertexInputInfo::RES_MAX>   bindings {};
	std::array<Attribute, ShaderVertexInputInfo::RES_MAX> attributes {};
	uint8_t                                               binding_count   = 0;
	uint8_t                                               attribute_count = 0;
};

struct alignas(4) GraphicsPipelineKey {
	std::array<uint64_t, 4>  stage_ids {};
	PipelineRenderingState   rendering;
	PipelineVertexInputState vertex_input;
	PipelineStaticParameters static_params;

	bool operator==(const GraphicsPipelineKey& other) const;
};

#pragma pack(pop)

static_assert(std::has_unique_object_representations_v<GraphicsPipelineKey>);

struct ManifestFloatMode {
	uint8_t float_mode = 0;
	bool    ieee       = false;
	bool    dx10_clamp = false;
	bool    recorded   = false;

	bool operator==(const ManifestFloatMode& other) const = default;
};

using ManifestFloatModes = std::array<ManifestFloatMode, 4>;

#if defined(ANYPS5_KYTY)
namespace HW {
struct ModeControl;
}

[[nodiscard]] vk::PolygonMode ResolvePolygonMode(const HW::ModeControl& mode, bool cull_front, bool cull_back);

class PipelineLibraries;

struct OptimizedGraphicsPipeline {
	GraphicsPipelineKey key {};
	bool                native   = false;
	vk::Pipeline        pipeline = nullptr;
};

[[nodiscard]] PipelineStaticParameters LibraryStaticParameters(const HW::Context&    context,
                                                               const HW::UserConfig& user_config,
                                                               bool                  tessellation,
                                                               const ShaderTessellationInputInfo& tess,
                                                               bool ps_active, bool ps_sample_shading);
#endif

[[nodiscard]] std::shared_ptr<const ShaderModule> MakePlainModule(const ShaderModule&   module,
                                                                  std::span<const uint32_t> spirv,
                                                                  vk::Device device, bool split);

[[nodiscard]] bool SmallColorTargetDraw(const HW::Context& context);
[[nodiscard]] bool RecordsNoMipStats(const ShaderStageRuntime& stage);
[[nodiscard]] std::optional<uint32_t> MeshLdsWgpPadDwords(size_t usage, size_t workgroup_limit, size_t max_pad_bytes);
[[nodiscard]] std::optional<uint32_t> QueryMeshLdsWgpPadDwords(const GraphicContext& graphics, vk::Pipeline pipeline,
                                                            const ShaderModule& module, uint32_t existing_pad_dwords = 0,
                                                            bool allow_missing_statistics = false);

struct MeshLayerWindow {
	uint32_t base  = 0;
	uint32_t count = 0;
};

struct DrawTargets {
	RenderDepthInfo depth;
	RenderColorInfo colors[RENDER_COLOR_ATTACHMENTS_MAX];
	uint32_t        color_count = 0;
};

struct DrawRenderState {
	uint32_t                             mrt_mask = 0;
	vk::PrimitiveTopology                topology = vk::PrimitiveTopology::ePointList;
	bool                                 primitive_restart_enable = false;
	bool                                 ps_active                = false;
	bool                                 ps_plain                 = false;
	std::array<ShaderVertexInputInfo, 3> vertex_info;
	ShaderPixelInputInfo                 ps_input_info;
	ShaderIndirectOffsets                indirect_offsets;
	bool                                 indirect_draw = false;

	[[nodiscard]] std::span<const ShaderVertexInputInfo> VertexStages() const {
		return {vertex_info.data(), vertex_info[1].stage ? 3u : 1u};
	}
};

class ShaderStoreWriter {
public:
	ShaderStoreWriter();
	~ShaderStoreWriter();
	void Open(const std::filesystem::path& path, std::span<const uint8_t> header, uint64_t kept);
	explicit operator bool() const { return m_open.load(std::memory_order_acquire); }
	void SeedSeenPrograms(std::vector<ShaderProgramKey>&& keys);
	void Append(std::vector<uint8_t>&& record);
	void Post(Common::UniqueFunction<void>&& job);
	void Finish();

private:
	friend struct PipelineCacheTestAccess;
	struct IndexState;

	std::atomic<bool>                        m_open {false};
	bool                                     m_finished = false;
	Common::File                             m_file;
	std::mutex                               m_mutex;
	std::condition_variable_any              m_ready;
	std::queue<Common::UniqueFunction<void>> m_jobs;
	std::jthread                             m_thread;
	std::unique_ptr<IndexState>              m_index;
};

class PrecompileMean {
public:
	void Add(double seconds) {
		m_samples++;
		m_mean = m_samples <= Window ? m_mean + (seconds - m_mean) / m_samples
		                             : m_mean + (seconds - m_mean) / Window;
	}
	[[nodiscard]] double Get() const { return m_samples >= MinSamples ? m_mean : 0.0; }

private:
	static constexpr uint32_t MinSamples = 8;
	static constexpr uint32_t Window     = 32;
	double                    m_mean     = 0.0;
	uint32_t                  m_samples  = 0;
};

class LinkedComputeStore;
class StoreFile;
class SpirvSpill;
struct ManifestModule;

struct ComputeServeMiss {
	uint64_t                           shader = 0;
	ShaderRecompiler::IR::ServeRefusal align;
	ShaderRecompiler::IR::ServeRefusal rebind;
};
[[nodiscard]] ComputeServeMiss LastComputeServeMiss();
[[nodiscard]] std::string      DescribeComputeServeMiss(const ComputeServeMiss& miss);

struct SampledDescriptorLimits {
	vk::PhysicalDeviceLimits plain;
	uint64_t                 heap_images          = 0;
	uint64_t                 heap_set_images      = 0;
	uint64_t                 heap_stage_images    = 0;
	uint64_t                 heap_stage_resources = 0;
	uint64_t                 runtime_table_images = 0;
};
struct SampledDescriptorDemand {
	uint64_t samplers             = 0;
	uint64_t sampled_images       = 0;
	uint64_t stage_samplers       = 0;
	uint64_t stage_sampled_images = 0;
	uint64_t stage_resources      = 0;
	bool     heap                 = false;
	bool     runtime_tables       = false;
	uint64_t shader_hash          = 0;
};
struct SampledDescriptorOverrun {
	bool        samplers    = false;
	const char* limit       = "";
	uint64_t    shader_hash = 0;
	uint64_t    total       = 0;
	uint64_t    allowed     = 0;
};
[[nodiscard]] SampledDescriptorLimits ReadSampledDescriptorLimits(const GraphicContext& graphics);
[[nodiscard]] SampledDescriptorDemand SampledDescriptorDemandOf(std::span<const ShaderModule* const> stages);
[[nodiscard]] std::optional<SampledDescriptorOverrun> SampledDescriptorsOverrun(const SampledDescriptorDemand& demand,
                                                                              const SampledDescriptorLimits& limits);
[[nodiscard]] std::optional<SampledDescriptorOverrun>
SampledDescriptorsOverrun(std::span<const ShaderModule* const> stages, const SampledDescriptorLimits& limits);

enum class PipelineRetention : uint8_t {
	Keep,
	ReleaseSaved,
};

class PipelineCache {
public:
	PipelineCache(GraphicContext& graphics, ShaderRecompiler::IR::ImageHeapSource* image_heap,
	              const std::filesystem::path& shader_store = {}, bool compile_compute_pipelines = true,
	              size_t large_manifest_workers = 4, size_t manifest_workers = 0,
	              PipelineRetention retention = PipelineRetention::Keep);
	~PipelineCache();
	KYTY_CLASS_NO_COPY(PipelineCache);
	void Save();
	void FlushDriverCache();
	static bool HasStartupPipelineData();
	bool WaitForStartupManifest(std::chrono::milliseconds timeout, uint32_t& done, uint32_t& total,
	                            bool& memory_paused, std::string* strict_failure = nullptr);
	void FlushManifestRecording();
	[[nodiscard]] bool StopCompileWorkersUntil(std::chrono::steady_clock::time_point deadline);
	void StopCompileWorkers();
	void StopManifestAdmission();
	void CancelCompileWaits();
	void CancelCompileWaitsForShutdown();
	void CancelCompileWaitsOn(std::stop_token stop);
	[[nodiscard]] bool WaitForManifestCompletion(std::chrono::milliseconds timeout) const;

	struct Pipeline {
		vk::PipelineLayout      pipeline_layout       = nullptr;
		vk::Pipeline            pipeline              = nullptr;
		vk::Pipeline            mesh_compute_pipeline = nullptr;
		bool                    mesh_record_push      = false;
		vk::DescriptorSetLayout descriptor_set_layout = nullptr;
		vk::DescriptorSetLayout fragment_set_layout   = nullptr;
		vk::ShaderStageFlags    push_stages;
		bool                    uses_push_descriptors = false;
		bool                    split_sets            = false;
		bool                    uses_image_heap       = false;
		bool                    uses_runtime_tables   = false;
		bool                    uses_ray_query        = false;
		bool                    stored                = false;
		bool                    use_noted             = false;
		uint32_t                last_use              = 0;
		bool                    native_bindings       = false;
		bool                    linked_dispatch_noted = false;
		ManifestFloatModes      float_modes {};
		uint64_t                float_modes_generation = 0;
	};

	void GetGraphicsPrograms(const CommandBuffer& command, DrawRenderState& state, bool prefer_generic = true);
	bool GetGraphicsProgramsAhead(const HW::Context& context, const HW::UserConfig& user_config,
	                              const HW::Shader& shaders, DrawRenderState& state,
	                              ProgramResolution& ahead);
	const ShaderModule* GetComputeProgram(const HW::ComputeShaderInfo& regs,
	                                      ShaderComputeInputInfo&      input_info,
	                                      bool                         guest_traversal = false);
	const ShaderModule* GetGuestComputeProgramQueued(const HW::ComputeShaderInfo& regs,
	                                                 ShaderComputeInputInfo& input_info, bool& queued);
	const ShaderModule* GetLanePairsComputeProgramQueued(const HW::ComputeShaderInfo& regs,
	                                                     ShaderComputeInputInfo& input_info, bool& queued);
	static void NoteAheadGuestWrite(uint64_t sequence, const GpuGuestWrite& write);
	static void RetireAheadGuestWrites(uint64_t executed);
	[[nodiscard]] static uint64_t AheadWritesSequence();
	static void SyncAheadWrites(uint64_t sequence);
	static void BeginAheadThread(uint32_t slot);
#if defined(ANYPS5_KYTY)
	struct SubmitAheadCounts {
		uint64_t requested_graphics = 0, requested_compute = 0, finished = 0, used_ready = 0, used_compiling = 0,
		         known = 0, refused = 0, dropped = 0;
	};
	[[nodiscard]] SubmitAheadCounts GetSubmitAheadCounts() const;
#endif
#if defined(ANYPS5_KYTY)
	[[nodiscard]] static bool NarrowProgramLock();
	static void BeginExecuteThread(CommandScheduler& scheduler);
	[[nodiscard]] static bool HasExecuteGuestWrite(uint64_t address, uint64_t size);
	[[nodiscard]] static bool ReadExecuteGuestWord(uint64_t address, uint32_t& value);
#endif
	const ShaderModule* GetComputeProgramAhead(const HW::ComputeShaderInfo& regs,
	                                           ShaderComputeInputInfo&      input_info,
	                                           ProgramResolution&           ahead);

	Pipeline* GetGraphicsPipeline(const CommandBuffer& command, const DrawRenderState& state,
	                              const DrawTargets& targets, bool allow_async = false,
	                              bool native_bindings = false, bool ready_only = false,
	                              MeshLayerWindow layer_window = {});
#if defined(ANYPS5_KYTY)
	[[nodiscard]] bool PreparesGraphicsLibraries() const;
	void SetRenderContext(RenderContext* context) { m_render.store(context, std::memory_order_release); }
	[[nodiscard]] static uint32_t UseClock();
	void LogPipelineUse();
	enum class AsyncDraw : uint8_t {
		Off,
		WritesMemory,
		LinearTarget,
		Occlusion,
		SmallTarget,
		Eligible,
	};
	void PrepareGraphicsLibraries(const HW::Context& context, const HW::UserConfig& user_config,
	                              const DrawRenderState& state);
#endif
	Pipeline* GetComputePipeline(const ShaderComputeInputInfo& input_info);
	bool GetGenericCheckStage(const ShaderStageRuntime& exact, ShaderStageRuntime& generic,
	                          ShaderRecompiler::IR::ResourceSnapshot& aligned);
	Pipeline* TryGetComputePipeline(const ShaderComputeInputInfo& input_info);
	[[nodiscard]] const std::shared_ptr<const std::atomic<bool>>& PipelineWaiting() const {
		return m_pipeline_waiting;
	}

	enum class ChainRefusal : uint8_t {
		Stopping,
		NotChainable,
		NotReadableAhead,
		FailedVariant,
		CompileRefused,
		NotCompiled,
		Attempts,
		DescriptorBudget,
		Count
	};
	enum class TableStatus : uint8_t {
		Ready,
		Pending,
		Refused,
	};
	struct TableProgram {
		const ShaderModule* module = nullptr;
		TableStatus         status = TableStatus::Refused;
		const std::string*  refusal = nullptr;
		std::shared_ptr<const std::atomic<bool>> waiting;
	};
	std::pair<const ShaderRecompiler::IR::ResourcePlan*, const ShaderRecompiler::IR::ResourceSpecialization*>
	ProgramPlanOf(const ShaderModule& module) const;
	bool SpecializeDirectResources(const ShaderRecompiler::IR::ResourcePlan&     plan,
	                               ShaderRecompiler::IR::ResourceSnapshot&       snapshot,
	                               ShaderRecompiler::IR::ResourceSpecialization& specialization);
	TableProgram GetVertexProgramTable(const ShaderParams& params, const ShaderVertexInputInfo& input_info,
	                                   const ShaderRecompiler::IR::ResourceSpecialization& specialization,
	                                   uint32_t& push_data_cursor);
	TableProgram GetPixelProgramTable(const ShaderParams& params, const ShaderPixelInputInfo& input_info,
	                                  const ShaderRecompiler::IR::ResourceSpecialization& specialization,
	                                  uint32_t& push_data_cursor);

	struct GraphicsPipelineKeyHash {
		std::size_t operator()(const GraphicsPipelineKey& key) const;
	};

private:
	friend struct PipelineCacheTestAccess;
	friend class PipelineLibraries;

	template <class Key, class Value, class Hash = std::hash<Key>>
	using CacheMap = std::unordered_map<Key, Value, Hash, std::equal_to<Key>,
	                                    MemoryTelemetry::PipelineAllocator<std::pair<const Key, Value>>>;

	struct Program {
		struct ExpandReadSnapshot {
			uint64_t              address = 0;
			std::vector<uint32_t> words;
		};
		struct ExpandCache {
			uint64_t                        base = 0;
			std::vector<uint32_t>           user_data;
			std::vector<ExpandReadSnapshot> reads;
		};
		struct CallSiteCheck {
			std::array<ShaderRecompiler::IR::Value, 2> target;
			std::vector<uint32_t>                      expected;
		};
		struct AheadCallSnapshot {
			bool                                      expand_calls = false;
			uint64_t                                  expand_base  = 0;
			std::vector<uint32_t>                     expand_user_data;
			std::vector<ExpandReadSnapshot>           expand_reads;
			const ShaderRecompiler::IR::ResourcePlan* call_targets = nullptr;
			std::vector<CallSiteCheck>                call_sites;
			std::vector<uint32_t>                     call_words;
			std::vector<uint32_t>                     function_code;
			std::vector<std::pair<uint64_t, uint64_t>> source_reads;
		};
		const ShaderModule* GenericModule(uint32_t cursor) const;
		std::unique_ptr<ShaderRecompiler::ShaderSource> call_source;
		std::unique_ptr<ExpandCache>                   expand_cache;
		std::shared_ptr<const AheadCallSnapshot>       ahead_call_snapshot;
		std::shared_ptr<const ShaderRecompiler::IR::ResourcePlan> resource_plan =
		    std::make_shared<const ShaderRecompiler::IR::ResourcePlan>();
		ShaderRecompiler::IR::ResourceSnapshot       resources;
		ShaderRecompiler::IR::ResourceSpecialization specialization;
		std::deque<ShaderModule, MemoryTelemetry::PipelineAllocator<ShaderModule>>                     modules;
		bool                                         skip_dispatch = false;
		bool                                         serve_runtime_samplers = false;
		Common::SkipLog::Cause                               skip_cause = Common::SkipLog::Cause::Unknown;
		bool                                         submit_ahead = false;
		std::array<size_t, 2>                        last_module {SIZE_MAX, SIZE_MAX};
#if defined(ANYPS5_KYTY)
		struct FailedVariant {
			ShaderRecompiler::IR::ResourceSpecialization specialization;
			uint32_t                                     push_data_cursor = 0;
			std::vector<uint32_t>                        function_code;
		};
		static constexpr size_t    SpeculativeFailureCap = 64;
		std::vector<FailedVariant> failed_variants;
		std::vector<FailedVariant> speculative_failures;
		size_t                     served_module = SIZE_MAX;
		uint64_t                   served_logged = 0;
		std::vector<uint64_t>      unserved_logged;

		[[nodiscard]] bool Failed(const ShaderRecompiler::IR::ResourceSpecialization& candidate,
		                          uint32_t push_data_cursor) const;
		void               NoteFailed(uint32_t push_data_cursor);
		[[nodiscard]] bool SpeculativeFailed(const ShaderRecompiler::IR::ResourceSpecialization& candidate,
		                                     uint32_t push_data_cursor) const;
		void               NoteSpeculativeFailure(const ShaderRecompiler::IR::ResourceSpecialization& specialization,
		                                          uint32_t push_data_cursor);
		enum class Speculation : uint8_t { Compile, Kept, Refused, Uncontained };
		[[nodiscard]] Speculation JudgeSpeculativeCompile(ShaderType stage,
		                                                  const ShaderRecompiler::IR::ResourceSpecialization& candidate,
		                                                  uint32_t push_data_cursor, bool unread);
		ShaderModule*      ShareModule(const ShaderRecompiler::IR::ResourceSpecialization& requested,
		                               const ShaderRecompiler::IR::ResourceSnapshot&       snapshot,
		                               uint32_t push_data_cursor, bool calls, std::span<const uint32_t> code);
		void               PromoteEmptyBuffers(const ShaderRecompiler::IR::ResourceSnapshot& snapshot,
		                                       ShaderRecompiler::IR::ResourceSpecialization& specialization,
		                                       uint32_t push_data_cursor) const;
#endif

		struct LinkedPlan {
			std::vector<uint32_t>                                     function_code;
			std::shared_ptr<const ShaderRecompiler::IR::ResourcePlan> plan;
		};
		static constexpr size_t LinkedPlanCap = 32;
		std::vector<uint32_t>   plan_code;
		std::vector<LinkedPlan> linked_plans;

		[[nodiscard]] std::span<const uint32_t> FunctionCode() const;
		void UseLinkedPlan(ShaderRecompiler::IR::ResourcePlan plan);
		void KeepLinkedPlan(std::span<const uint32_t>                                 code,
		                    std::shared_ptr<const ShaderRecompiler::IR::ResourcePlan> plan);
		[[nodiscard]] bool RestoreLinkedPlan();
		void PublishAheadCallSnapshot();
		static void RefreshExpandedShaderSource(ShaderRecompiler::ShaderSource& source,
		                                        std::unique_ptr<ExpandCache>& cache,
		                                        const ShaderRecompiler::IR::SrtRuntime& runtime);
		bool RefreshCallSource(const ShaderRecompiler::IR::SrtRuntime& runtime);
		template <bool HasCalls>
		ShaderModule* FindModule(const ShaderRecompiler::IR::SrtRuntime& runtime,
		                         uint32_t push_data_cursor, bool& failed);
#if defined(ANYPS5_KYTY)
		template <bool HasCalls>
		ShaderModule* MatchModule(uint32_t push_data_cursor);
#endif
	};

	using ProgramKey = ShaderProgramKey;

	struct ProgramKeyHash {
		std::size_t operator()(const ProgramKey& key) const { return key.hash; }
	};

	using ModuleMap = std::unordered_map<uint64_t, const ShaderModule*>;

#if defined(ANYPS5_KYTY)
	std::unique_ptr<LinkedComputeStore>    m_linked_store;
#endif
	GraphicContext&                        m_graphics;
	ShaderRecompiler::IR::ImageHeapSource* m_image_heap;
	SampledDescriptorLimits                m_descriptor_limits;
	const bool m_compile_compute_pipelines;
	const size_t m_large_manifest_workers;
	const size_t m_manifest_workers;
	const PipelineRetention m_retention;
	std::shared_ptr<SpirvSpill> m_spill;
	friend struct PipelineCacheTestAccess;
	[[nodiscard]] size_t ManifestWorkerCount() const;
	CacheMap<ProgramKey, Program, ProgramKeyHash> m_program_cache KYTY_GUARDED_BY(m_program_lock);
	// MANIFEST-COMPUTE-REC: reverse index from a ShaderModule id to the program
	// key that owns it, built lazily under m_program_lock. Compute pipelines are
	// represented in the manifest by their module (M line) only, and a module
	// restored from the binary store has no other route back to the key fields
	// (hash, user data count, static-state switches) a manifest record needs.
	// MANIFEST-COMPUTE-REC2: invalidation is content-based (a generation bumped on
	// every module add/erase) plus a source-size fallback, so adding a module to an
	// existing program cannot leave a stale mapping behind.
	std::unordered_map<uint64_t, ProgramKey, std::hash<uint64_t>, std::equal_to<uint64_t>,
	                   MemoryTelemetry::PipelineAllocator<std::pair<const uint64_t, ProgramKey>>>
	    m_module_keys KYTY_GUARDED_BY(m_program_lock);
	size_t   m_module_keys_source_size KYTY_GUARDED_BY(m_program_lock) = 0; // program + table entries the index covers
	uint64_t m_module_generation KYTY_GUARDED_BY(m_program_lock)       = 0;
	uint64_t m_module_keys_generation KYTY_GUARDED_BY(m_program_lock)  = 0;
	std::array<uint32_t, static_cast<size_t>(ShaderType::TessellationEvaluation) + 1> m_compiled {};
	ProgramKey                             m_lookup_key KYTY_GUARDED_BY(m_program_lock);
	bool                                   m_guest_traversal KYTY_GUARDED_BY(m_program_lock) = false;
	bool                                   m_lane_pairs KYTY_GUARDED_BY(m_program_lock)      = false;
	bool                                   m_runtime_buffers KYTY_GUARDED_BY(m_program_lock) = false;
	std::unordered_set<uint64_t>           m_runtime_buffer_logged KYTY_GUARDED_BY(m_program_lock);
	bool                                   m_runtime_samplers KYTY_GUARDED_BY(m_program_lock) = false;
	std::unordered_set<uint64_t>           m_runtime_sampler_logged KYTY_GUARDED_BY(m_program_lock);
	std::unordered_set<uint64_t>           m_generic_unbound_logged KYTY_GUARDED_BY(m_program_lock);
	bool                                   m_queue_only KYTY_GUARDED_BY(m_program_lock)      = false;
	bool                                   m_queued KYTY_GUARDED_BY(m_program_lock)          = false;
	vk::PipelineCache             m_driver_cache = nullptr;
	std::filesystem::path         m_driver_cache_path;
	std::mutex                    m_driver_cache_mutex;
	std::mutex                    m_driver_cache_write_mutex;
	std::chrono::steady_clock::time_point m_next_driver_cache_save;
	std::chrono::steady_clock::time_point m_driver_cache_posted;
	bool                          m_driver_cache_dirty      = false;
	size_t                        m_driver_cache_pending    = 0;
	size_t                        m_driver_cache_saved_size = 0;
	uint64_t                      m_driver_cache_saved_hash = 0;
	// An on-disk cache rejected at load may be replaced even by a smaller save.
	// Set during load, then only touched by the store thread in WriteDriverCache.
	bool                          m_driver_cache_replace_allowed = false;
	bool                          m_driver_cache_rotated         = false;
	CacheMap<GraphicsPipelineKey, Pipeline, GraphicsPipelineKeyHash> m_graphics_pipelines;
	CacheMap<GraphicsPipelineKey, Pipeline, GraphicsPipelineKeyHash> m_native_graphics_pipelines;
	struct ForegroundPipeline {
		Pipeline    pipeline;
		const char* route                = nullptr;
		bool        driver_cache_written = true;
		// Harvest identity for a compile whose waiter stopped waiting on the
		// sync budget (ForegroundCompile abandoned result): key/stages serve
		// the graphics maps, compute_module (module id, 0 = graphics) and
		// compute_stage serve the compute map on a later lookup.
		GraphicsPipelineKey                key {};
		std::array<const ShaderModule*, 4> stages {};
		uint64_t                           compute_module = 0;
		const ShaderModule*                compute_stage  = nullptr;
		bool                               harvestable    = false;
	};
	ForegroundCompile<ForegroundPipeline> m_foreground_compile;
	// Per-compile budget for synchronous pipeline waits on the execute
	// thread (KYTY_SYNC_COMPILE_BUDGET_MS, default 4000, 0 = unlimited).
	// NoteSyncBudgetExceeded logs once per (kind, pipeline hash, expiry class).
	[[nodiscard]] static std::chrono::milliseconds SyncCompileBudgetMs();
	// Cumulative per-frame budget (KYTY_SYNC_FRAME_BUDGET_MS, default 8000,
	// 0 = disabled): accumulated sync wait within one frame (identity =
	// RenderContext flip number, FrameProfile open frame, or a window
	// anchored at the first sync wait when neither is available). The
	// effective deadline of each wait is min(per-compile, frame remaining).
	[[nodiscard]] static std::chrono::milliseconds SyncFrameBudgetMs();
	// LABEL-STALL: budget_ms >= 0 overrides the printed per-compile budget
	// (used when the binding deadline was the label-stall guard, below).
	void                                       NoteSyncBudgetExceeded(uint64_t hash, int64_t waited_ms,
	                                                                  const char* kind, int64_t frame_waited_ms = -1,
	                                                                  bool frame_exceeded = false, int64_t budget_ms = -1);
	// LABEL-STALL guard: total synchronous-wait budget (async segment +
	// foreground segment combined, anchored at the wait start) for one
	// compute pipeline fetch on the execute thread. The exec thread runs
	// dispatch ops and RELEASE_MEM label callbacks in one FIFO, so every
	// preceding dispatch's compile wait delays the label callback (and,
	// via bounded op/pending-write queues, the CP walk that would register
	// the label); the per-compile (4000 ms) + per-frame (2x8000 ms for
	// compute, reset per flip while the exec thread lags behind several
	// flips) budgets do not bound that aggregate latency. On guard expiry
	// the existing timeout path skips the dispatch (SkipLog NoPipeline +
	// dep-gate registration). LABEL-STALL3 qualification of "background
	// compile": async/manifest jobs already queued continue in the
	// background; a foreground job not yet queued at GUARD_MS=0
	// previously entry-aborted at its already-past deadline (compile deferred until
	// a later fetch after the callback drains — the LABEL-STALL3
	// foreground-entry pre-check now skips before entering RunUntil);
	// a GUARD_MS>0 foreground job queued before expiry does continue in
	// the background worker (abandoned-harvest).
	//
	// LABEL-STALL2 (FIFO-aware replacement for the blanket 100 ms guard,
	// which measured harmful in 6801 vs 6800: skips 183->3605 and GPL
	// stalls 117->722 by retry amplification, death earlier at frame 3157
	// vs 4477; compiles historically finish in 100-274 ms, so a blanket
	// 100 ms cut converts them into per-frame repeat skips):
	// - Default OFF: KYTY_LABEL_STALL_GUARD unset/empty or exactly "0"
	//   => no guard deadline at all (legacy per-compile 4000 ms +
	//   per-frame budgets only), and the queue is not even peeked.
	//   LABEL-STALL3 (MINOR-1): enable is exact-match — only exactly "1"
	//   enables; "0" exactly disables silently; every other value
	//   (incl. prefix matches "10"/"1abc") is logged and disables.
	//   Guard-off does NOT restore the pre-LABEL-STALL per-segment
	//   re-anchor semantics (MINOR-6): the per-compile deadline stays
	//   anchored at sync_wait_started across segments.
	// - KYTY_LABEL_STALL_GUARD=1 (exact) enables the FIFO-aware guard:
	//   at the sync-fetch decision in GetComputePipeline the pending
	//   exec queue is peeked once; a Callback op (the RELEASE_MEM lane,
	//   GpuOperationKind::Callback) within the next
	//   LabelStallCallbackWindow ops makes the guard deadline binding
	//   (default immediate: skip this fetch now, the queued label
	//   release is not starved; async/manifest jobs already queued
	//   continue in the background, a not-yet-queued foreground job is
	//   pre-check-skipped/deferred per the qualification above). No callback
	//   queued soon => no guard deadline, compile inline as legacy.
	//   LABEL-STALL3 (MINOR-2): the peek is a one-time snapshot at
	//   sync_wait_started, so a callback produced after that snapshot
	//   is missed by this fetch (false negative) and this fetch waits
	//   inline under the legacy budgets; the next fetch re-peeks.
	//   Window 32 chosen against queue depths (m_operations 4096,
	//   m_resolved 256): during a mega-dispatch burst the submit-end
	//   callback is thousands of ops away, so the guard stays silent in
	//   the burst and fires only for fetches within 32 ops of a callback,
	//   where skipping costs one dep-blocked dispatch (retained for
	//   replay) instead of starving the label.
	// - KYTY_LABEL_STALL_GUARD_MS (guard on only): max wait before the
	//   skip when a callback is queued; default 0 = immediate. Ignored
	//   when the guard is off or no callback is queued.
	[[nodiscard]] static bool                  LabelStallGuardEnabled();
	[[nodiscard]] static int64_t               LabelStallGuardMs();
	// LABEL-STALL2: exec-thread-only FIFO peek (single-consumer contract);
	// false on any other thread, without a render context, or when no
	// callback is within LabelStallCallbackWindow ops of the queue head.
	[[nodiscard]] bool                         LabelStallCallbackQueued() const;
	[[nodiscard]] static std::optional<std::chrono::steady_clock::time_point>
	                                             LabelStallGuardDeadline(std::chrono::steady_clock::time_point start,
	                                                                     bool callback_queued);
	static constexpr uint32_t                  LabelStallCallbackWindow = 32; // LABEL-STALL2
	void                                       DrainAbandonedForegroundCompiles();
	struct SyncFrameBegin {
		uint64_t                                              frame_key   = 0;
		int64_t                                               already_ms  = 0;
		int64_t                                               budget_ms   = 0;
		std::optional<std::chrono::steady_clock::time_point>  deadline;
	};
	// budget_ms_override < 0: use SyncFrameBudgetMs(). Compute segments pass
	// 2x the frame budget (producer-aware exemption: dispatches write the
	// buffers later indirect ops consume; skipping them under the graphics
	// budget leaves stale garbage that wedges the GPU - Class R).
	[[nodiscard]] SyncFrameBegin               BeginSyncFrameWait(std::chrono::steady_clock::time_point now,
	                                                            int64_t budget_ms_override = -1);
	void                                       DebitSyncFrameWait(uint64_t frame_key,
	                                                              std::chrono::steady_clock::time_point from,
	                                                              std::chrono::steady_clock::time_point to);
	// RAII segment accounting: construction opens a sync-wait segment in the
	// current frame, destruction (or FinishSegment) debits its elapsed time
	// to that frame's accumulated sync wait. Inactive when the frame budget
	// is disabled, so Deadline() is then nullopt and nothing is debited.
	class SyncFrameWait {
	public:
		explicit SyncFrameWait(PipelineCache* self, bool compute = false);
		~SyncFrameWait();
		SyncFrameWait(const SyncFrameWait&)            = delete;
		SyncFrameWait& operator=(const SyncFrameWait&) = delete;
		void                                       FinishSegment();
		[[nodiscard]] bool                         Active() const { return m_active; }
		[[nodiscard]] std::optional<std::chrono::steady_clock::time_point> Deadline() const {
			return m_begin.deadline;
		}
		[[nodiscard]] int64_t                      FrameWaitedMs(std::chrono::steady_clock::time_point now) const;
		[[nodiscard]] bool                         FrameExhausted(std::chrono::steady_clock::time_point now) const;
	private:
		PipelineCache*                             m_self      = nullptr;
		SyncFrameBegin                             m_begin;
		std::chrono::steady_clock::time_point      m_started {};
		bool                                       m_active = false;
	};
	std::mutex                                 m_sync_budget_mutex;
	std::unordered_set<uint64_t>               m_sync_budget_logged;
	// Pipelines whose sync compile already exhausted this frame's budget:
	// later lookups in the same frame fail fast (no re-wait, no harvest scan)
	// instead of re-deriving the same miss hundreds of times per frame.
	// Cleared when the frame key changes in BeginSyncFrameWait.
	std::unordered_set<uint64_t>               m_sync_frame_exhausted;
	// Compute modules whose driver-cache binary probe (FindComputePipeline)
	// already failed this frame. The probe creates/looks up real pipelines
	// and dominated flood-frame lookup cost (G7 CompOther); repeating it for
	// every miss of the same module in one frame is pure waste. Cleared on
	// frame change alongside m_sync_frame_exhausted.
	std::unordered_set<uint64_t>               m_compute_binary_miss;
	// Workstream B (dependency-aware scheduling): guest ranges written by
	// compute dispatches that were budget-skipped (producer outputs never
	// produced). Consumers intersecting these ranges must not execute
	// against stale data (Class R): they are skipped (counted, logged) --
	// deferral = the guest re-issues the PM4 packet on a later tick; there
	// is no host-side retry queue (bindings are reset at the skip site and
	// intervening ops may write the same buffers, so replay could reorder
	// writes). v2: entries are cross-frame. Each entry records the producer
	// shader hash + module id and the frame/flip it was registered in, and
	// stays live while the producer remains missing: same frame, or the
	// producer hash is back in the frame-exhausted memo ("compute-sync") on
	// a later frame, or its pipeline is not yet in m_compute_pipelines.
	// Expiry: producer pipeline present in the map (it ran), or the bounded
	// flip cap SkippedProducerMaxFlips (safety valve, logged) -- a producer
	// re-skipped in a later frame re-registers and refreshes its entries.
	// Conservatively registers ALL bound buffers of the skipped dispatch
	// as potential outputs. Guarded by m_sync_budget_mutex; the pipeline
	// presence probe reads m_compute_pipelines on the execute thread, like
	// GetComputePipeline itself (warmup inserts finish before frames run).
	struct SkippedProducerRange {
		uint64_t address          = 0;
		uint64_t size             = 0;
		uint64_t producer_hash   = 0;
		uint64_t producer_module = 0;
		uint64_t frame_key        = 0;
		uint64_t flip             = UINT64_MAX;  // UINT64_MAX: not flip-keyed
		uint64_t last_frame_key   = 0;
		uint32_t frames_observed  = 0;  // distinct frames seen (non-flip keys)
	};
	static constexpr uint32_t          SkippedProducerMaxFlips = 64;
	std::vector<SkippedProducerRange>  m_skipped_producer_ranges;
	[[nodiscard]] bool                 SkippedProducerLiveLocked(const SkippedProducerRange& entry,
	                                                             uint64_t frame_key);
	// Drops expired entries (m_sync_budget_mutex held); returns producer
	// hashes whose entries expired by the flip cap (log after unlocking).
	[[nodiscard]] std::vector<uint64_t> PruneSkippedProducersLocked(uint64_t frame_key);
	// (declarations moved to public section below)
	// Per-frame budget for synchronous binary-probe pipeline creation
	// (CreateGraphicsPipelineNow / FindComputePipeline): each probe can cost
	// tens of ms creating a real VkPipeline, and flood frames issued hundreds
	// (G7 measured 6.9 s in one 2000-lookup window). Probes are skipped once
	// the frame's probe spend reaches KYTY_PROBE_FRAME_BUDGET_MS (default
	// 200 ms, 0 = unlimited) and retry next frame; released entries are only
	// consumed when actually probed.
	uint64_t                                   m_probe_frame_key = 0;
	std::chrono::steady_clock::duration        m_probe_gfx_spent {};
	std::chrono::steady_clock::duration        m_probe_comp_spent {};
	[[nodiscard]] bool                         ProbeBudgetLeft(bool graphics);
	void                                       NoteProbeSpent(bool graphics,
	                                                        std::chrono::steady_clock::duration spent);
	[[nodiscard]] bool                         SyncFrameExhaustedFor(uint64_t hash, const char* kind);
	// Frame key (see BeginSyncFrameWait) of the most recent frame in which a
	// sync compile was skipped for budget reasons. Indirect-draw arg buffers
	// are typically written by a compute dispatch earlier in the same frame;
	// if that producer was skipped, the args the consumer reads are stale
	// garbage (Class R). RenderExecutor queries this to distrust unbounded
	// indirect args for the rest of such a frame.
	std::atomic<uint64_t>                      m_sync_skip_frame_key {0};
public:
	[[nodiscard]] bool                         AnySyncBudgetSkipThisFrame();
	// producer_hash/producer_module identify the skipped dispatch's shader
	// (0 = unknown: same-frame + cap retention only). Defaults keep the v1
	// call form source-compatible.
	void                                       NoteProducerSkipped(std::span<const std::pair<uint64_t, uint64_t>> ranges,
	                                                             uint64_t producer_hash = 0,
	                                                             uint64_t producer_module = 0);
	[[nodiscard]] bool                         SkippedProducerIntersects(
	                                            std::span<const std::pair<uint64_t, uint64_t>> ranges);
	// DEFER-REPLAY: vector sibling of SkippedProducerIntersects -- distinct
	// (producer_hash, producer_module) keys whose live skipped ranges
	// intersect `ranges`, in first-encounter order. Same lock/prune path and
	// early returns as the bool version; used only to stamp blocked_by on
	// consumer captures (renderCompute.cpp).
	[[nodiscard]] std::vector<std::pair<uint64_t, uint64_t>> SkippedProducerKeysIntersecting(
	                                            std::span<const std::pair<uint64_t, uint64_t>> ranges);
	// FB3C-P1: read-only query -- is the skipped-producer registry non-empty
	// after the usual lazy prune? Freshness-positive release for
	// DispatchIndirectThreads arms only in this dep-starved regime; an
	// empty registry keeps the legacy non-intersection release.
	[[nodiscard]] bool                         HasLiveSkippedProducers(); // FB3C-P1
	// Wider window (in guest flips) for cross-frame staleness: a producer
	// skipped in flip F leaves its output buffer unwritten for F..F+n, and
	// consumers in those flips still read garbage (Class R 673b/673c).
	[[nodiscard]] bool                         AnySyncBudgetSkipWithinFlips(uint32_t flips);
	// ------------------------------------------------------------------
	// DEFER-EXEC (dependency-aware deferred execution, PipelineCache only):
	// a producer dispatch skipped for budget (or a consumer dep-blocked on
	// it) used to DROP its work for that submission (fake completion),
	// corrupting downstream consumers (Amendment 2: skipping is temporary
	// containment only). Deferred producers are queued here instead: the
	// drain point takes due entries (TakeReadyDeferredProducers), drives
	// prioritized compilation (WantDeferredCompute outranks normal demand;
	// see WantManifestCompute), and replays the dispatch once the pipeline
	// exists (NoteProducerReplayed). Pipeline appearance alone releases
	// nothing (DEFER-FIX/B1): MarkProducerReady (hooked into
	// NoteInstalledComputeReady) only transitions matching entries
	// PendingCompile -> ReadyToReplay. Erasure and the Workstream-B
	// skipped-range release happen only when the caller confirms the
	// replay via NoteProducerReplayed. Entries expire after a bounded
	// number of ticks (counted + logged, never silent) measured from
	// their last activity tick (last_tick: re-noted, re-granted, or
	// drain-granted producers keep their window), and the queue is
	// bounded with LRU eviction (counted as dropped).
	// NoteProducerSkipped already auto-notes here, so existing
	// registration sites need no change; explicit NoteDeferredProducer is
	// for skip sites that never reached NoteProducerSkipped.
	enum class DeferredProducerState : uint8_t {
		PendingCompile,	 // pipeline not yet present: compile has priority
		ReadyToReplay,	 // pipeline present: replay the skipped dispatch
	};
	struct DeferredProducer {
		uint64_t                            shader_hash = 0;
		uint64_t                            module_id   = 0;
		// Guest (address, size) ranges the skipped dispatch would have
		// written; same element type as NoteProducerSkipped's span.
		std::vector<std::pair<uint64_t, uint64_t>> ranges;
		uint64_t                                     first_tick      = 0;
		uint64_t                                     last_tick       = 0;
		uint64_t                                     first_frame_key = 0;
		uint64_t                                     last_frame_key  = 0;
		uint32_t                                     attempts = 0;  // TakeReady grants
		uint32_t                                     blocks   = 0;  // re-skips/taints noted
		DeferredProducerState                        state    = DeferredProducerState::PendingCompile;
	};
	struct DeferredProducerCounters {
		uint64_t queued      = 0;  // new entries admitted
		uint64_t dropped     = 0;  // LRU evictions + unkeyed (hash==module==0) rejects
		uint64_t expired     = 0;  // tick-cap expiries (pipeline never appeared)
		uint64_t released    = 0;  // entries erased on replay-confirmed release only
		                    // (NoteProducerReplayed success; == replayed)
		uint64_t replayed    = 0;  // entries replayed by the caller (NoteProducerReplayed)
		uint64_t marked_ready = 0;  // PendingCompile -> ReadyToReplay transitions via
		                    // MarkProducerReady* only (lazy pipeline-present
		                    // promotions in prune/take/note are not counted)
		size_t   live        = 0;
	};
	struct DeferredProducerKey {
		uint64_t shader_hash = 0;
		uint64_t module_id   = 0;
		bool operator==(const DeferredProducerKey&) const = default;
	};
	struct DeferredProducerKeyHash {
		[[nodiscard]] size_t operator()(const DeferredProducerKey& key) const noexcept {
			uint64_t mix = key.module_id ^ (key.shader_hash * 0x9e3779b97f4a7c15ull);
			mix ^= mix >> 29u;
			mix *= 0xbf58476d1ce4e5b9ull;
			mix ^= mix >> 32u;
			return static_cast<size_t>(mix);
		}
	};
	// Queue a skipped/blocked producer. Returns false (counted dropped)
	// only when both ids are 0 (nothing to prioritize or release by).
	// If the producer pipeline is already present and no entry is queued,
	// nothing is admitted (returns true): there is no missing producer to
	// compile (taint-propagation notes after a successful lookup).
	// Re-noting an existing entry refreshes its last_tick (the tick-expiry
	// basis) and merges ranges, so continuously re-skipped producers keep
	// prioritization like the Workstream-B registry refresh.
	// frame_key==0 divergence (intentional, DEFER-FIX/M4): unlike
	// NoteProducerSkipped/SkippedProducerIntersects, which early-return
	// when no frame identity exists, this API (and TakeReady/Want below)
	// still operates with the deferred tick frozen at its last observed
	// value (tick expiry inert; capacity eviction still bounds the
	// queue). Parity early-return was rejected as not behavior-safe:
	// DEFER-DRAIN's key-0 path (sync budget disabled) depends on
	// TakeReadyDeferredProducers granting entries without frame identity.
	[[nodiscard]] bool                     NoteDeferredProducer(
	                                            uint64_t shader_hash, uint64_t producer_module,
	                                            std::span<const std::pair<uint64_t, uint64_t>> ranges);
	// Drain point: prune expired (skipped when the tick is unchanged
	// since the last prune), then return up to `budget` due entries
	// (copies; entries stay queued until replay/expiry/eviction --
	// MarkProducerReady no longer removes them).
	// Order: ReadyToReplay first, then oldest first_tick, most blocks,
	// most ranges. PendingCompile entries returned here get attempts++
	// and last_tick refreshed (also their tick-expiry basis).
	// budget==0 returns empty (still prunes).
	[[nodiscard]] std::vector<DeferredProducer> TakeReadyDeferredProducers(size_t budget);
	// Prioritization query for compile-demand sites: true while a deferred
	// entry for this producer is live (not tick-expired). Never prunes or
	// erases. Preconditions (DEFER-FIX/M1+M2): must NOT be called with
	// m_sync_budget_mutex held (it resolves BeginSyncFrameWait before
	// taking that mutex), and execute-thread only (see the queue comment
	// below: the mutex does not protect m_compute_pipelines).
	// Side effects (mutating query, documented DELIBERATELY): resolves
	// the frame key via BeginSyncFrameWait (frame rollover, memo clears,
	// DEFER-DRAIN hook) and advances the deferred tick when the frame
	// key is new, exactly like the other deferred entry points. A
	// tentative-tick (non-advancing) variant was rejected: frames
	// observed only through Want would stop counting toward tick
	// expiry, changing expiry outcomes versus the advancing form.
	[[nodiscard]] bool                     WantDeferredCompute(uint64_t module_id);
	[[nodiscard]] bool                     WantDeferredCompute(uint64_t shader_hash, uint64_t producer_module);
	[[nodiscard]] bool                     HasDeferredProducer(uint64_t shader_hash, uint64_t producer_module = 0);
	// Pipeline-appearance transition (DEFER-FIX/B1): matching deferred
	// entries go PendingCompile -> ReadyToReplay ONLY. No entry is
	// erased, no Workstream-B skipped range is released, and released++
	// does not move (marked_ready++ instead, per transitioned entry).
	// Matching uses the shared DeferredProducerMatches helper (exact
	// (hash,module) when both are non-zero; hash-only wildcard when
	// module==0; module-only wildcard when hash==0). Returns entries
	// transitioned by this call (already-Ready entries are not counted).
	// ByModule is the install-site funnel (NoteInstalledComputeReady
	// knows only the module id). Must not be called with
	// m_sync_budget_mutex held; execute-thread only (M2).
	uint32_t                               MarkProducerReady(uint64_t shader_hash, uint64_t producer_module = 0);
	uint32_t                               MarkProducerReadyByModule(uint64_t producer_module);
	// Caller actually re-executed the skipped dispatch. Success path
	// (DEFER-FIX/B1): matching deferred entries are erased
	// (replayed++/released++ per entry), and Workstream-B skipped
	// ranges are erased ONLY for an exact (hash,module) query matching
	// both entry fields AND whose frame_key != the current frame key
	// (mirrors SkippedProducerLiveLocked's same-frame-always-live
	// guard). A hash-only (hash,0) or module-only (0,module) wildcard
	// replay may erase/count deferred entries but must NOT erase
	// skipped ranges (the specific module whose dispatch replayed is
	// unproven) -- those ranges expire lazily via
	// SkippedProducerLiveLocked or a later exact replay. Call after
	// successful replay only; must not be called with
	// m_sync_budget_mutex held; execute-thread only (M1/M2).
	// Returns entries erased (0 = no replay confirmed for this key).
	uint32_t                               NoteProducerReplayed(uint64_t shader_hash, uint64_t producer_module = 0);
	[[nodiscard]] DeferredProducerCounters GetDeferredProducerCounters() const;
	// DEFER-DRAIN frame-boundary trigger: resolves the current frame key via
	// BeginSyncFrameWait, whose post-resolution hook performs the drain at
	// most once per distinct frame key (once per call when no frame identity
	// exists, e.g. KYTY_SYNC_FRAME_BUDGET_MS=0). A non-empty queue grants up
	// to KYTY_DEFERRED_DRAIN_BUDGET (default 8, clamped 0..64; 0 disables)
	// prioritized entries via TakeReadyDeferredProducers; the grant plus
	// WantDeferredCompute is the prioritized-compile signal -- nothing is
	// compiled synchronously here, and ReadyToReplay entries are only
	// counted/logged (replayed++ stays with the future renderCompute replay
	// wiring via NoteProducerReplayed). Empty queue: O(1) atomic fast path.
	// Precondition: m_sync_budget_mutex must NOT be held by the caller (same
	// precondition as BeginSyncFrameWait and the other deferred API).
	void                                   DrainDeferredProducersOncePerFrame();
private:
	uint64_t                                   m_sync_frame_key = 0;
	std::chrono::steady_clock::duration        m_sync_frame_waited {};
	std::chrono::steady_clock::time_point      m_sync_frame_window_start {};
	uint64_t                                   m_sync_frame_fallback_serial = 0;
	// DEFER-EXEC queue (see public API above). Queue state is guarded by
	// m_sync_budget_mutex, same as m_skipped_producer_ranges. The
	// pipeline-presence probe also reads m_compute_pipelines, but that
	// map is NOT protected by m_sync_budget_mutex (DEFER-FIX/M2): the
	// mutex serializes queue state only. Safety rests on execute-thread
	// confinement, which is load-bearing -- every current caller of the
	// deferred API runs on the execute thread, the only thread that
	// mutates m_compute_pipelines (async installs land in
	// m_async_ready_compute and are moved into the map on the execute
	// thread), exactly like SkippedProducerLiveLocked. Do not call the
	// deferred API from worker threads without a separate design.
	// Tick = count of distinct frame keys observed by the deferred API
	// (flip/profile/fallback keys from BeginSyncFrameWait); frozen when
	// no frame identity exists, so expiry then never fires (eviction
	// still bounds the queue). Capacity/expiry from env, parsed once in
	// pipelineCache.cpp: KYTY_DEFERRED_PRODUCER_MAX_ENTRIES (default
	// 4096) and KYTY_DEFERRED_PRODUCER_MAX_TICKS (default 64, mirroring
	// SkippedProducerMaxFlips; 0 = tick expiry disabled). No auxiliary
	// index is kept (DEFER-FIX/M3 deferred): scans are O(live), bounded
	// by capacity, and prune runs only on tick change.
	static constexpr size_t                    DeferredProducerRangeCap = 128;
	[[nodiscard]] static size_t              DeferredProducerCapacity();
	[[nodiscard]] static uint64_t            DeferredProducerMaxTicks();
	// DEFER-DRAIN: KYTY_DEFERRED_DRAIN_BUDGET (default 8, clamped 0..64;
	// 0 disables the frame-boundary drain). Parsed once in pipelineCache.cpp.
	[[nodiscard]] static size_t              DeferredDrainBudget();
	// Drain for an already-resolved frame key (0 = identity unavailable).
	// Called from BeginSyncFrameWait after m_sync_budget_mutex is released;
	// never call with that mutex held. Runs at most once per distinct
	// non-zero key; key 0 runs at most once per call. The in-progress flag
	// (set under the mutex, cleared after TakeReadyDeferredProducers, which
	// re-enters BeginSyncFrameWait) makes the nested hook a lock-free no-op.
	void                                   DrainDeferredProducersForFrame(uint64_t frame_key);
	std::unordered_map<DeferredProducerKey, DeferredProducer, DeferredProducerKeyHash>
	                                         m_deferred_producers;
	uint64_t                                 m_deferred_tick             = 0;
	uint64_t                                 m_deferred_frame_key        = 0;
	// Tick of the last full prune (DEFER-FIX/M3); UINT64_MAX until the
	// first prune so the first call always runs.
	uint64_t                                 m_deferred_last_prune_tick  = UINT64_MAX;
	std::atomic<uint64_t>                    m_deferred_queued {0}, m_deferred_dropped {0},
	                                             m_deferred_expired {0}, m_deferred_released {0},
	                                             m_deferred_replayed {0}, m_deferred_marked_ready {0};
	std::atomic<size_t>                      m_deferred_live {0};
	// DEFER-DRAIN once-per-frame state. Updated under m_sync_budget_mutex;
	// atomic so the already-drained / drain-in-progress cases are lock-free
	// O(1) skips on every BeginSyncFrameWait call.
	std::atomic<uint64_t>                    m_deferred_drain_frame_key {0};
	std::atomic<bool>                        m_deferred_drain_in_progress {false};
	uint64_t                               AdvanceDeferredTickLocked(uint64_t frame_key);
	[[nodiscard]] bool                       DeferredPipelinePresentLocked(uint64_t module_id) const;
	[[nodiscard]] bool                       DeferredExpiredLocked(const DeferredProducer& entry,
	                                                                 uint64_t tick) const;
	// Erases tick-expired entries (m_sync_budget_mutex held); returns them
	// for throttled logging after unlocking.
	[[nodiscard]] std::vector<DeferredProducer> PruneExpiredDeferredLocked(uint64_t tick);
	// Queue/refresh one entry (mutex held). `evicted` counts LRU drops.
	[[nodiscard]] bool                       NoteDeferredProducerLocked(
	                                            uint64_t shader_hash, uint64_t producer_module,
	                                            std::span<const std::pair<uint64_t, uint64_t>> ranges,
	                                            uint64_t frame_key, uint64_t tick, uint32_t& evicted);
	// Shared deferred-entry match (DEFER-FIX/M6): the one predicate for
	// Mark transitions, replay count+erase, and Want scans. Exact
	// (hash,module) keying when both query ids are non-zero; a zero
	// query id is a wildcard for that axis only (hash-only (hash,0)
	// matches any module for the hash; module-only (0,module) matches
	// any hash for the module); both zero matches nothing. Stored
	// (hash,0)/(0,module) entries therefore match only wildcard queries
	// on their zero axis; an exact (both non-zero) query never matches
	// a stored entry that has a zero on either axis.
	[[nodiscard]] static bool              DeferredProducerMatches(uint64_t entry_hash, uint64_t entry_module,
	                                                                 uint64_t query_hash, uint64_t query_module);
	// Install-time transition only (B1): PendingCompile -> ReadyToReplay
	// for matching entries; never erases entries or skipped ranges.
	uint32_t                               MarkProducerReadyLocked(uint64_t shader_hash, uint64_t producer_module);
	void                                   LogDeferredExpired(const std::vector<DeferredProducer>& expired,
	                                                           uint64_t max_ticks);
	void                                   LogDeferredEvicted(uint32_t evicted, size_t capacity);
	std::chrono::steady_clock::time_point m_use_logged {};
	std::optional<std::stop_callback<std::function<void()>>> m_cancel_on_stop;
	bool m_compile_workers_stopped = false;
	bool CompileGraphicsPipeline(Pipeline& pipeline, const GraphicsPipelineKey& key,
	                             const std::array<const ShaderModule*, 4>& stages);
	CacheMap<uint64_t, Pipeline>                                     m_compute_pipelines;
	std::unordered_map<uint64_t, ShaderTessellationInputInfo>                  m_tess_layouts KYTY_GUARDED_BY(m_program_lock);
	GraphicsPipelineKey m_last_graphics_key {};
	Pipeline*           m_last_graphics_pipeline = nullptr;
	ProgramSpinLock m_program_lock;

	struct CompileJob;
	static constexpr uint32_t CompileWorkers = DefaultCompileWorkers;
	using CompileMetrics = CompileTracker<ProgramKey, ProgramKeyHash>::Metrics;
	CompileTracker<ProgramKey, ProgramKeyHash> m_in_flight KYTY_GUARDED_BY(m_program_lock);
	[[nodiscard]] CompileMetrics GetCompileMetrics();
#if defined(ANYPS5_KYTY)
	std::unordered_set<ProgramKey, ProgramKeyHash> m_speculative_failed_programs KYTY_GUARDED_BY(m_program_lock);
	std::atomic<uint64_t> m_speculative_failed {0}, m_speculative_refused {0}, m_speculative_skipped {0};
	std::array<uint64_t, 3> m_speculative_logged {};
	std::unordered_set<ProgramKey, ProgramKeyHash> m_submit_ahead_pending KYTY_GUARDED_BY(m_program_lock);
	struct SubmitAheadStats {
		std::atomic<uint64_t> requested_graphics {0}, requested_compute {0}, known {0}, refused {0};
		std::atomic<uint64_t> finished {0}, used_ready {0}, used_compiling {0}, dropped {0};
	};
	SubmitAheadStats        m_submit_ahead;
	std::array<uint64_t, 8> m_submit_ahead_logged {};
	std::array<uint64_t, 12> m_compile_metrics_logged {};
	void NoteSubmitAheadRequest(const ProgramKey& key) KYTY_REQUIRES(m_program_lock);
	void NoteSubmitAheadLookup(const ProgramKey& key, Program* program) KYTY_REQUIRES(m_program_lock);
	void NoteSubmitAheadDone(const ProgramKey& key, Program* program) KYTY_REQUIRES(m_program_lock);
	[[nodiscard]] bool TakesSpeculativeCompile(Program& program, const ProgramKey& key,
	                                           const ShaderRecompiler::IR::ResourceSpecialization& specialization,
	                                           uint32_t push_data_cursor, bool unread) KYTY_REQUIRES(m_program_lock);
#endif
	std::mutex                                               m_job_mutex;
	std::condition_variable                                  m_job_available;
	std::condition_variable                                  m_workers_done;
	std::deque<std::unique_ptr<CompileJob>>                  m_jobs;
	bool                                                     m_stopping = false;
	size_t                                                   m_workers_active = 0;
	std::vector<std::jthread>                                m_workers;

	ShaderStoreWriter m_store;
	std::filesystem::path m_store_marker_path;
	std::jthread      m_driver_cache_timer;

	bool ResolveGraphicsPrograms(const HW::Context& context, const HW::UserConfig& user_config,
	                             const HW::Shader& shaders, DrawRenderState& state,
	                             ProgramResolution* ahead, bool prefer_generic = true);
	template <typename InputInfo>
	const ShaderModule* GetProgram(const ShaderParams& params, InputInfo& input_info,
	                               uint32_t& push_data_cursor, bool prefer_generic = true) KYTY_REQUIRES(m_program_lock);
	template <typename InputInfo>
	const ShaderModule* GetRuntimeBufferProgram(const ShaderParams& params, InputInfo& input_info,
	                                            uint32_t& push_data_cursor, bool prefer_generic = true) KYTY_REQUIRES(m_program_lock);
	template <typename InputInfo>
	const ShaderModule* GetRuntimeSamplerProgram(const ShaderParams& params, InputInfo& input_info,
	                                             uint32_t& push_data_cursor, bool prefer_generic = true) KYTY_REQUIRES(m_program_lock);
	template <typename InputInfo>
	const ShaderModule* GetAhead(const ShaderParams& params, InputInfo& input_info,
	                             uint32_t& push_data_cursor, ProgramResolution& ahead)
	    KYTY_NO_THREAD_SAFETY_ANALYSIS;
#if defined(ANYPS5_KYTY)
	const ShaderModule* RestoreLinkedModule(const ProgramKey& key, Program& program,
	                                        const ShaderRecompiler::CompileOptions& options,
	                                        std::span<const uint32_t> code, uint32_t cursor);
#endif
	const ShaderModule* CompileModule(Program& program, const ProgramKey& key,
	                            ShaderRecompiler::CompileOptions  options,
	                            ShaderRecompiler::TranslateResult translated,
	                            uint32_t push_data_cursor, std::span<const uint32_t> code);
	std::optional<ShaderModule> BuildModule(const ProgramKey& key, const ShaderRecompiler::CompileOptions& options,
	                         ShaderRecompiler::TranslateResult                   translated,
	                         const ShaderRecompiler::IR::ResourceSpecialization& specialization,
	                         std::span<const uint32_t> function_code, uint32_t push_data_cursor,
	                         std::vector<uint32_t>& spirv, std::vector<uint32_t>& plain_spirv,
	                         std::string* table_refusal = nullptr) const;
	void AddedModule(const ProgramKey& key, const Program& program, const ShaderModule& module,
	                 const std::vector<uint32_t>& spirv, const std::vector<uint32_t>& plain_spirv,
	                 const ShaderRecompiler::CompileOptions& options,
	                 std::span<const uint32_t> code, uint32_t push_data_cursor);
	void CountAddedModule(const ProgramKey& key, const Program& program, const ShaderModule& module);
	void PersistAddedModule(const ProgramKey& key, const Program& program, const ShaderModule& module,
	                        const std::vector<uint32_t>& spirv, const std::vector<uint32_t>& plain_spirv,
	                        const ShaderRecompiler::CompileOptions& options,
	                        std::span<const uint32_t> code, uint32_t push_data_cursor);
	void DestroyModule(const ShaderModule& module) const;
#if defined(ANYPS5_KYTY)
	void LockPrograms(std::source_location where = std::source_location::current()) KYTY_ACQUIRE(m_program_lock);
#else
	void LockPrograms() KYTY_ACQUIRE(m_program_lock);
#endif
	void UnlockPrograms() KYTY_RELEASE(m_program_lock);
	void AssumeProgramsConfined() noexcept KYTY_ASSERT_CAPABILITY(m_program_lock) {}
	// MANIFEST-COMPUTE-REC2: m_module_keys invalidation. Every mutation of the
	// modules held by m_program_cache/m_table_programs bumps the generation;
	// IndexedProgramKey rebuilds when it changed (or when the source map size
	// did) and re-validates a hit before trusting it.
	void              NoteModulesChanged() KYTY_REQUIRES(m_program_lock);
	void              InvalidateModuleIndex() KYTY_REQUIRES(m_program_lock);
	void              RebuildModuleIndex(size_t source_size) KYTY_REQUIRES(m_program_lock);
	[[nodiscard]] bool ModuleIndexEntryValid(uint64_t module_id,
	                                         const ProgramKey& key) const KYTY_REQUIRES(m_program_lock);
	[[nodiscard]] const ProgramKey* IndexedProgramKey(uint64_t module_id) KYTY_REQUIRES(m_program_lock);
	const ShaderModule* GetComputeProgramQueued(const HW::ComputeShaderInfo& regs, ShaderComputeInputInfo& input_info,
	                                            bool& queued, const char* source, bool guest_traversal,
	                                            bool lane_pairs);
	template <typename InputInfo>
	bool QueueCompile(const ProgramKey& key, const ShaderParams& params, const InputInfo& input_info,
	                  uint32_t                                            push_data_cursor,
	                  const ShaderRecompiler::IR::ResourceSpecialization* specialization,
	                  bool                                                guest_traversal = false,
	                  bool                                                speculative     = false,
	                  bool                                                lane_pairs      = false)
	    KYTY_REQUIRES(m_program_lock);
	bool WaitForCompile(const ProgramKey& key) KYTY_REQUIRES(m_program_lock);
	void PurgeQueuedCompile(const ProgramKey& key) KYTY_REQUIRES(m_program_lock);
	template <typename InputInfo>
	void RunCompileJob(CompileJob& job, InputInfo& input_info);
	void CompileWorker(const std::stop_token& stop);
	void RequestStopWorkers();
	[[nodiscard]] bool WaitWorkersUntil(std::chrono::steady_clock::time_point deadline);
	void StopWorkers();
#if defined(ANYPS5_KYTY)
	bool ComputePipelineReady(const ShaderModule& module, bool ahead = false);
	static bool CanCoverEmptyComputePipeline(const ShaderModule& empty, const ShaderModule& populated);
	void NoteInstalledComputeReady(uint64_t module_id, const Pipeline& pipeline);
	std::vector<ShaderRecompiler::IR::ComputeModuleState> ComputeModuleStates(const Program& program);
	ShaderRecompiler::IR::ComputeModuleProbe ComputeModuleProbeOf(const Program& program, bool ahead);
	size_t FindReadyComputeVariant(const Program& program, ShaderRecompiler::IR::ResourceSnapshot& resources,
	                               const ShaderRecompiler::IR::ResourceSpecialization& specialization,
	                               uint32_t push_data_cursor, const ShaderModule* exact, bool ahead,
	                               bool rematerialize = false, const ShaderRecompiler::IR::SrtRuntime* runtime = nullptr);
	ShaderModule* ServeComputeVariant(Program& program, const ShaderRecompiler::IR::SrtRuntime& runtime,
	                                  uint32_t push_data_cursor, const ShaderModule* exact);
	void          WidenComputeVariant(Program& program, uint64_t hash, uint32_t push_data_cursor,
	                                  std::optional<std::pair<ShaderRecompiler::IR::ResourceSpecialization,
	                                                          ShaderRecompiler::IR::ResourceSnapshot>>& natural)
	    KYTY_REQUIRES(m_program_lock);
	void          FallbackComputeVariant(Program& program, uint64_t hash,
	                                     const ShaderRecompiler::IR::SrtRuntime& runtime, uint32_t push_data_cursor,
	                                     std::optional<std::pair<ShaderRecompiler::IR::ResourceSpecialization,
	                                                             ShaderRecompiler::IR::ResourceSnapshot>>& natural)
	    KYTY_REQUIRES(m_program_lock);
#endif

	struct TableVariant {
		ShaderRecompiler::IR::ResourceSpecialization specialization;
		uint32_t                                     push_data_cursor = 0;
		bool                                         done             = false;
		std::shared_ptr<std::atomic<bool>>           waiting = std::make_shared<std::atomic<bool>>(false);
		std::optional<ShaderModule>                  module;
		std::string                                  refusal;
	};
	std::unordered_map<ProgramKey, std::deque<TableVariant>, ProgramKeyHash> m_table_programs KYTY_GUARDED_BY(m_program_lock);
	template <typename InputInfo>
	TableProgram GetTableProgram(const ShaderParams& params, const InputInfo& input_info,
	                             const ShaderRecompiler::IR::ResourceSpecialization& specialization,
	                             uint32_t push_data_cursor);
	template <typename InputInfo>
	void RunTableJob(CompileJob& job, InputInfo& input_info);

	struct AsyncPipelineJob {
		bool                               compute  = false;
		bool                               native   = false;
		bool                               released = false;
		GraphicsPipelineKey                key {};
		std::array<const ShaderModule*, 4> stages {};
		const ShaderModule*                module  = nullptr;
		bool                               awaited = false;
		bool                               library = false;
	};
	std::deque<AsyncPipelineJob> m_restore_jobs;
	std::vector<GraphicsPipelineKey> m_stage_raster_keys;
	std::vector<GraphicsPipelineKey> m_stage_fragment_keys;
	std::unordered_set<uint64_t>     m_stage_library_queued;
	void                             ChooseStageLibraryKeys();
	void                             QueueStageLibrary(const ShaderModule& module, bool native);
	void                             QueueGenericSamplerForm(const ManifestModule& form, std::span<const uint32_t> words);
	void                             AddGenericSamplerForm(ManifestModule sister, std::span<const uint32_t> words);
	void                             AddDeferredSamplerForms();
	void                         QueueStoredStageLibraries();
	void CreateManifestStageLibrary(const AsyncPipelineJob& job, const std::stop_token& stop, bool resumed = false);
	void PrepareManifestLibraries(const GraphicsPipelineKey& key, const std::array<const ShaderModule*, 4>& stages,
	                              bool from_assets, const std::stop_token& stop, bool resumed);
	std::unordered_set<GraphicsPipelineKey, GraphicsPipelineKeyHash> m_async_pending_graphics;
	std::unordered_set<uint64_t>                                     m_async_pending_compute;
	// Compute jobs an async/rehydrate worker has taken off the queue. The
	// foreground demand wait treats these as owned work instead of falling
	// back and compiling a second copy.
	std::unordered_set<uint64_t>                                     m_async_running_compute;
	std::unordered_set<GraphicsPipelineKey, GraphicsPipelineKeyHash> m_async_failed_graphics;
	CacheMap<GraphicsPipelineKey, Pipeline, GraphicsPipelineKeyHash> m_async_ready;
	struct AsyncNativePipeline {
		std::shared_ptr<std::atomic<bool>> done = std::make_shared<std::atomic<bool>>(false);
		Pipeline                           pipeline;
	};
	CacheMap<GraphicsPipelineKey, AsyncNativePipeline, GraphicsPipelineKeyHash> m_async_native;
	std::shared_ptr<const std::atomic<bool>>                                   m_pipeline_waiting;
	CacheMap<uint64_t, Pipeline>                                     m_async_ready_compute;
#if defined(ANYPS5_KYTY)
	std::unordered_set<uint64_t>                                               m_installed_compute_ready;
	struct ReleasedGraphicsEntry {
		GraphicsPipelineKey                key {};
		std::array<const ShaderModule*, 4> stages {};
	};
	std::unordered_set<GraphicsPipelineKey, GraphicsPipelineKeyHash>           m_released_graphics;
	std::unordered_map<uint64_t, std::vector<ReleasedGraphicsEntry>>           m_released_graphics_by_stage;
	std::unordered_set<GraphicsPipelineKey, GraphicsPipelineKeyHash>           m_async_released_graphics;
	std::unordered_set<uint64_t>                                               m_released_compute;
	std::unordered_map<uint64_t, const ShaderModule*>                          m_released_compute_modules;
	size_t                                                                     m_pre_rehydrated = 0;
	std::unordered_set<uint64_t>                                               m_rehydrating_compute;
	std::unordered_set<GraphicsPipelineKey, GraphicsPipelineKeyHash>           m_cached_ready_graphics;
	std::unordered_set<uint64_t>                                               m_cached_ready_compute;
	[[nodiscard]] bool StartupStages(std::span<const ShaderModule* const> stages) const;
	[[nodiscard]] bool TakeReleasedGraphics(const GraphicsPipelineKey& key);
	[[nodiscard]] bool TakeReleasedCompute(uint64_t module_id);
	void               NoteReleasedReuse(bool reused, const char* kind, uint64_t key);
	void               DestroyPreparedPipeline(Pipeline& pipeline) const;
	size_t             ReleaseCachedReadyPipelines();
	void               RehydrateReleasedComputeAhead(std::span<const ShaderModule* const> modules);
	void               RehydrateReleasedGraphicsAhead(uint64_t stage_module_id);
	size_t             QueueReleasedGraphicsRehydrates(uint64_t stage_module_id, size_t limit);
	void               PreRehydrateWarmPipelines(bool has_headroom);
#endif
	std::unordered_set<uint64_t>                                               m_async_asked_compute;
	std::mutex                                                       m_async_mutex;
	std::condition_variable                                          m_async_available;
	std::condition_variable                                          m_async_finished;
	std::condition_variable                                          m_async_done;
	std::deque<AsyncPipelineJob>                                     m_async_jobs;
	std::deque<AsyncPipelineJob>                                     m_async_sibling_jobs;
	void QueueSiblingPipeline(const GraphicsPipelineKey& key, const std::array<const ShaderModule*, 4>& stages,
	                          const ShaderModule* pixel);
	bool                                                             m_async_stopping = false;
	size_t                                                           m_async_active = 0;
	std::vector<std::jthread>                                        m_async_threads;
#if defined(ANYPS5_KYTY)
	std::condition_variable                                          m_rehydrate_available;
	std::deque<AsyncPipelineJob>                                     m_rehydrate_jobs;
	std::vector<std::jthread>                                        m_rehydrate_threads;
#endif
	bool                                                             m_async_handoff = false;
	std::unordered_set<GraphicsPipelineKey, GraphicsPipelineKeyHash> m_claimed_graphics;
	std::unordered_set<uint64_t>                                     m_claimed_compute;

	std::mutex              m_precompile_mutex;
	std::condition_variable m_precompile_done;
	bool                    m_precompile_active = false;
	std::jthread            m_precompile;
	void                    StartPrecompile();
	void                    RequestStopPrecompile();
	[[nodiscard]] bool      WaitPrecompileUntil(std::chrono::steady_clock::time_point deadline);
	void                    Precompile(const std::stop_token& stop);

	struct PipelineStall {
		uint32_t                              threads = 0;
		std::chrono::steady_clock::time_point since;
		std::chrono::steady_clock::time_point ended;
#if defined(ANYPS5_KYTY)
		uint64_t                              hash = 0;
		std::chrono::steady_clock::time_point hash_since;
		const char*                           what = nullptr;
		const char*                           why  = nullptr;
#endif
	};
	class GuestClockHold {
	public:
		GuestClockHold();
		~GuestClockHold();
		KYTY_CLASS_NO_COPY(GuestClockHold);
	};
	class StallScope {
	public:
		explicit StallScope(PipelineCache& cache);
#if defined(ANYPS5_KYTY)
		StallScope(PipelineCache& cache, const char* what, uint64_t hash, const char* why = nullptr,
		           bool hold_clock = true);
		StallScope(PipelineCache& cache, const char* what, const ShaderModule& module);
		void Stages(const std::array<const ShaderModule*, 4>& stages);
#endif
		~StallScope();
		KYTY_CLASS_NO_COPY(StallScope);

	private:
		StallScope(PipelineCache& cache, bool hold_clock);
		PipelineCache&                m_cache;
		std::optional<GuestClockHold> m_clock_hold;
		Common::FrameProfile::Scope   m_frame_stage {Common::FrameProfile::Stage::CompileWait};
#if defined(ANYPS5_KYTY)
		std::chrono::steady_clock::time_point m_started;
		const char*                           m_what = nullptr;
		uint64_t                              m_hash = 0;
		const char*                           m_why  = nullptr;
		std::array<uint64_t, 4>               m_variants {};
		std::array<uint64_t, 4>               m_programs {};
		bool                                  m_compute = false;
#endif
	};
	mutable std::mutex m_stall_mutex;
	PipelineStall      m_stall;
	[[nodiscard]] PipelineStall GetPipelineStall() const;
#if defined(ANYPS5_KYTY)
	struct ShaderWait {
		const StallScope* scope;
		uint64_t hash;
		std::chrono::steady_clock::time_point since;
		const char* what;
		const char* why;
	};
	std::vector<ShaderWait> m_shader_waits;
	struct StallStats {
		uint64_t count      = 0;
		uint64_t total_ns   = 0;
		uint64_t max_ns     = 0;
		uint64_t over_100ms = 0;
		uint64_t over_500ms = 0;
		uint64_t pipelines  = 0;
	};
	StallStats            m_stall_stats;
	StallStats            m_stall_logged;
	std::atomic<uint64_t> m_pipelines_created {0};
	void                  LogStallStats(bool force);
	std::unordered_map<uint64_t, std::string> m_wait_causes;
	void NoteWaitCause(const ProgramKey& key, const Program& program, const ShaderModule& module)
	    KYTY_NO_THREAD_SAFETY_ANALYSIS;
	[[nodiscard]] std::string ProgramWaitCause(const ProgramKey& key, const Program& program,
	                                           const ShaderModule& module) const KYTY_NO_THREAD_SAFETY_ANALYSIS;
	[[nodiscard]] std::string StallCause(std::span<const uint64_t> variants, std::span<const uint64_t> programs,
	                                     bool compute, const char* route) const;
	[[nodiscard]] static std::string TakeAddedCause();
	[[nodiscard]] std::string StartupRefusal(uint64_t program, bool generic) const;
	[[nodiscard]] int KnownProgram(uint64_t program) const;

public:
	static void NoteGenericServe(GenericServe state, uint64_t program = 0);
	[[nodiscard]] size_t LivePipelines() const noexcept { return m_graphics_pipelines.size() + m_compute_pipelines.size(); }

private:
#endif

#if defined(ANYPS5_KYTY)
	std::unique_ptr<PipelineLibraries>     m_libraries;
	std::vector<vk::Pipeline>              m_retired_pipelines;
	std::vector<OptimizedGraphicsPipeline> m_optimized_deferred;
	uint64_t                               m_optimized_seen = 0;
	size_t                                 m_optimized_scanned = 0;
	[[nodiscard]] AsyncDraw HeldDraw(const CommandBuffer& command, const DrawRenderState& state,
	                                 const DrawTargets& targets) const;
	[[nodiscard]] bool LiveTargets(const DrawTargets& targets) const;
	std::atomic<RenderContext*> m_render {nullptr};
	enum class GraphicsProbe { Whole, ReadyLibraries, CachedLibraries };
	bool CreateGraphicsPipelineNow(Pipeline& pipeline, const GraphicsPipelineKey& key,
	                               const std::array<const ShaderModule*, 4>& stages,
	                               GraphicsProbe probe = GraphicsProbe::ReadyLibraries);
	bool CreateGraphicsPipelineFast(Pipeline& pipeline, const GraphicsPipelineKey& key,
	                                const std::array<const ShaderModule*, 4>& stages);
	Pipeline* CachedReadyGraphicsPipeline(const GraphicsPipelineKey& key, const std::array<const ShaderModule*, 4>& stages,
	                                      const HW::Shader& shaders, uint64_t shader_hash, bool released);
	Pipeline* LinkReadyGraphicsPipeline(const GraphicsPipelineKey& key, const std::array<const ShaderModule*, 4>& stages,
	                                    const HW::Shader& shaders, uint64_t shader_hash);
	std::unordered_set<GraphicsPipelineKey, GraphicsPipelineKeyHash> m_unlinkable_graphics;
	std::unordered_set<GraphicsPipelineKey, GraphicsPipelineKeyHash> m_uncached_graphics;
	void ApplyOptimizedPipelines();

	struct ChainJob;
	std::mutex                              m_chain_mutex;
	std::condition_variable                 m_chain_available;
	std::condition_variable                 m_chain_done;
	std::deque<std::unique_ptr<ChainJob>>   m_chain_jobs;
	bool                                    m_chain_stopping = false;
	size_t                                  m_chain_active = 0;
	std::vector<std::jthread>               m_chain_threads;
	std::atomic<uint64_t> m_async_first_waits {0}, m_async_first_wait_ns {0}, m_async_first_ready {0},
	    m_async_probes {0}, m_async_probe_ns {0}, m_async_created_now {0};
	std::atomic<uint64_t> m_async_dropped {0}, m_async_abandoned {0};
	uint64_t              m_async_abandoned_logged = 0;
	size_t                m_async_queue_limit = 512;
	std::atomic<uint64_t> m_chain_queued {0}, m_chain_dropped {0}, m_chain_prepared {0}, m_chain_failed {0},
	    m_chain_compiled {0}, m_chain_ns {0};
	std::array<std::atomic<uint64_t>, static_cast<size_t>(ChainRefusal::Count)> m_chain_refused {};
	void NoteFirstWait(std::chrono::steady_clock::time_point started, bool ready);
	void QueueChain(std::unique_ptr<ChainJob>&& job);
	void ChainWorker(uint32_t index);
	void RequestStopChains();
	[[nodiscard]] bool WaitChainsUntil(std::chrono::steady_clock::time_point deadline);
	void StopChains();
	void RunChain(ChainJob& job);
	template <typename InputInfo>
	const ShaderModule* ChainModule(const ShaderParams& params, InputInfo& input_info, uint32_t& push_data_cursor,
	                                ShaderRecompiler::IR::ResourceSnapshot& resources);
#endif
	void QueueAsyncPipeline(const AsyncPipelineJob& job);
	template <typename Matches>
	bool TakeQueuedAsyncPipeline(Matches&& matches, AsyncPipelineJob* taken = nullptr);
	void AsyncPipelineWorker(const std::stop_token& stop);
#if defined(ANYPS5_KYTY)
	void RehydrateWorker(const std::stop_token& stop);
#endif
	void RequestStopAsyncPipelines();
	[[nodiscard]] bool WaitAsyncPipelinesUntil(std::chrono::steady_clock::time_point deadline);
	void StopAsyncPipelines();
	bool WaitGraphicsPipeline(std::unique_lock<std::mutex>& lock, const GraphicsPipelineKey& key,
	                          std::optional<std::chrono::steady_clock::time_point> until);
	void EaseMemoryWhileWaiting(std::unique_lock<std::mutex>& lock);
	void CreateComputePipelineAhead(const ShaderModule& module);
#if defined(ANYPS5_KYTY)
	void RequestComputePipelineAhead(const ShaderModule& module);
#endif
	bool SampledDescriptorBudgetFits(std::span<const ShaderModule* const> stages) const;
	void ClaimPipeline(const GraphicsPipelineKey& key);
	void ClaimComputePipeline(uint64_t module_id);
	bool InitializeDriverCache();
	void CheckpointDriverCache(bool slow_creation = false);
	void NoteCreatedPipeline(std::chrono::steady_clock::time_point started);
	void PostDueDriverCache(bool force = false);
	void WriteDriverCache(bool checkpoint);

	void WarmUp(const std::filesystem::path& path, bool driver_cache_restored);
	void WarmUpNativePipelines() KYTY_REQUIRES(m_program_lock);
	void CollectDeferredWalkers() KYTY_REQUIRES(m_program_lock);
	void WarmSrtWalkers();
	void LogSrtWalkers(std::string_view when) const;
	struct DeferredWalker {
		const ShaderRecompiler::IR::ResourcePlan* plan = nullptr;
		std::vector<uint64_t>                     hashes;
	};
	std::vector<DeferredWalker>                            m_deferred_walkers;
	std::unique_ptr<ShaderRecompiler::IR::SrtWalkerWarmer> m_walker_warmer;
	size_t RestoreStoreRecords(std::span<const uint8_t> bytes, std::span<const uint8_t> header);
	size_t RestoreShaderStore(const std::filesystem::path& path, std::span<const uint8_t> header, uint64_t stamp,
	                          bool& used_index, bool& read_failed, std::string& mismatch_reason);
	std::vector<ProgramKey> RestoredProgramKeys();
	std::shared_ptr<const StoreFile> m_store_file;
	struct StoreRecord;
	bool ReadRecord(std::span<const uint8_t> frame, uint64_t offset, StoreRecord& record) const;
	bool AddRecord(StoreRecord& record) KYTY_REQUIRES(m_program_lock);
	void StoreModule(const ProgramKey& key, const Program& program, const ShaderModule& module,
	                 const std::vector<uint32_t>& spirv, const std::vector<uint32_t>& plain_spirv);
	void StoreTableModule(const ProgramKey& key, uint32_t cursor, const ShaderModule& module,
	                      const std::vector<uint32_t>& spirv, const std::vector<uint32_t>& plain_spirv);
	void StorePipeline(const GraphicsPipelineKey& key);
	void StoreNativePipeline(const GraphicsPipelineKey& key, const std::array<const ShaderModule*, 4>& stages);
	bool ResolveTessellationLayout(const HW::ShaderRegisters& sh, const ShaderParams& ls,
	                               const ShaderParams& hs, uint64_t address, bool lookup_only,
	                               ShaderTessellationInputInfo& tess) KYTY_REQUIRES(m_program_lock);
	void StoreLayout(uint64_t key, const ShaderTessellationInputInfo& layout);
	[[nodiscard]] ModuleMap MapModules() const KYTY_REQUIRES(m_program_lock);
	bool CreateGraphicsPipeline(Pipeline& pipeline, const GraphicsPipelineKey& key,
	                            const ModuleMap& modules);

	std::unordered_set<uint64_t> m_baked_stride_programs;
	[[nodiscard]] bool RuntimeStride(ShaderType stage, uint64_t program_hash) const {
		return stage == ShaderType::Vertex || stage == ShaderType::Mesh || stage == ShaderType::Pixel ||
		       (stage == ShaderType::Compute && !m_baked_stride_programs.contains(program_hash));
	}
	void DecideRuntimeStrides(std::span<PipelineManifest*> manifests);

	struct ManifestState;

	class CompilationTicket {
	public:
		CompilationTicket() = default;
		CompilationTicket(ManifestState* state, uint64_t ticket): m_state(state), m_ticket(ticket) {}
		CompilationTicket(const CompilationTicket&) = delete;
		CompilationTicket& operator=(const CompilationTicket&) = delete;
		~CompilationTicket();
		explicit operator bool() const { return m_state != nullptr; }
		void Reset();

	private:
		ManifestState* m_state = nullptr;
		uint64_t m_ticket = 0;
	};

	CompilationTicket AdmitWorker(const std::stop_token& stop, size_t words, bool driver, bool awaited = false,
	                              bool speculative = false, bool background = false);
	CompilationTicket AdmitOptimization(const std::stop_token& stop, size_t words);
	struct ManifestStateDeleter {
		void operator()(ManifestState* state) const;
	};
	std::unique_ptr<ManifestState, ManifestStateDeleter> m_manifest;
	bool                           m_manifest_warm = false;

	void OpenManifest();
	void RequestStopManifest();
	[[nodiscard]] bool WaitManifestUntil(std::chrono::steady_clock::time_point deadline);
	void CloseManifest();
	void RecordModule(const ProgramKey& key, const ShaderRecompiler::CompileOptions& options,
	                  std::span<const uint32_t> code, uint32_t push_data_cursor,
	                  const ShaderModule& module);
	// MANIFEST-COMPUTE-REC: record the module behind a created compute pipeline
	// (the manifest's only compute-pipeline representation) when this session
	// has not recorded it yet, so the saver flushes it into the .kpm.
	// MANIFEST-COMPUTE-REC2: input may be null when the caller has only the
	// installed pipeline/module (harvest, startup flush); the recipe is then
	// rebuilt from the owning program key's static state.
	void RecordComputePipeline(const ShaderModule& module, const ShaderComputeInputInfo* input);
	// MANIFEST-COMPUTE-REC2: compute pipelines installed before the manifest was
	// opened (WarmUp installs into m_compute_pipelines directly) are recorded
	// once the manifest exists, from the modules still present in the program maps.
	void RecordInstalledComputePipelines();
	void NoteMissingGraphicsPipeline(const GraphicsPipelineKey& key, const HW::Shader& shaders);
	bool RecordPipeline(const GraphicsPipelineKey& key, const ManifestFloatModes& float_modes);
	void CaptureQueuedPipeline(const GraphicsPipelineKey& key, const HW::Shader& shaders);
	void NoteFloatModes(Pipeline& pipeline, const GraphicsPipelineKey& key, const HW::Shader& shaders);
	void RecordLayout(uint64_t key, const ShaderTessellationInputInfo& layout);
	static void OnShaderMapped(void* userdata, uint64_t hash, std::span<const uint32_t> code);
	bool ProvideCode(uint64_t hash, std::span<const uint32_t> code, bool from_guest);
	void PrepareSamplerCandidatePlan(uint32_t index, std::span<const uint32_t> code, const std::stop_token& stop);
	void CodeStoreThread(const std::stop_token& stop);
	bool ScanGameFiles(const std::stop_token&                                          stop,
	                   const std::function<void(uint64_t, std::span<const uint32_t>)>& append);
	void ManifestWorker(const std::stop_token& stop, bool allow_large, bool prefer_translation);
	void StartManifestWorkers();
	bool WantManifestGraphics(const GraphicsPipelineKey& key);
	bool WantManifestCompute(uint64_t module_id);
	// True when the manifest already holds a not-yet-started job for this
	// module (a promotion, a deferred compile, or a large-compute FIFO entry).
	[[nodiscard]] bool ManifestComputeQueued(uint64_t module_id);
	// Liveness of a foreground demand. The caller holds m_async_mutex.
	[[nodiscard]] ComputeDemandLiveness ComputeDemandState(uint64_t module_id);
	// Drop a demand/queued large job after the foreground takes the work over.
	void AbandonDemandedCompute(uint64_t module_id);
	std::optional<bool> TakeQueuedManifestCompute(uint64_t module_id);
	void CompleteQueuedManifestCompute(bool counted, bool compiled);
	[[nodiscard]] bool ManifestStartupLoading() const;
	bool LoadStartupComputeNow(const ShaderModule& module);
	void NoteStartupFirstUseLoad();
	std::pair<uint32_t, uint32_t> AddManifestRecords(PipelineManifest& loaded);
	void ReloadSharedManifest();
	void BuildManifestModule(uint32_t index, std::span<const uint32_t> code,
	                         std::span<const uint32_t> back_code, const std::stop_token& stop, bool guest_traversal = false);
	void FinishStartupIfIdle();
	void QueueLateModulePreparation();
	void CreateManifestPipeline(uint32_t index, const std::stop_token& stop);
	void CreateManifestGraphicsPipeline(const GraphicsPipelineKey& key, const std::array<const ShaderModule*, 4>& stages,
	                                    bool from_assets, bool stored, const std::stop_token& stop, bool resumed = false,
	                                    uint32_t manifest_index = UINT32_MAX);
	void CreateManifestComputePipeline(const ShaderModule& module, bool from_assets, const std::stop_token& stop,
	                                   bool resumed = false);
	static ProgramKey ManifestProgramKey(const ManifestModule& record, bool guest_traversal,
	                                    const ShaderComputeInputInfo* compute_input = nullptr);
	void SetComputeLdsStorage(ShaderComputeInputInfo& input) const;
	void SetHostInput(ManifestModule& module) const;
	const ShaderModule* FindCompiledModule(
	    const ProgramKey& key, const ShaderRecompiler::IR::ResourceSpecialization& specialization,
	    uint32_t push_data_cursor, bool generic_graphics = false,
	    std::span<const uint32_t> function_code = {}) const KYTY_REQUIRES(m_program_lock);
	void ManifestProgress(bool force);
	void SaveManifestRecording();
	void RecordManifestModuleForTest(const std::filesystem::path& path, ManifestModule module);
	// Deterministic hooks for the demand-handoff integration test. They drive
	// the same queue/liveness state a real manifest worker uses.
	void   QueueLargeComputeForTest(const ShaderModule& module, bool from_assets = false);
	size_t LargeComputeForTest() const;
	bool   DemandedComputeForTest(uint64_t module_id) const;
	void   RemoveLargeComputeForTest(uint64_t module_id);
	void   SetManifestWorkersForTest(uint32_t workers, uint32_t drivers, bool stopping);
	bool   QueueLateCompute(const ShaderModule& module);
	struct ManifestBacklog {
		uint32_t modules         = 0;
		uint32_t compute_modules = 0;
		uint32_t pipelines       = 0;
		uint32_t running         = 0;
		bool     scanning        = false;
		uint32_t startup_total   = 0;
		uint32_t startup_done    = 0;
		bool     memory_paused   = false;
		uint64_t modules_done    = 0;
		uint64_t modules_total   = 0;
		uint64_t compute_done    = 0;
		uint64_t compute_total   = 0;
		uint64_t failures        = 0;
		uint64_t pipelines_done  = 0;
		uint64_t pipelines_total = 0;
		uint32_t threads         = 0;
		double   module_seconds   = 0.0;
		double   pipeline_seconds = 0.0;
		uint64_t modules_found     = 0;
		uint64_t modules_built     = 0;
		uint64_t pipelines_created = 0;
		uint32_t startup_promoted  = 0;
		bool     background        = false;
		uint32_t startup_deferred  = 0;
		uint32_t startup_first_use = 0;
		uint32_t deferred_waiting  = 0;
		uint32_t deferred_running  = 0;
	};
	[[nodiscard]] ManifestBacklog GetManifestBacklog(bool detailed = false) const;

	struct UseOrder;
	struct UseOrderDeleter {
		void operator()(UseOrder* order) const;
	};
	std::unique_ptr<UseOrder, UseOrderDeleter> m_use_order;
	void OpenUseOrder(const std::filesystem::path& path);
	void NoteUse(Pipeline& pipeline, std::span<const ShaderModule* const> stages);
	static constexpr uint32_t NoRank     = UINT32_MAX;
	static constexpr uint32_t MappedRank = NoRank - 1;
	[[nodiscard]] uint32_t    UseRank(uint64_t program_hash) const;
};

uint32_t RayTracingModuleMode(ShaderBvh bvh, ShaderType stage, bool native, bool emulation, uint32_t oracle);

// Decision made by WriteDriverCache before it allocates a serialization buffer.
// Pure so that the policy can be statically checked without a device.
enum class DriverCacheSaveAction : uint8_t {
	Write,
	SkipOversize,
	SkipTooLarge,
	SkipWouldGrow,
	Rotate,
};

struct DriverCacheSavePolicy {
	uint64_t budget       = 0; // largest payload we are willing to persist
	uint64_t hard_limit   = 0; // Vulkan payload limit (~4 GiB)
	uint64_t rotation_cap = 0; // separate cap for an opt-in rotated file
	bool     allow_growth = false;
	bool     rotate       = false;
};

// A session may grow the driver cache up to the configured budget by default.
// Refusing to grow a warmed cache turns the first checkpoint into a permanent
// cap: a 0.1 MiB stub then blocks a 78 MiB cache forever. The budget and the
// driver payload limit remain the hard safety bounds. KYTY_PIPELINE_CACHE_KEEP_WARMED=1
// restores the old no-clobber behaviour; KYTY_PIPELINE_CACHE_ALLOW_GROWTH=1 is
// still accepted and forces growth.
[[nodiscard]] constexpr DriverCacheSavePolicy DefaultDriverCacheSavePolicy(uint64_t budget, uint64_t hard_limit,
                                                                           uint64_t rotation_cap, bool rotate) {
	return {.budget = budget, .hard_limit = hard_limit, .rotation_cap = rotation_cap, .allow_growth = true,
	        .rotate = rotate};
}

[[nodiscard]] inline constexpr DriverCacheSaveAction ClassifyDriverCacheSave(uint64_t payload_bytes,
                                                                            uint64_t existing_bytes,
                                                                            const DriverCacheSavePolicy& policy) {
	if (payload_bytes == 0 || payload_bytes > policy.hard_limit) {
		return DriverCacheSaveAction::SkipTooLarge;
	}
	if (payload_bytes > policy.budget) {
		return policy.rotate && payload_bytes <= policy.rotation_cap ? DriverCacheSaveAction::Rotate
		                                                            : DriverCacheSaveAction::SkipOversize;
	}
	// A warmed cache is kept unless growth is explicitly allowed. On-disk files
	// rejected at load are reported as existing_bytes == 0 by the writer.
	if (existing_bytes != 0 && payload_bytes > existing_bytes && !policy.allow_growth) {
		return DriverCacheSaveAction::SkipWouldGrow;
	}
	return DriverCacheSaveAction::Write;
}

std::string PipelineCacheTitleId();
std::filesystem::path ShaderStorePath();
std::filesystem::path PipelineCacheDirectory();
std::string PipelineCacheTitleStem(const std::string& title);
// Options that change the SPIR-V the recompiler emits (loop guards) must not
// share a translated store with a run that does not set them. The hash is 0
// when every option is unset, so ordinary runs keep their existing paths.
uint64_t ShaderTranslationOptionsHash(std::string_view guard_pixel_loops, std::string_view debug_loop_iterations,
                                      std::string_view compute_loop_iterations, std::string_view compute_loop_targets);
uint64_t    ShaderTranslationOptionsHash();
std::string ShaderTranslationOptionsSuffix(uint64_t hash);
std::string ShaderTranslationOptionsSuffix();
uint64_t    ShaderStoreBuildStamp();
std::filesystem::path SelectShaderStorePath(const std::filesystem::path& path, std::span<const uint8_t> header,
                                            uint64_t current_stamp);
std::string StoreMismatch(std::span<const uint8_t> bytes, std::span<const uint8_t> header, uint64_t current_stamp);
std::vector<uint8_t> StoreHeader(const GraphicContext& graphics, uint64_t stamp);
ShaderRecompiler::Spirv::Profile SpirvProfile(const GraphicContext& graphics);
[[nodiscard]] bool ValidNativeGraphicsStages(const GraphicsPipelineKey& key,
                                             const std::array<const ShaderModule*, 4>& stages);

#if defined(ANYPS5_KYTY)
// Single producer of the mesh-as-compute derivation (guest Mesh stage on a
// device without native mesh shaders). See D5581_FIX.md.
[[nodiscard]] bool MeshAsCompute(const GraphicContext& graphics, const ShaderModule* stage0);
// Creation-time equivalent of the descriptors.cpp:5581 canary: every stage
// must be covered by pipeline.push_stages, except guest Mesh under
// mesh_record_push (which additionally requires mesh_compute_pipeline when
// require_mesh_compute_pipeline is set). Logs the exact mismatch fields.
[[nodiscard]] bool ValidatePipelinePushStages(const PipelineCache::Pipeline&    pipeline,
                                              std::span<const ShaderModule* const> stages,
                                              vk::PipelineBindPoint             bind_point, std::string_view route,
                                              bool require_mesh_compute_pipeline);
#endif
void CreatePipelineInternal(GraphicContext& graphics, PipelineCache::Pipeline& pipeline,
                            const GraphicsPipelineKey&                 key,
                            const std::array<const ShaderModule*, 4>& stages,
                            vk::PipelineCache                          driver_cache,
                            bool*                                      restored = nullptr,
                            std::chrono::steady_clock::time_point      compile_deadline =
                                std::chrono::steady_clock::time_point::max());
enum class ComputePipelineCacheMode { Full, Lookup, KnownMiss, Probe };
void CreatePipelineInternal(GraphicContext& graphics, PipelineCache::Pipeline& pipeline,
                            const ShaderModule& module, vk::PipelineCache driver_cache,
                            ComputePipelineCacheMode              cache_mode = ComputePipelineCacheMode::Full,
                            std::chrono::steady_clock::time_point compile_deadline =
                                std::chrono::steady_clock::time_point::max());
vk::Result CreateComputePipeline(GraphicContext& graphics, PipelineCache::Pipeline& pipeline,
                                 const ShaderModule& module, vk::PipelineCache driver_cache,
                                 ComputePipelineCacheMode cache_mode,
                                 std::chrono::nanoseconds* driver_time = nullptr);
bool FindComputePipeline(GraphicContext& graphics, PipelineCache::Pipeline& pipeline,
                         const ShaderModule& module, vk::PipelineCache cache, vk::Result* lookup_result = nullptr);
#if defined(ANYPS5_KYTY)
[[nodiscard]] bool ComputePipelineOnDisk(GraphicContext& graphics, const ShaderModule& module);
[[nodiscard]] bool PipelineBinariesUsable(const GraphicContext& graphics);
[[nodiscard]] uint64_t ComputeBinaryDeviceKeyHash(const GraphicContext& graphics);
#endif
bool ConsumeDriverCacheWritten() noexcept;
void NoteDriverCacheWritten(bool written) noexcept;
struct DriverCreations {
	uint32_t running = 0;
	uint32_t slow    = 0;
	double   longest = 0.0;
};
[[nodiscard]] DriverCreations GetDriverCreations(double slow_seconds);
void DescribeDriverPipelineCreation(std::string& report);

enum class StoreRecordKind : uint8_t { Module, GraphicsPipeline, TessellationLayout, TableModule, NativeGraphicsPipeline };

struct DecodedStoreRecord {
	StoreRecordKind                   kind         = StoreRecordKind::Module;
	uint64_t                          checksum     = 0;
	ShaderProgramKey                  key;
	ShaderRecompiler::IR::ResourcePlan plan;
	bool                              plan_loaded  = false;
	ShaderModule                      module;
	std::vector<uint32_t>             spirv;
	std::vector<uint32_t>             plain_spirv;
	uint32_t                          table_cursor = 0;
	GraphicsPipelineKey               pipeline {};
	uint64_t                          layout_key   = 0;
	ShaderTessellationInputInfo       layout;
};

[[nodiscard]] bool ReadStoreHeaderStamp(std::span<const uint8_t> bytes, uint64_t& stamp);
[[nodiscard]] bool FormatStoreHeaderDiff(std::span<const uint8_t> stored_header,
                                         std::span<const uint8_t> expected_header, std::string& diff);
[[nodiscard]] bool EncodeStoreFrame(std::span<const uint8_t> record, std::vector<uint8_t>& framed,
                                    uint64_t* checksum = nullptr);
[[nodiscard]] bool NextStoreFrame(std::span<const uint8_t> bytes, std::span<const uint8_t>& frame,
                                  uint64_t* checksum = nullptr);
[[nodiscard]] bool EncodePipelineRecord(const GraphicsPipelineKey& key, bool native, std::vector<uint8_t>& record);
[[nodiscard]] bool EncodeLayoutRecord(uint64_t key, const ShaderTessellationInputInfo& layout,
                                      std::vector<uint8_t>& record);
[[nodiscard]] bool EncodeStoreModuleMeta(const ShaderProgramKey& key, const ShaderModule& module,
                                         std::span<const uint8_t> plan_bytes, std::vector<uint8_t>& meta);
[[nodiscard]] bool DecodeStoreModuleMeta(std::span<const uint8_t> meta, bool load_plan, ShaderProgramKey& key,
                                         ShaderModule& module, ShaderRecompiler::IR::ResourcePlan& plan,
                                         bool& plan_loaded);
[[nodiscard]] bool EncodeModuleRecord(ShaderType stage, uint64_t hash, uint32_t user_data_count,
                                      const std::vector<uint32_t>&              static_state,
                                      const ShaderRecompiler::IR::ResourcePlan& plan,
                                      const ShaderModule& module, const std::vector<uint32_t>& spirv,
                                      const std::vector<uint32_t>& plain_spirv,
                                      std::vector<uint8_t>&        record);
[[nodiscard]] bool EncodeTableModuleRecord(const ShaderProgramKey& key, uint32_t cursor, const ShaderModule& module,
                                           const std::vector<uint32_t>& spirv,
                                           const std::vector<uint32_t>& plain_spirv,
                                           std::vector<uint8_t>&        record);
void AddGraphicsLayoutBindings(std::vector<vk::DescriptorSetLayoutBinding>& descriptor_bindings,
                               const ShaderRecompiler::IR::CompiledShaderInfo& program,
                               vk::ShaderStageFlagBits stage, bool native_bindings);
[[nodiscard]] bool DecodeStoredSpirv(std::span<const uint8_t> frame, uint64_t checksum, bool plain,
                                     std::vector<uint32_t>& spirv);
[[nodiscard]] bool DecodeStoreRawRecord(std::span<const uint8_t> raw, DecodedStoreRecord& record,
                                        std::vector<uint8_t>* plan_bytes = nullptr, bool load_plan = true);
[[nodiscard]] bool DecodeStoreRecord(std::span<const uint8_t> frame, DecodedStoreRecord& record,
                                     std::vector<uint8_t>* plan_bytes = nullptr);

#if defined(ANYPS5_KYTY)
[[nodiscard]] std::vector<uint8_t> ComputeShaderStoreHeader(const GraphicContext& graphics);
bool LoadStoredComputeModule(std::istream& input, std::span<const uint8_t> expected_header,
                             uint64_t id, ShaderModule& module, std::vector<uint32_t>& spirv,
                             std::string& error);
#endif

}

#endif
