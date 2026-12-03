#include "RenderExecutorTestAccess.h"
#include "TestVulkanDevice.h"
#include "common/emulatorConfig.h"
#include "common/threads.h"
#include "graphics/guest_gpu/command_processor/commandProcessor.h"
#include "graphics/guest_gpu/tile.h"
#include "graphics/host_gpu/guestMappingSpace.h"
#include "graphics/host_gpu/renderer/cache/bufferCache.h"
#include "graphics/host_gpu/renderer/cache/textureCache.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "kernel/memory.h"
#include "prx/libkernel/include/Api.hpp"

#include <spirv-tools/libspirv.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace {

using namespace Libs::Graphics;
namespace IR = ShaderRecompiler::IR;

int         g_failures = 0;
const char* g_name     = "kyty_shim_r8_promoted_views";

void Check(bool condition, const std::string& what) {
	if (condition) return;
	std::fprintf(stderr, "%s: FAILED %s\n", g_name, what.c_str());
	g_failures++;
}

constexpr uint32_t Width       = 256;
constexpr uint32_t Height      = 256;
constexpr uint64_t RegionBytes = 0x10000;
constexpr uint32_t Identity    = 0xfacu;
constexpr uint32_t AlphaFirst  = 7u | (4u << 3u) | (5u << 6u) | (6u << 9u);
constexpr std::array<uint8_t, 4> Pixels {0x31, 0x7f, 0x80, 0xff};

enum class Numeric { Uint, Sint, Float };

IR::DescriptorValue Value(uint64_t address, Prospero::BufferFormat format, uint32_t swizzle) {
	IR::DescriptorValue value {.dword_count = 8u};
	const auto width  = Width - 1u;
	const auto height = Height - 1u;
	value.dwords[0]   = static_cast<uint32_t>(address >> 8u);
	value.dwords[1]   = static_cast<uint32_t>((address >> 40u) & 0xffu) | (static_cast<uint32_t>(format) << 20u) |
	                  ((width & 3u) << 30u);
	value.dwords[2] = ((width >> 2u) & 0xfffu) | (height << 14u);
	value.dwords[3] = swizzle | (static_cast<uint32_t>(Prospero::TileMode::kRenderTarget) << 20u) |
	                  (static_cast<uint32_t>(Prospero::ImageType::kColor2D) << 28u);
	return value;
}

IR::DescriptorValue WithDcc(IR::DescriptorValue value, uint64_t metadata, bool alpha_msb = true) {
	value.dwords[6] = (1u << 21u) | (alpha_msb ? (1u << 22u) : 0u) | static_cast<uint32_t>((metadata >> 8u) << 24u);
	value.dwords[7] = static_cast<uint32_t>(metadata >> 16u);
	return value;
}

IR::ImageResource Sampled(Numeric numeric) {
	IR::ImageResource resource;
	resource.resource_class = IR::ImageResourceClass::Sampled;
	resource.read           = true;
	resource.numeric_class  = numeric == Numeric::Uint   ? Prospero::TextureNumericClass::Uint
	                          : numeric == Numeric::Sint ? Prospero::TextureNumericClass::Sint
	                                                     : Prospero::TextureNumericClass::Float;
	resource.dimension      = ShaderRecompiler::Decoder::ImageDimension::Dim2D;
	return resource;
}

IR::ImageResource Atomic() {
	IR::ImageResource resource;
	resource.resource_class    = IR::ImageResourceClass::Storage;
	resource.numeric_class     = Prospero::TextureNumericClass::Uint;
	resource.dimension         = ShaderRecompiler::Decoder::ImageDimension::Dim2D;
	resource.read              = true;
	resource.written           = true;
	resource.atomic            = true;
	resource.conversion_format = Prospero::BufferFormat::k8UInt;
	return resource;
}

enum class Path { Bound, TypedHeap, HeapTable, PipelineTable };

