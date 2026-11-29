#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"
#include "graphics/shader/recompiler/ir/ShaderIR.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <span>
#include <vector>

namespace {

using namespace Libs::Graphics;
namespace IR = Libs::Graphics::ShaderRecompiler::IR;
using Kind   = IR::DescriptorBindingKind;

constexpr uint32_t TableCapacity  = 65536;
constexpr uint32_t DenseCandidates = 4141;
constexpr uint64_t RefusedImages  = 331821;

void Require(bool condition, const char* message) {
	if (!condition) {
		std::printf("kyty_shim_sampled_descriptor_budget: FAILED: %s\n", message);
		std::exit(1);
	}
}

IR::ImageResource TableView(Prospero::TextureNumericClass numeric, ShaderRecompiler::Decoder::ImageDimension dimension, bool skip_degamma) {
	IR::ImageResource image;
	image.resource_class = IR::ImageResourceClass::Sampled;
	image.numeric_class  = numeric;
	image.dimension      = dimension;
	image.skip_degamma   = skip_degamma;
	image.table          = 0;
	image.table_capacity = TableCapacity;
	return image;
}

void Bind(ShaderModule& module, Kind kind, uint32_t count) {
	module.info.bindings.descriptor_counts[static_cast<size_t>(kind)] += count;
	module.info.bindings.descriptor_mask |= uint64_t {1} << static_cast<uint32_t>(kind);
}

ShaderModule TraversalProgram() {
	using Numeric = Prospero::TextureNumericClass;
	using Dim     = ShaderRecompiler::Decoder::ImageDimension;
	ShaderModule module;
	module.info.stage       = ShaderType::Compute;
	module.info.shader_hash = 0x5102du;
	const std::vector<IR::ImageResource> images {
	    TableView(Numeric::Float, Dim::Dim2D, false), TableView(Numeric::Float, Dim::Dim2D, true),
	    TableView(Numeric::Float, Dim::Dim2DArray, false), TableView(Numeric::Float, Dim::Dim3D, false),
	    TableView(Numeric::Uint, Dim::Dim2D, false)};
	std::array<uint32_t, static_cast<size_t>(Kind::Count)> counts {};
	(void)IR::AllocateImageTableDescriptors(images, counts);
	for (size_t kind = 0; kind < counts.size(); kind++) {
		if (counts[kind] != 0) Bind(module, static_cast<Kind>(kind), counts[kind]);
	}
	Bind(module, *IR::DescriptorBindingForImage(images[0]), DenseCandidates);
	Bind(module, Kind::Buffers, 24);
	Bind(module, Kind::Samplers, 16);
	return module;
}

SampledDescriptorLimits DeviceLimits() {
	SampledDescriptorLimits limits;
	limits.plain.maxPerStageDescriptorSamplers      = 1048576;
	limits.plain.maxDescriptorSetSamplers           = 1048576;
	limits.plain.maxPerStageDescriptorSampledImages = 1048576;
	limits.plain.maxDescriptorSetSampledImages      = 1048576;
	limits.plain.maxPerStageResources               = 4294967295u;
	limits.heap_images                              = IR::ImageHeapCapacity;
	limits.heap_set_images                          = 1048576;
	limits.heap_stage_images                        = 1048576;
	limits.heap_stage_resources                     = 4294967295u;
	return limits;
}

uint64_t SampledImages(const ShaderModule& module) {
	uint64_t images = 0;
	for (uint32_t kind = 0; kind < static_cast<uint32_t>(Kind::Count); kind++) {
		if (IR::ImageBindingResourceClass(static_cast<Kind>(kind)) == IR::ImageResourceClass::Sampled)
			images += module.info.bindings.descriptor_counts[kind];
	}
	return images;
}

}

