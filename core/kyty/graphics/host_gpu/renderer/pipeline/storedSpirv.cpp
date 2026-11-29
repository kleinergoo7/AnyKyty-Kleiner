#include "graphics/host_gpu/renderer/pipeline/storedSpirv.h"

#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineStoreTypes.h"

#include "common/logging/log.h"

#include <fmt/format.h>
#include <xxhash.h>
#include <zstd.h>

#if defined(__linux__)
#include <fcntl.h>
#include <unistd.h>
#endif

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

namespace {

constexpr uint64_t SpillAlignment = 4096;

bool DecodeSpilled(std::span<const uint8_t> frame, uint64_t checksum, bool, std::vector<uint32_t>& spirv) {
	if (XXH3_64bits(frame.data(), frame.size()) != checksum) return false;
	const auto size = ZSTD_getFrameContentSize(frame.data(), frame.size());
	if (size == ZSTD_CONTENTSIZE_ERROR || size == ZSTD_CONTENTSIZE_UNKNOWN || size % sizeof(uint32_t) != 0) return false;
	spirv.resize(size / sizeof(uint32_t));
	const auto written = ZSTD_decompress(spirv.data(), size, frame.data(), frame.size());
	return !ZSTD_isError(written) && written == size;
}

}

#if defined(__linux__)
std::shared_ptr<SpirvSpill> SpirvSpill::Open(const std::filesystem::path& directory) {
	const int fd = open(directory.c_str(), O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
	if (fd < 0) return nullptr;
	return std::make_shared<SpirvSpill>(fd);
}

SpirvSpill::~SpirvSpill() {
	if (m_fd >= 0) close(m_fd);
}

std::shared_ptr<StoredSpirv> SpirvSpill::Keep(std::span<const uint32_t> spirv, bool split) {
	if (spirv.empty()) return nullptr;
	std::vector<uint8_t> frame(ZSTD_compressBound(spirv.size_bytes()));
	const auto size = ZSTD_compress(frame.data(), frame.size(), spirv.data(), spirv.size_bytes(), 1);
	if (ZSTD_isError(size) || size > UINT32_MAX) return nullptr;
	const auto reserved = (size + SpillAlignment - 1) / SpillAlignment * SpillAlignment;
	const auto offset   = m_end.fetch_add(reserved, std::memory_order_relaxed);
	for (size_t done = 0; done < size;) {
		const auto written = pwrite(m_fd, frame.data() + done, size - done, static_cast<off_t>(offset + done));
		if (written <= 0) return nullptr;
		done += static_cast<size_t>(written);
	}
	static_cast<void>(sync_file_range(m_fd, static_cast<off_t>(offset), static_cast<off_t>(size),
	                                  SYNC_FILE_RANGE_WAIT_BEFORE | SYNC_FILE_RANGE_WRITE | SYNC_FILE_RANGE_WAIT_AFTER));
	static_cast<void>(posix_fadvise(m_fd, static_cast<off_t>(offset), static_cast<off_t>(reserved), POSIX_FADV_DONTNEED));
	return std::make_shared<StoredSpirv>(shared_from_this(), offset, static_cast<uint32_t>(size),
	                                     XXH3_64bits(frame.data(), size), &DecodeSpilled, split);
}

bool SpirvSpill::Read(uint64_t offset, std::span<uint8_t> bytes) const {
	for (size_t done = 0; done < bytes.size();) {
		const auto read = pread(m_fd, bytes.data() + done, bytes.size() - done, static_cast<off_t>(offset + done));
		if (read <= 0) return false;
		done += static_cast<size_t>(read);
	}
	const auto reserved = (bytes.size() + SpillAlignment - 1) / SpillAlignment * SpillAlignment;
	static_cast<void>(posix_fadvise(m_fd, static_cast<off_t>(offset), static_cast<off_t>(reserved), POSIX_FADV_DONTNEED));
	return true;
}
#else
std::shared_ptr<SpirvSpill> SpirvSpill::Open(const std::filesystem::path&) {
	return nullptr;
}

SpirvSpill::~SpirvSpill() = default;

std::shared_ptr<StoredSpirv> SpirvSpill::Keep(std::span<const uint32_t>, bool) {
	return nullptr;
}

bool SpirvSpill::Read(uint64_t, std::span<uint8_t>) const {
	return false;
}
#endif

vk::ShaderModule StoredSpirv::Acquire(vk::Device device) {
	std::scoped_lock lock(m_mutex);
	if (m_users != 0) {
		m_users++;
		return m_module;
	}
	std::vector<uint8_t>  frame(m_size);
	std::vector<uint32_t> spirv;
	const bool read = m_spill != nullptr ? m_spill->Read(m_offset, frame) : m_file != nullptr && m_file->Read(m_offset, frame);
	if (m_decode == nullptr || !read || !m_decode(frame, m_checksum, m_plain, spirv)) {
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