const char* PathName(Path path) {
	switch (path) {
		case Path::Bound: return "bound descriptor";
		case Path::TypedHeap: return "image heap";
		case Path::HeapTable: return "speculative image heap table";
		case Path::PipelineTable: return "speculative pipeline table";
	}
	return "";
}

struct Fixture {
	GraphicContext&  graphics;
	uint64_t         address;
	uint64_t         bytes;
	uint64_t         next;
	RenderContext    renderer;
	CommandProcessor processor;

	Fixture(GraphicContext& graphics, uint64_t address, uint64_t bytes)
	    : graphics(graphics), address(address), bytes(bytes), next(address), renderer(graphics),
	      processor(renderer, 0) {
		renderer.MapMemory(address, bytes);
		processor.Reset();
		renderer.GetCommandScheduler().Begin(processor.GetCtx(), processor.GetUcfg(), processor.GetShCtx());
	}

	~Fixture() {
		RenderExecutorTestAccess::Reset(renderer.GetRenderExecutor());
		renderer.GetCommandScheduler().Finish();
		renderer.UnmapMemory(address, bytes);
	}

	uint64_t Region() {
		const auto region = next;
		next += RegionBytes;
		Check(next <= address + bytes, "the test regions fit in the guest backing");
		return region;
	}

	TextureBinding Resolve(Path path, const IR::ImageResource& root, IR::DescriptorValue value) {
		auto& executor = renderer.GetRenderExecutor();
		switch (path) {
			case Path::Bound: return executor.ResolveTexture(root, value);
			case Path::TypedHeap: return executor.ResolveTexture(IR::ImageHeapResource(root, IR::ImageHeapKind(root, value)), value);
			case Path::HeapTable: {
				const auto profile = IR::ImageTableHeapProfile(root, false);
				return executor.ResolveTexture(IR::ImageTableHeapResource(profile, value), value, true);
			}
			case Path::PipelineTable: return executor.ResolveTexture(root, value, true);
		}
		return {};
	}
};

void WriteTexels(Fixture& fixture, uint64_t address) {
	ImageInfo info;
	info.data.address    = address;
	info.pixel_format    = vk::Format::eR8Uint;
	info.guest_format    = Prospero::BufferFormat::k8UInt;
	info.extent          = vk::Extent3D {Width, Height, 1};
	info.bytes_per_block = 1;
	info.tile_mode       = Prospero::TileMode::kRenderTarget;
	info.UpdateSize();
	Check(info.data.size == RegionBytes, "the R8 fixture is one 64 KiB tile");
	std::vector<uint8_t> bytes(RegionBytes, 0);
	for (uint32_t x = 0; x < Pixels.size(); ++x) {
		uint32_t offset = 0;
		Check(TileGetBlockOffset(info.tiling.block, x, 0, 0, offset) && offset < bytes.size(),
		      "the R8 fixture texels have a guest offset");
		bytes[offset] = Pixels[x];
	}
	Libs::LibKernel::Memory::WriteBacking(address, bytes.data(), bytes.size());
	(void)fixture.renderer.InvalidateMemory(address, bytes.size());
}

void WriteDcc(Fixture& fixture, uint64_t metadata, uint8_t code) {
	constexpr uint64_t   DccBlockSize = 0x1000u;
	std::vector<uint8_t> codes(DccBlockSize, code);
	Libs::LibKernel::Memory::WriteBacking(metadata, codes.data(), codes.size());
	(void)fixture.renderer.InvalidateMemory(metadata, codes.size());
}

std::optional<std::vector<uint32_t>> Assemble(const std::string& text, std::string& messages) {
	spvtools::SpirvTools tools(SPV_ENV_VULKAN_1_2);
	tools.SetMessageConsumer([&messages](spv_message_level_t, const char*, const spv_position_t&, const char* message) {
		messages += message;
		messages += '\n';
	});
	std::vector<uint32_t> spirv;
	if (!tools.Assemble(text, &spirv) || !tools.Validate(spirv)) return std::nullopt;
	return spirv;
}

