#include "graphics/host_gpu/renderer/pipeline/storedSpirv.h"

#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineStoreTypes.h"

#include "common/logging/log.h"

#include <fmt/format.h>

namespace Libs::Graphics {

namespace {

constexpr uint32_t SpirvMagic        = 0x07230203u;
constexpr uint32_t SpirvHeaderWords  = 5;
constexpr uint32_t OpEntryPoint      = 15;
constexpr uint32_t OpDecorate        = 71;
constexpr uint32_t DecorationSet     = 34;
constexpr uint32_t ExecutionFragment = 4;

template <typename Visit>
bool ForEachInstruction(std::span<const uint32_t> code, Visit&& visit) {
	if (code.size() < SpirvHeaderWords || code[0] != SpirvMagic) return false;
	for (size_t at = SpirvHeaderWords; at < code.size();) {
		const uint32_t count = code[at] >> 16u;
		if (count == 0 || at + count > code.size()) return false;
		visit(at, code[at] & 0xffffu, count);
		at += count;
	}
	return true;
}

}

std::vector<uint32_t> FragmentStageSpirv(std::span<const uint32_t> code) {
	bool fragment = false;
	if (!ForEachInstruction(code, [&](size_t at, uint32_t opcode, uint32_t count) {
		    fragment |= opcode == OpEntryPoint && count > 1 && code[at + 1] == ExecutionFragment;
	    }) ||
	    !fragment) {
		return {};
	}
	std::vector<uint32_t> moved(code.begin(), code.end());
	(void)ForEachInstruction(code, [&](size_t at, uint32_t opcode, uint32_t count) {
		if (opcode == OpDecorate && count == 4 && code[at + 2] == DecorationSet &&
		    code[at + 3] == PreRasterizationDescriptorSet) {
			moved[at + 3] = FragmentDescriptorSet;
		}
	});
	return moved;
}

bool SplitDescriptorSets(const GraphicContext& graphics) {
	return graphics.pipeline_library_enabled;
}

vk::ShaderModule CompileStageSPV(std::span<const uint32_t> code, vk::Device device, bool split) {
	if (!split) return CompileSPV(code, device);
	const auto fragment = FragmentStageSpirv(code);
	return CompileSPV(fragment.empty() ? code : std::span<const uint32_t>(fragment), device);
}

std::shared_ptr<const StoreFile> StoreFile::Open(const std::filesystem::path& path) {
	auto file = std::make_shared<StoreFile>();
	if (!file->m_file.Open(path, Common::File::Mode::Read) || file->m_file.IsInvalid()) return nullptr;
	return file;
}

bool StoreFile::Read(uint64_t offset, std::span<uint8_t> bytes) const {
	std::scoped_lock lock(m_mutex);
	uint32_t read = 0;
	if (bytes.size() > UINT32_MAX || !m_file.Seek(offset)) return false;
	m_file.Read(bytes.data(), static_cast<uint32_t>(bytes.size()), &read);
	return read == bytes.size();
}

vk::ShaderModule StoredSpirv::Acquire(vk::Device device) {
	std::scoped_lock lock(m_mutex);
	if (m_users != 0) {
		m_users++;
		return m_module;
	}
	std::vector<uint8_t>  frame(m_size);
	std::vector<uint32_t> spirv;
	if (m_file == nullptr || m_decode == nullptr || !m_file->Read(m_offset, frame) ||
	    !m_decode(frame, m_checksum, m_plain, spirv)) {
		Log::WriteToConsoleAndLog(fmt::format(
		    "Shader cache: the stored module at offset {} could not be read again from the shader store\n", m_offset));
		return nullptr;
	}
	m_module = CompileStageSPV(spirv, device, m_split);
	if (m_module) m_users = 1;
	return m_module;
}

void StoredSpirv::Release(vk::Device device) {
	std::scoped_lock lock(m_mutex);
	if (m_users == 0 || --m_users != 0) return;
	device.destroyShaderModule(m_module, nullptr);
	m_module = nullptr;
}

uint32_t StoredSpirv::Users() const {
	std::scoped_lock lock(m_mutex);
	return m_users;
}

bool HasShaderModule(const ShaderModule& module) {
	return module.module || module.stored != nullptr;
}

vk::ShaderModule AcquireShaderModule(vk::Device device, const ShaderModule& module) {
	if (module.module || module.stored == nullptr) return module.module;
	return module.stored->Acquire(device);
}

void ReleaseShaderModule(vk::Device device, const ShaderModule& module) {
	if (!module.module && module.stored != nullptr) module.stored->Release(device);
}

}