int main() {
	const auto program = TraversalProgram();
	Require(SampledImages(program) == RefusedImages, "the traversal program does not have the refused image count");
	const std::array<const ShaderModule*, 1> compute {&program};

	const auto device = DeviceLimits();
	Require(!SampledDescriptorsOverrun(compute, device).has_value(),
	        "five 65536-slot table views and a dense root were refused within the device limits");

	auto set_limit                                = device;
	set_limit.plain.maxDescriptorSetSampledImages = 262144;
	const auto set_overrun                        = SampledDescriptorsOverrun(compute, set_limit);
	Require(set_overrun && !set_overrun->samplers && set_overrun->total == RefusedImages &&
	            set_overrun->shader_hash == program.info.shader_hash,
	        "a device set limit below the program was not reported");

	auto stage_limit                                     = device;
	stage_limit.plain.maxPerStageDescriptorSampledImages = static_cast<uint32_t>(RefusedImages - 1u);
	Require(SampledDescriptorsOverrun(compute, stage_limit).has_value(), "a device stage limit below the program was not reported");

	auto heap_program                         = program;
	heap_program.info.info.uses_image_heap    = true;
	const std::array<const ShaderModule*, 1> heap_compute {&heap_program};
	Require(!SampledDescriptorsOverrun(heap_compute, device).has_value(),
	        "the program next to the image heap was refused within the update-after-bind limits");
	auto heap_limit            = device;
	heap_limit.heap_set_images = RefusedImages + IR::ImageHeapCapacity - 1u;
	const auto heap_overrun    = SampledDescriptorsOverrun(heap_compute, heap_limit);
	Require(heap_overrun && heap_overrun->total == RefusedImages + IR::ImageHeapCapacity,
	        "the image heap was not counted next to the program");
	Require(!SampledDescriptorsOverrun(compute, heap_limit).has_value(),
	        "the image heap was counted for a program that does not use it");

	ShaderModule vertex;
	vertex.info.stage       = ShaderType::Vertex;
	vertex.info.shader_hash = 0x1u;
	Bind(vertex, Kind::Buffers, 4);
	Bind(vertex, Kind::Samplers, 8);
	Bind(vertex, *IR::DescriptorBindingForImage(TableView(Prospero::TextureNumericClass::Float, ShaderRecompiler::Decoder::ImageDimension::Dim2D, false)),
	     200000);
	const std::array<const ShaderModule*, 4> graphics {&vertex, &program, nullptr, nullptr};
	auto pair_limit                                     = device;
	pair_limit.plain.maxDescriptorSetSampledImages      = 524288;
	const auto pair_overrun                             = SampledDescriptorsOverrun(graphics, pair_limit);
	Require(pair_overrun && pair_overrun->total == RefusedImages + 200000u,
	        "the sampled images of two stages were not summed for the set");

	auto sampler_limit                           = device;
	sampler_limit.plain.maxDescriptorSetSamplers = 20;
	const auto sampler_overrun                   = SampledDescriptorsOverrun(graphics, sampler_limit);
	Require(sampler_overrun && sampler_overrun->samplers && sampler_overrun->total == 24u,
	        "a sampler overrun was not reported as one");

	constexpr uint64_t RuntimeTables = 262144;
	ShaderModule runtime;
	runtime.info.stage       = ShaderType::Compute;
	runtime.info.shader_hash = 0x7ab1eu;
	Bind(runtime, Kind::Buffers, 4);
	Bind(runtime, Kind::Samplers, 2);
	Bind(runtime, *IR::DescriptorBindingForImage(TableView(Prospero::TextureNumericClass::Float, ShaderRecompiler::Decoder::ImageDimension::Dim2D, false)),
	     4142);
	runtime.info.bindings.runtime_table_count = 1;
	const std::array<const ShaderModule*, 1> runtime_compute {&runtime};
	Require(SampledDescriptorsOverrun(runtime_compute, device).has_value(),
	        "a program that reads run-time image tables fits a device without them");
	auto tables                 = device;
	tables.runtime_table_images = RuntimeTables;
	Require(!SampledDescriptorsOverrun(runtime_compute, tables).has_value(),
	        "a program with run-time image tables was refused within the device limits");
	Require(!SampledDescriptorsOverrun(compute, tables).has_value() && !SampledDescriptorsOverrun(compute, device).has_value(),
	        "the run-time table set was counted for a program that does not read it");
	auto table_set                                = tables;
	table_set.plain.maxDescriptorSetSampledImages = static_cast<uint32_t>(4142u + RuntimeTables - 1u);
	const auto table_set_overrun                  = SampledDescriptorsOverrun(runtime_compute, table_set);
	Require(table_set_overrun && table_set_overrun->total == 4142u + RuntimeTables,
	        "the run-time table set was not counted in the set total");
	auto table_stage                                     = tables;
	table_stage.plain.maxPerStageDescriptorSampledImages = static_cast<uint32_t>(4142u + RuntimeTables - 1u);
	Require(SampledDescriptorsOverrun(runtime_compute, table_stage).has_value(),
	        "the run-time table set was not counted in the stage");
	auto table_resources                       = tables;
	table_resources.plain.maxPerStageResources = static_cast<uint32_t>(4142u + 4u + RuntimeTables - 1u);
	Require(SampledDescriptorsOverrun(runtime_compute, table_resources).has_value(),
	        "the run-time table set was not counted in the stage resources");
	auto runtime_heap                      = runtime;
	runtime_heap.info.info.uses_image_heap = true;
	const std::array<const ShaderModule*, 1> runtime_heap_compute {&runtime_heap};
	auto table_heap            = tables;
	table_heap.heap_set_images = 4142u + RuntimeTables + IR::ImageHeapCapacity - 1u;
	const auto table_heap_overrun = SampledDescriptorsOverrun(runtime_heap_compute, table_heap);
	Require(table_heap_overrun && table_heap_overrun->total == 4142u + RuntimeTables + IR::ImageHeapCapacity,
	        "the run-time table set was not counted next to the image heap");
	Require(!SampledDescriptorsOverrun(runtime_compute, table_heap).has_value(),
	        "the image heap was counted for a run-time table program that does not use it");
	auto table_heap_stage              = tables;
	table_heap_stage.heap_stage_images = 4142u + RuntimeTables + IR::ImageHeapCapacity - 1u;
	Require(SampledDescriptorsOverrun(runtime_heap_compute, table_heap_stage).has_value() &&
	            !SampledDescriptorsOverrun(runtime_compute, table_heap_stage).has_value(),
	        "the run-time table set was not counted in the stage next to the image heap");
	auto table_heap_resources                 = tables;
	table_heap_resources.heap_stage_resources = 4142u + 4u + RuntimeTables + IR::ImageHeapCapacity - 1u;
	Require(SampledDescriptorsOverrun(runtime_heap_compute, table_heap_resources).has_value() &&
	            !SampledDescriptorsOverrun(runtime_compute, table_heap_resources).has_value(),
	        "the run-time table set was not counted in the stage resources next to the image heap");

	std::printf("kyty_shim_sampled_descriptor_budget: ok\n");
	return 0;
}