std::string KernelText(Numeric numeric) {
	const std::string sampled = numeric == Numeric::Uint ? "%uint" : numeric == Numeric::Sint ? "%int" : "%float";
	const std::string to_word = numeric == Numeric::Uint ? "OpCopyObject" : "OpBitcast";
	std::string text = R"(OpCapability Shader
OpMemoryModel Logical GLSL450
OpEntryPoint GLCompute %main "main" %gid %tex %out
OpExecutionMode %main LocalSize 4 1 1
OpDecorate %gid BuiltIn GlobalInvocationId
OpDecorate %tex DescriptorSet 0
OpDecorate %tex Binding 0
OpDecorate %out DescriptorSet 0
OpDecorate %out Binding 1
OpDecorate %words ArrayStride 4
OpMemberDecorate %block 0 Offset 0
OpDecorate %block Block
%void = OpTypeVoid
%fn = OpTypeFunction %void
%uint = OpTypeInt 32 0
%int = OpTypeInt 32 1
%float = OpTypeFloat 32
%v3uint = OpTypeVector %uint 3
%v2int = OpTypeVector %int 2
%texel = OpTypeVector )" + sampled + R"( 4
%image = OpTypeImage )" + sampled + R"( 2D 0 0 0 1 Unknown
%ptr_image = OpTypePointer UniformConstant %image
%tex = OpVariable %ptr_image UniformConstant
%words = OpTypeRuntimeArray %uint
%block = OpTypeStruct %words
%ptr_block = OpTypePointer StorageBuffer %block
%out = OpVariable %ptr_block StorageBuffer
%ptr_word = OpTypePointer StorageBuffer %uint
%ptr_gid = OpTypePointer Input %v3uint
%gid = OpVariable %ptr_gid Input
%c0 = OpConstant %uint 0
%k1 = OpConstant %uint 1
%k2 = OpConstant %uint 2
%k3 = OpConstant %uint 3
%c4 = OpConstant %uint 4
%i0 = OpConstant %int 0
%main = OpFunction %void None %fn
%entry = OpLabel
%id = OpLoad %v3uint %gid
%x = OpCompositeExtract %uint %id 0
%xi = OpBitcast %int %x
%coord = OpCompositeConstruct %v2int %xi %i0
%img = OpLoad %image %tex
%value = OpImageFetch %texel %img %coord Lod %i0
%base = OpIMul %uint %x %c4
)";
	for (uint32_t component = 0; component < 4; ++component) {
		const auto c     = std::to_string(component);
		const auto index = component == 0 ? std::string("%base") : "%n" + c;
		text += "%e" + c + " = OpCompositeExtract " + sampled + " %value " + c + "\n";
		text += "%w" + c + " = " + to_word + " %uint %e" + c + "\n";
		if (component != 0) text += "%n" + c + " = OpIAdd %uint %base %k" + c + "\n";
		text += "%p" + c + " = OpAccessChain %ptr_word %out %c0 " + index + "\n";
		text += "OpStore %p" + c + " %w" + c + "\n";
	}
	text += "OpReturn\nOpFunctionEnd\n";
	return text;
}

struct Kernel {
	GraphicContext&         graphics;
	vk::DescriptorSetLayout set_layout;
	vk::DescriptorPool      pool;
	vk::DescriptorSet       set;
	vk::PipelineLayout      layout;
	std::array<vk::Pipeline, 3> pipelines {};
	std::unique_ptr<Buffer> out;
	std::unique_ptr<Buffer> host;

	static constexpr uint64_t Bytes = 4 * 4 * sizeof(uint32_t);

	Kernel(GraphicContext& graphics, CommandScheduler& scheduler): graphics(graphics) {
		const auto&                                 device = graphics.device;
		const std::array<vk::DescriptorSetLayoutBinding, 2> bindings {
		    vk::DescriptorSetLayoutBinding {0, vk::DescriptorType::eSampledImage, 1, vk::ShaderStageFlagBits::eCompute},
		    vk::DescriptorSetLayoutBinding {1, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute}};
		set_layout = device.createDescriptorSetLayout({.bindingCount = 2, .pBindings = bindings.data()}).value;
		layout     = device.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &set_layout}).value;
		const std::array<vk::DescriptorPoolSize, 2> sizes {vk::DescriptorPoolSize {vk::DescriptorType::eSampledImage, 1},
		                                                   vk::DescriptorPoolSize {vk::DescriptorType::eStorageBuffer, 1}};
		pool = device.createDescriptorPool({.maxSets = 1, .poolSizeCount = 2, .pPoolSizes = sizes.data()}).value;
		set  = device.allocateDescriptorSets({.descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &set_layout})
		          .value.front();
		out  = std::make_unique<Buffer>(graphics, scheduler, MemoryUsage::DeviceLocal, 0,
		                                vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferSrc, Bytes);
		host = std::make_unique<Buffer>(graphics, scheduler, MemoryUsage::Download, 0, vk::BufferUsageFlagBits::eTransferDst,
		                                Bytes);
		const vk::DescriptorBufferInfo out_info {out->Handle(), 0, Bytes};
		const vk::WriteDescriptorSet   write {.dstSet          = set,
		                                      .dstBinding      = 1,
		                                      .descriptorCount = 1,
		                                      .descriptorType  = vk::DescriptorType::eStorageBuffer,
		                                      .pBufferInfo     = &out_info};
		device.updateDescriptorSets(write, {});
		for (const auto numeric: {Numeric::Uint, Numeric::Sint, Numeric::Float}) {
			std::string messages;
			const auto  spirv = Assemble(KernelText(numeric), messages);
			Check(spirv.has_value(), "the texel fetch kernel assembles and validates: " + messages);
			if (!spirv) continue;
			const auto module =
			    device.createShaderModule({.codeSize = spirv->size() * sizeof(uint32_t), .pCode = spirv->data()});
			if (module.result != vk::Result::eSuccess) continue;
			const vk::ComputePipelineCreateInfo info {
			    .stage  = {.stage = vk::ShaderStageFlagBits::eCompute, .module = module.value, .pName = "main"},
			    .layout = layout};
			auto pipeline = device.createComputePipelines(nullptr, info);
			device.destroyShaderModule(module.value);
			if (pipeline.result == vk::Result::eSuccess) pipelines[static_cast<size_t>(numeric)] = pipeline.value.front();
		}
	}

	~Kernel() {
		const auto& device = graphics.device;
		for (const auto pipeline: pipelines) {
			if (pipeline) device.destroyPipeline(pipeline);
		}
		device.destroyPipelineLayout(layout);
		device.destroyDescriptorPool(pool);
		device.destroyDescriptorSetLayout(set_layout);
	}

	std::optional<std::array<uint32_t, 16>> Fetch(Fixture& fixture, Numeric numeric, ImageId id, vk::ImageView view) {
		const auto pipeline = pipelines[static_cast<size_t>(numeric)];
		if (!pipeline || !view) return std::nullopt;
		auto& scheduler = fixture.renderer.GetCommandScheduler();
		auto& image     = fixture.renderer.GetTextureCache().GetImage(id);
		const vk::DescriptorImageInfo image_info {nullptr, view, vk::ImageLayout::eGeneral};
		const vk::WriteDescriptorSet  write {.dstSet          = set,
		                                     .dstBinding      = 0,
		                                     .descriptorCount = 1,
		                                     .descriptorType  = vk::DescriptorType::eSampledImage,
		                                     .pImageInfo      = &image_info};
		graphics.device.updateDescriptorSets(write, {});
		auto& command = scheduler.Current();
		command.EndRendering();
		image.Transit(vk::ImageLayout::eGeneral, vk::AccessFlagBits2::eShaderSampledRead, {}, command.Handle());
		const auto pipeline_layout = layout;
		const auto descriptor_set  = set;
		const auto target          = out->Handle();
		const auto readback        = host->Handle();
		command.Handle().Custom([=](vk::CommandBuffer native) {
			native.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
			native.bindDescriptorSets(vk::PipelineBindPoint::eCompute, pipeline_layout, 0, descriptor_set, {});
			native.dispatch(1, 1, 1);
			const vk::MemoryBarrier barrier {.srcAccessMask = vk::AccessFlagBits::eShaderWrite,
			                                 .dstAccessMask = vk::AccessFlagBits::eTransferRead};
			native.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader, vk::PipelineStageFlagBits::eTransfer, {},
			                       barrier, {}, {});
			native.copyBuffer(target, readback, vk::BufferCopy {0, 0, Bytes});
		});
		const auto tick = scheduler.CurrentTick();
		scheduler.Finish();
		scheduler.Wait(tick);
		host->Invalidate(0, Bytes);
		std::array<uint32_t, 16> words {};
		std::memcpy(words.data(), host->Mapped().data(), Bytes);
		return words;
	}
};

uint32_t FloatBits(float value) {
	uint32_t bits = 0;
	std::memcpy(&bits, &value, sizeof(bits));
	return bits;
}

struct Format {
	const char*            name;
	Prospero::BufferFormat format;
	Numeric                numeric;
	uint32_t               swizzle;
};

std::array<uint32_t, 4> Expected(const Format& format, uint8_t pixel) {
	std::array<uint32_t, 4> r8 {};
	switch (format.format) {
		case Prospero::BufferFormat::k8UNorm:
			r8 = {FloatBits(static_cast<float>(pixel) / 255.0f), FloatBits(0.0f), FloatBits(0.0f), FloatBits(1.0f)};
			break;
		case Prospero::BufferFormat::k8SNorm:
			r8 = {FloatBits(std::max(static_cast<float>(static_cast<int8_t>(pixel)) / 127.0f, -1.0f)), FloatBits(0.0f),
			      FloatBits(0.0f), FloatBits(1.0f)};
			break;
		case Prospero::BufferFormat::k8SInt:
			r8 = {static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(pixel))), 0u, 0u, 1u};
			break;
		default: r8 = {pixel, 0u, 0u, 1u}; break;
	}
	if (format.swizzle == Identity) return r8;
	const auto one = format.numeric == Numeric::Float ? FloatBits(1.0f) : 1u;
	return {one, r8[0], 0u, 0u};
}

bool SameTexel(const Format& format, uint32_t got, uint32_t expected) {
	if (format.numeric != Numeric::Float) return got == expected;
	float a = 0.0f;
	float b = 0.0f;
	std::memcpy(&a, &got, sizeof(a));
	std::memcpy(&b, &expected, sizeof(b));
	return std::fabs(a - b) <= 1e-6f;
}

void CheckView(Fixture& fixture, Kernel& kernel, const Format& format, Path path, bool held, ImageId promoted,
               const TextureBinding& binding, std::optional<uint8_t> uniform_pixel = std::nullopt) {
	const std::string where = std::string(format.name) + " through the " + PathName(path) +
	                          (held ? ", with the atomic image bound by the same command" : ", after the command");
	Check(static_cast<bool>(binding.image_id), where + ": the view is not a null image");
	if (!binding.image_id) return;
	auto& textures = fixture.renderer.GetTextureCache();
	Check(binding.image_id == promoted, where + ": the 32-bit image of the 8-bit atomics serves the view");
	Check(IsPromotedR8(textures.GetImage(binding.image_id).info), where + ": the image stays in 32-bit texels");
	const auto view   = textures.FindTexture(binding.image_id, binding.desc);
	const auto texels = kernel.Fetch(fixture, format.numeric, binding.image_id, view);
	Check(texels.has_value(), where + ": the texels are read through the view");
	if (!texels) return;
	for (uint32_t x = 0; x < Pixels.size(); ++x) {
		const auto expected = Expected(format, uniform_pixel ? *uniform_pixel : Pixels[x]);
		for (uint32_t c = 0; c < 4; ++c) {
			const auto got = (*texels)[x * 4 + c];
			if (!SameTexel(format, got, expected[c])) {
				char text[160];
				std::snprintf(text, sizeof(text), ": texel %u component %u reads 0x%08x, expected 0x%08x", x, c, got,
				              expected[c]);
				Check(false, where + text);
			}
		}
	}
}

void Run(Fixture& fixture, Kernel& kernel, const Format& format, bool with_dcc) {
	auto&      executor = fixture.renderer.GetRenderExecutor();
	auto&      textures = fixture.renderer.GetTextureCache();
	const auto root     = Sampled(format.numeric);
	for (const auto path: {Path::Bound, Path::TypedHeap, Path::HeapTable, Path::PipelineTable}) {
		if (path == Path::HeapTable && format.numeric != Numeric::Float) continue;
		const auto address = fixture.Region();
		WriteTexels(fixture, address);
		auto atomic_value = Value(address, Prospero::BufferFormat::k8UInt, Identity);
		auto view_value   = Value(address, format.format, format.swizzle);
		if (with_dcc) {
			const auto metadata = fixture.Region();
			WriteDcc(fixture, metadata, 0xffu);
			atomic_value = WithDcc(atomic_value, metadata);
			view_value   = WithDcc(view_value, metadata);
		}
		ImageId    promoted;
		for (const bool held: {true, false}) {
			const auto storage = executor.ResolveTexture(Atomic(), atomic_value);
			Check(storage.image_id && IsPromotedR8(textures.GetImage(storage.image_id).info),
			      std::string(format.name) + ": the 8-bit atomic image is held in 32-bit texels");
			if (!storage.image_id) return;
			Check(!promoted || storage.image_id == promoted,
			      std::string(format.name) + " through the " + PathName(path) +
			          ": the 8-bit atomic image is not recreated after its 8-bit view");
			promoted = storage.image_id;
			(void)textures.FindTexture(storage.image_id, storage.desc);
			if (held) RenderExecutorTestAccess::BindImage(executor, storage.image_id, true);
			const auto binding = fixture.Resolve(path, root, view_value);
			CheckView(fixture, kernel, format, path, held, promoted, binding);
			RenderExecutorTestAccess::Reset(executor);
		}
	}
}

void RunDccClearAndMismatch(Fixture& fixture, Kernel& kernel) {
	auto& executor = fixture.renderer.GetRenderExecutor();
	auto& textures = fixture.renderer.GetTextureCache();

	struct ClearCase {
		Format  format;
		uint8_t dcc_code;
		uint8_t expected_byte;
	};
	const std::array clear_cases {
	    ClearCase {Format {"R8Uint DCC clear 0x00", Prospero::BufferFormat::k8UInt, Numeric::Uint, Identity}, 0x00u,
	               0x00u},
	    ClearCase {Format {"R8Unorm DCC clear 0xc0", Prospero::BufferFormat::k8UNorm, Numeric::Float, Identity}, 0xc0u,
	               0xffu},
	};
	for (const auto& clear_case: clear_cases) {
		const auto address  = fixture.Region();
		const auto metadata = fixture.Region();
		WriteTexels(fixture, address);
		WriteDcc(fixture, metadata, 0xffu);
		const auto atomic_value = WithDcc(Value(address, Prospero::BufferFormat::k8UInt, Identity), metadata);
		const auto view_value   = WithDcc(Value(address, clear_case.format.format, clear_case.format.swizzle), metadata);
		const auto storage      = executor.ResolveTexture(Atomic(), atomic_value);
		Check(storage.image_id && IsPromotedR8(textures.GetImage(storage.image_id).info),
		      std::string(clear_case.format.name) + ": the 8-bit atomic image is held in 32-bit texels");
		if (!storage.image_id) continue;
		(void)textures.FindTexture(storage.image_id, storage.desc);
		WriteDcc(fixture, metadata, clear_case.dcc_code);
		RenderExecutorTestAccess::BindImage(executor, storage.image_id, true);
		const auto binding = fixture.Resolve(Path::Bound, Sampled(clear_case.format.numeric), view_value);
		CheckView(fixture, kernel, clear_case.format, Path::Bound, true, storage.image_id, binding,
		          clear_case.expected_byte);
		if (binding.image_id) {
			ImageViewInfo raw_info {.format = vk::Format::eR32Uint, .type = vk::ImageViewType::e2D};
			const auto    raw_view = textures.GetImage(binding.image_id).FindView(raw_info);
			const auto    raw      = kernel.Fetch(fixture, Numeric::Uint, binding.image_id, raw_view);
			Check(raw.has_value(), std::string(clear_case.format.name) + ": raw R32Uint view fetch succeeds");
			if (raw) {
				Check((*raw)[0] == static_cast<uint32_t>(clear_case.expected_byte),
				      std::string(clear_case.format.name) + ": R32Uint upper 24 bits stay zero after clear");
			}
		}
		RenderExecutorTestAccess::Reset(executor);
	}

	{
		const auto address  = fixture.Region();
		const auto metadata = fixture.Region();
		WriteTexels(fixture, address);
		WriteDcc(fixture, metadata, 0xffu);
		const Format unorm {"R8Unorm candidate DCC 0x40", Prospero::BufferFormat::k8UNorm, Numeric::Float, Identity};
		const auto   atomic_value = WithDcc(Value(address, Prospero::BufferFormat::k8UInt, Identity), metadata);
		const auto   view_value   = WithDcc(Value(address, unorm.format, unorm.swizzle), metadata);
		const auto   storage      = executor.ResolveTexture(Atomic(), atomic_value);
		Check(storage.image_id && IsPromotedR8(textures.GetImage(storage.image_id).info),
		      "candidate DCC 0x40: the 8-bit atomic image is held in 32-bit texels");
		if (storage.image_id) {
			(void)textures.FindTexture(storage.image_id, storage.desc);
			WriteDcc(fixture, metadata, 0x40u);
			RenderExecutorTestAccess::BindImage(executor, storage.image_id, true);
			const auto binding = fixture.Resolve(Path::PipelineTable, Sampled(Numeric::Float), view_value);
			Check(binding.desc.view_info.format == vk::Format::eR8G8B8A8Unorm,
			      "candidate DCC 0x40: rewritten binding view_info uses R8G8B8A8Unorm");
			CheckView(fixture, kernel, unorm, Path::PipelineTable, true, storage.image_id, binding, 0xffu);
			auto       reval_desc  = binding.desc;
			const auto revalidated = textures.FindImage(reval_desc);
			Check(revalidated == storage.image_id,
			      "candidate DCC 0x40: table revalidation FindImage reuses the promoted 32-bit image");
			ImageViewInfo raw_info {.format = vk::Format::eR32Uint, .type = vk::ImageViewType::e2D};
			const auto    raw_view = textures.GetImage(storage.image_id).FindView(raw_info);
			const auto    raw      = kernel.Fetch(fixture, Numeric::Uint, storage.image_id, raw_view);
			Check(raw.has_value() && (*raw)[0] == 0x000000ffu,
			      "candidate DCC 0x40: R32Uint texels stay 0x000000ff after rewritten-desc revalidation");
			RenderExecutorTestAccess::Reset(executor);
		}
	}

	const auto address = fixture.Region();
	const auto meta_a  = fixture.Region();
	const auto meta_b  = fixture.Region();
	WriteTexels(fixture, address);
	WriteDcc(fixture, meta_a, 0xffu);
	WriteDcc(fixture, meta_b, 0xffu);
	const auto atomic_value = WithDcc(Value(address, Prospero::BufferFormat::k8UInt, Identity), meta_a);
	const auto storage      = executor.ResolveTexture(Atomic(), atomic_value);
	Check(storage.image_id && IsPromotedR8(textures.GetImage(storage.image_id).info),
	      "mismatched DCC: the 8-bit atomic image is held in 32-bit texels");
	if (storage.image_id) {
		(void)textures.FindTexture(storage.image_id, storage.desc);
		for (const auto& mismatch:
		     {std::pair {"no DCC", Value(address, Prospero::BufferFormat::k8UInt, Identity)},
		      std::pair {"different DCC range",
		                 WithDcc(Value(address, Prospero::BufferFormat::k8UInt, Identity), meta_b)},
		      std::pair {"different DCC alpha bit",
		                 WithDcc(Value(address, Prospero::BufferFormat::k8UInt, Identity), meta_a, false)}}) {
			RenderExecutorTestAccess::BindImage(executor, storage.image_id, true);
			const auto binding = fixture.Resolve(Path::Bound, Sampled(Numeric::Uint), mismatch.second);
			Check(!binding.image_id,
			      std::string("mismatched DCC (") + mismatch.first + "): held view stays rejected as null image");
			RenderExecutorTestAccess::Reset(executor);
		}
	}
}

int Replay() {
	Common::InitializeThreads();
	Config::Initialize();
	Config::Load(Config::ConfigOptions {});
	KytyShimTests::TestVulkanDevice gpu;
	if (const auto* unavailable = gpu.Initialize(true, true)) {
		const bool required = std::getenv("ANYPS5_REQUIRE_VULKAN") != nullptr;
		std::fprintf(stderr, "%s: %s, no usable Vulkan device (%s)\n", g_name, required ? "FAILED" : "skipped",
		             unavailable);
		return required ? 1 : 77;
	}
	if (gpu.graphics.mirror_size == 0) {
		gpu.graphics.mirror_size = 32 * GuestMirror::WindowSize;
	}
	if (!gpu.graphics.CreateAllocator()) {
		std::fprintf(stderr, "%s: FAILED could not create the Vulkan allocator\n", g_name);
		return 1;
	}
	void*              guest = nullptr;
	constexpr uint64_t bytes = 0x2000000u;
	if (sceKernelMapFlexibleMemory(&guest, bytes, 3, 0) != 0 || guest == nullptr) {
		std::fprintf(stderr, "%s: FAILED could not map the guest backing\n", g_name);
		return 1;
	}
	const auto mapped = reinterpret_cast<uint64_t>(guest);
	if (ClassifyGuestMapping(mapped, bytes) == GuestMappingSpace::CpuOnly) {
		(void)sceKernelMunmap(mapped, bytes);
		std::fprintf(stderr, "%s: guest allocation at %p lies outside the GPU address ranges\n", g_name, guest);
		return 77;
	}
	const auto base = (mapped + RegionBytes - 1u) & ~(RegionBytes - 1u);
	const std::array formats {
	    Format {"R8Uint", Prospero::BufferFormat::k8UInt, Numeric::Uint, Identity},
	    Format {"R8Uint read alpha first", Prospero::BufferFormat::k8UInt, Numeric::Uint, AlphaFirst},
	    Format {"R8Sint", Prospero::BufferFormat::k8SInt, Numeric::Sint, Identity},
	    Format {"R8Unorm", Prospero::BufferFormat::k8UNorm, Numeric::Float, Identity},
	    Format {"R8Unorm read alpha first", Prospero::BufferFormat::k8UNorm, Numeric::Float, AlphaFirst},
	    Format {"R8Snorm", Prospero::BufferFormat::k8SNorm, Numeric::Float, Identity},
	};
	{
		Fixture fixture(gpu.graphics, base, bytes - (base - mapped));
		Kernel  kernel(gpu.graphics, fixture.renderer.GetCommandScheduler());
		for (const auto& format: formats) Run(fixture, kernel, format, false);
		for (const auto& format: formats) Run(fixture, kernel, format, true);
		RunDccClearAndMismatch(fixture, kernel);
	}
	Check(sceKernelMunmap(mapped, bytes) == 0, "unmap the guest backing");
	if (g_failures != 0) {
		std::fprintf(stderr, "%s: %d failure(s)\n", g_name, g_failures);
		return 1;
	}
	std::printf("%s: ok\n", g_name);
	return 0;
}

}

extern "C" int RunKytyR8PromotedViewsTest() {
	return Replay();
}
