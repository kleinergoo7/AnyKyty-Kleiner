#include "graphics/host_gpu/renderer/gpuBreadcrumbs.h"

#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineStoreFormat.h"
#include "graphics/host_gpu/renderer/pipeline/storedSpirv.h"

#include "common/emulatorConfig.h"
#include "common/logging/log.h"
#include "common/parallelFor.h"
#include "common/stringUtils.h"
#include "graphics/host_gpu/renderer/rayTracing.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/shader/recompiler/ShaderRecompiler.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <ranges>
#include <system_error>
#include <unordered_set>
#include <xxhash.h>
#if defined(ANYPS5_KYTY)
#include "graphics/host_gpu/renderer/pipeline/pipelineLinkedStore.h"
#include <fstream>
#include "kytyShaderStoreStamp.h"

#include <cstdlib>
#endif
#include <zstd.h>

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

namespace Libs::Graphics {

using ShaderRecompiler::IR::IoAll;
using ShaderRecompiler::IR::Reader;
using ShaderRecompiler::IR::Writer;

using namespace ShaderStoreFormat;

#if defined(ANYPS5_KYTY)
uint64_t ShaderStoreBuildStamp() {
	static const uint64_t stamp = [] {
		if (const char* value = std::getenv("KYTY_SHADER_CACHE_STAMP"); value != nullptr) {
			char*      end    = nullptr;
			const auto parsed = std::strtoull(value, &end, 0);
			if (end != value && *end == '\0') {
				return static_cast<uint64_t>(parsed);
			}
		}
		return static_cast<uint64_t>(KYTY_SHADER_STORE_STAMP);
	}();
	return stamp;
}
#else
uint64_t ShaderStoreBuildStamp() {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	std::array<wchar_t, 32768> name {};
	GetModuleFileNameW(nullptr, name.data(), static_cast<DWORD>(name.size()));
	const std::filesystem::path path = name.data();
#elif defined(__APPLE__)
	std::array<char, 4096> name {};
	auto size = static_cast<uint32_t>(name.size());
	_NSGetExecutablePath(name.data(), &size);
	const std::filesystem::path path = name.data();
#else
	const std::filesystem::path path = "/proc/self/exe";
#endif
	std::error_code error;
	const auto      time = std::filesystem::last_write_time(path, error).time_since_epoch().count();
	return error ? 0 : static_cast<uint64_t>(time);
}
#endif

std::vector<uint8_t> StoreHeader(const GraphicContext& graphics, uint64_t stamp) {
	if (stamp == 0) {
		return {};
	}
	Writer header;
	const auto profile = SpirvProfile(graphics);
	const auto limit = graphics.GetPhysicalDeviceProperties().limits.maxComputeSharedMemorySize;
	const auto subgroup_size = graphics.subgroup_size;
	const auto compute_subgroup_size = graphics.ComputeHostSubgroupSize();
	IoStoreHeader(header, stamp, profile, limit, subgroup_size, compute_subgroup_size);
	return std::move(header.bytes);
}

std::string StoreMismatch(std::span<const uint8_t> bytes, std::span<const uint8_t> header, uint64_t current_stamp) {
	uint64_t stamp = 0;
	Reader   reader {bytes};
	IoAll(reader, stamp);
	if (reader.ok && stamp != current_stamp) {
		return fmt::format("it was written by another build (stamp {:016x}, this build {:016x})", stamp,
		                   current_stamp);
	}
	if (bytes.size() < header.size()) {
		return fmt::format("its header is truncated ({} of {} bytes)", bytes.size(), header.size());
	}
	uint64_t                         stored_stamp = 0, expected_stamp = 0;
	ShaderRecompiler::Spirv::Profile stored_profile {}, expected_profile {};
	uint32_t                         stored_limit = 0, expected_limit = 0;
	uint32_t                         stored_sg = 0, expected_sg = 0;
	uint32_t                         stored_csg = 0, expected_csg = 0;
	Reader                           stored_reader {bytes.first(header.size())};
	Reader                           expected_reader {header};
	IoStoreHeader(stored_reader, stored_stamp, stored_profile, stored_limit, stored_sg, stored_csg);
	IoStoreHeader(expected_reader, expected_stamp, expected_profile, expected_limit, expected_sg, expected_csg);
	if (stored_reader.ok && expected_reader.ok) {
		std::vector<std::string> diffs;
		const auto               check = [&](const char* name, auto a, auto b) {
			if (a != b) diffs.push_back(fmt::format("{} ({} -> {})", name, a, b));
		};
		check("ray_query", stored_profile.ray_query, expected_profile.ray_query);
		check("relaxed_float", stored_profile.relaxed_float, expected_profile.relaxed_float);
		check("lds_lane_sync", stored_profile.lds_lane_sync, expected_profile.lds_lane_sync);
		check("f32_product_no_contraction", stored_profile.f32_product_no_contraction,
		      expected_profile.f32_product_no_contraction);
		check("maintenance8", stored_profile.maintenance8, expected_profile.maintenance8);
		check("float_min_max", static_cast<uint32_t>(stored_profile.float_min_max),
		      static_cast<uint32_t>(expected_profile.float_min_max));
		check("native_float16", stored_profile.native_float16, expected_profile.native_float16);
		check("robust_buffer_access", stored_profile.robust_buffer_access, expected_profile.robust_buffer_access);
		check("compute_derivative_quads", stored_profile.compute_derivative_quads,
		      expected_profile.compute_derivative_quads);
		check("compute_derivative_linear", stored_profile.compute_derivative_linear,
		      expected_profile.compute_derivative_linear);
		check("mesh_lds_padding", stored_profile.mesh_lds_padding, expected_profile.mesh_lds_padding);
		check("max_shared_memory", stored_limit, expected_limit);
		check("subgroup_size", stored_sg, expected_sg);
		check("compute_subgroup_size", stored_csg, expected_csg);
		if (!diffs.empty()) {
			return fmt::format("header profile differs: {}", fmt::join(diffs, ", "));
		}
	}
	return "its header was written for another device, other shader settings or another store layout";
}

std::filesystem::path SelectShaderStorePath(const std::filesystem::path& path, std::span<const uint8_t> header,
                                            uint64_t current_stamp) {
	if (path.empty() || header.size() < sizeof(uint64_t)) return path;
	if (!Common::File::IsFileExisting(path)) return path;
	Common::File file;
	if (!file.Open(path, Common::File::Mode::Read)) return path;
	std::vector<uint8_t> head(std::min<uint64_t>(file.Size(), header.size()));
	uint32_t             read = 0;
	if (!head.empty()) file.Read(head.data(), static_cast<uint32_t>(head.size()), &read);
	file.Close();
	head.resize(read);
	if (head.size() == header.size() && std::ranges::equal(head, header)) return path;
	if (head.size() < sizeof(uint64_t)) return path;
	uint64_t existing_stamp = 0;
	std::memcpy(&existing_stamp, head.data(), sizeof(existing_stamp));
	if (existing_stamp != current_stamp) return path;
	const auto profile_hash = XXH3_64bits(header.data(), header.size());
	return path.parent_path() /
	       Common::PathFromUtf8(fmt::format("{}.{:016x}{}", Common::PathToString(path.stem()), profile_hash,
	                                        Common::PathToString(path.extension())));
}

struct PipelineCache::StoreRecord {
	Record                             type = Record::Module;
	ProgramKey                         key;
	ShaderRecompiler::IR::ResourcePlan plan;
	std::vector<uint8_t>               plan_bytes;
	bool                               plan_loaded = false;
	bool                               incompatible = false;
	ShaderModule                       module;
	uint32_t                           table_cursor = 0;
	GraphicsPipelineKey                pipeline {};
	uint64_t                           layout_key = 0;
	ShaderTessellationInputInfo        layout;
	uint64_t                           frame_offset = 0;
	uint32_t                           frame_size = 0;
	uint64_t                           frame_checksum = 0;
	uint32_t                           plain_spirv_words = 0;
};

namespace {

constexpr uint64_t StoreIndexMagic     = 0x325844495354594Bull;
constexpr size_t   StoreIndexTailBytes = 4096;
constexpr size_t   IndexChunkEntries   = 256;

struct StoreIndexHeader {
	uint64_t magic = StoreIndexMagic;
	uint64_t store_kept_bytes = 0;
	uint64_t tail_checksum = 0;
	uint32_t header_size = 0;
	uint32_t total_entries = 0;
	uint32_t chunk_count = 0;
};

struct StoreIndexChunkDesc {
	uint32_t entry_count = 0;
	uint32_t compressed_size = 0;
	uint32_t raw_size = 0;
	uint64_t checksum = 0;
};

struct StoreIndexEntry {
	Record                      type = Record::Module;
	bool                        has_plan = false;
	uint64_t                    frame_offset = 0;
	uint32_t                    frame_size = 0;
	uint64_t                    frame_checksum = 0;
	uint32_t                    spirv_words = 0;
	uint32_t                    plain_spirv_words = 0;
	uint32_t                    mesh_shared_bytes = 0;
	std::vector<uint8_t>        module_meta;
	GraphicsPipelineKey         pipeline {};
	uint64_t                    layout_key = 0;
	ShaderTessellationInputInfo layout;
};

std::filesystem::path StoreIndexPath(const std::filesystem::path& store_path) {
	auto index_path = store_path;
	index_path += ".idx";
	return index_path;
}

bool ReadFileRange(Common::File& file, uint64_t offset, uint64_t size, std::vector<uint8_t>& out) {
	out.resize(size);
	if (!file.Seek(offset)) return false;
	uint64_t done = 0;
	while (done < size) {
		const auto part = static_cast<uint32_t>(std::min<uint64_t>(size - done, 1u << 30u));
		uint32_t   read = 0;
		file.Read(out.data() + done, part, &read);
		if (read != part) return false;
		done += read;
	}
	return true;
}

bool ComputeStoreTailChecksum(const StoreFile& store_file, uint64_t kept_bytes, uint64_t& checksum) {
	const auto tail_len = static_cast<size_t>(std::min<uint64_t>(kept_bytes, StoreIndexTailBytes));
	if (tail_len == 0) {
		checksum = 0;
		return true;
	}
	std::vector<uint8_t> tail(tail_len);
	if (!store_file.Read(kept_bytes - tail_len, tail)) return false;
	checksum = XXH3_64bits(tail.data(), tail.size());
	return true;
}

struct SeenProgramHash {
	size_t operator()(const ShaderProgramKey& key) const { return key.hash; }
};

using SeenProgramSet = std::unordered_set<ShaderProgramKey, SeenProgramHash>;

void MakeModuleIndexEntry(const ShaderProgramKey& key, const ShaderModule& module,
                          const std::vector<uint8_t>& plan_bytes, bool include_plan, uint64_t frame_offset,
                          uint32_t frame_size, uint64_t frame_checksum, uint32_t plain_spirv_words,
                          StoreIndexEntry& out) {
	out.type              = Record::Module;
	out.has_plan          = include_plan;
	out.frame_offset      = frame_offset;
	out.frame_size        = frame_size;
	out.frame_checksum    = frame_checksum;
	out.spirv_words       = module.spirv_words;
	out.plain_spirv_words = plain_spirv_words;
	out.mesh_shared_bytes = module.mesh_shared_bytes;
	Writer                      meta;
	const std::vector<uint32_t> empty_spirv;
	const std::vector<uint8_t>  empty_plan;
	auto                        meta_key    = key;
	auto                        meta_module = module;
	const auto&                 plan        = include_plan ? plan_bytes : empty_plan;
	IoStoreModule(meta, meta_key, meta_module, plan, empty_spirv, empty_spirv);
	out.module_meta = std::move(meta.bytes);
}

bool CompressIndexChunk(std::span<const StoreIndexEntry> entries, StoreIndexChunkDesc& desc,
                        std::vector<uint8_t>& compressed) {
	Writer payload;
	for (const auto& entry: entries) {
		IoAll(payload, entry.type);
		switch (entry.type) {
			case Record::Module:
				IoAll(payload, entry.has_plan, entry.frame_offset, entry.frame_size, entry.frame_checksum,
				      entry.spirv_words, entry.plain_spirv_words, entry.mesh_shared_bytes, entry.module_meta);
				break;
			case Record::TableModule:
				IoAll(payload, entry.frame_offset, entry.frame_size);
				break;
			case Record::GraphicsPipeline:
			case Record::NativeGraphicsPipeline:
				payload.Raw(&entry.pipeline, sizeof(entry.pipeline));
				break;
			case Record::TessellationLayout:
				IoAll(payload, entry.layout_key, entry.layout);
				break;
		}
	}
	compressed.resize(ZSTD_compressBound(payload.bytes.size()));
	const auto compressed_size =
	    ZSTD_compress(compressed.data(), compressed.size(), payload.bytes.data(), payload.bytes.size(), 1);
	if (ZSTD_isError(compressed_size)) return false;
	compressed.resize(compressed_size);
	desc = {.entry_count     = static_cast<uint32_t>(entries.size()),
	        .compressed_size = static_cast<uint32_t>(compressed.size()),
	        .raw_size        = static_cast<uint32_t>(payload.bytes.size()),
	        .checksum        = XXH3_64bits(compressed.data(), compressed.size())};
	return true;
}

void WriteStoreIndexChunks(const std::filesystem::path& store_path, const StoreFile& store_file, uint64_t kept_bytes,
                           std::span<const uint8_t> header, std::span<const StoreIndexChunkDesc> descs,
                           std::span<const std::span<const uint8_t>> chunks) {
	uint64_t tail_checksum = 0;
	if (!ComputeStoreTailChecksum(store_file, kept_bytes, tail_checksum)) return;
	uint32_t total_entries = 0;
	for (const auto& desc: descs) total_entries += desc.entry_count;

	StoreIndexHeader index_header;
	index_header.store_kept_bytes = kept_bytes;
	index_header.tail_checksum    = tail_checksum;
	index_header.header_size      = static_cast<uint32_t>(header.size());
	index_header.total_entries    = total_entries;
	index_header.chunk_count      = static_cast<uint32_t>(descs.size());

	const auto index_path = StoreIndexPath(store_path);
	auto       temp_path  = index_path;
	temp_path += fmt::format(".{}.tmp", std::chrono::steady_clock::now().time_since_epoch().count());
	Common::File file;
	bool         ok        = file.Create(temp_path);
	const auto   write_all = [&](const void* data, size_t size) {
		const auto* ptr = static_cast<const uint8_t*>(data);
		size_t      pos = 0;
		while (ok && pos < size) {
			const auto part    = static_cast<uint32_t>(std::min<size_t>(size - pos, 1u << 28u));
			uint32_t   written = 0;
			file.Write(ptr + pos, part, &written);
			ok = written == part;
			pos += written;
		}
	};
	write_all(&index_header, sizeof(index_header));
	write_all(header.data(), header.size());
	if (!descs.empty()) write_all(descs.data(), descs.size() * sizeof(StoreIndexChunkDesc));
	for (const auto& chunk: chunks) write_all(chunk.data(), chunk.size());
	if (ok) ok = file.Flush();
	file.Close();
	std::error_code error;
	if (ok) {
		std::filesystem::rename(temp_path, index_path, error);
		ok = !error;
	}
	if (!ok) std::filesystem::remove(temp_path, error);
}

void WriteStoreIndexFile(const std::filesystem::path& store_path, const StoreFile& store_file, uint64_t kept_bytes,
                         std::span<const uint8_t> header, std::span<const StoreIndexEntry> entries) {
	const size_t chunk_count = (entries.size() + IndexChunkEntries - 1) / IndexChunkEntries;
	std::vector<StoreIndexChunkDesc>  descs(chunk_count);
	std::vector<std::vector<uint8_t>> chunks(chunk_count);
	std::vector<uint8_t>              chunk_ok(chunk_count, 0);
	const auto                        threads = Common::ParallelThreads();
	Common::ParallelFor(chunk_count, [&](size_t c) {
		const size_t begin = c * IndexChunkEntries;
		const size_t end   = std::min(begin + IndexChunkEntries, entries.size());
		if (CompressIndexChunk(entries.subspan(begin, end - begin), descs[c], chunks[c])) {
			chunk_ok[c] = 1;
		}
	}, threads);
	if (std::ranges::any_of(chunk_ok, [](uint8_t ok) { return ok == 0; })) return;
	std::vector<std::span<const uint8_t>> views;
	views.reserve(chunks.size());
	for (const auto& chunk: chunks) views.emplace_back(chunk);
	WriteStoreIndexChunks(store_path, store_file, kept_bytes, header, descs, views);
}

bool BuildStoreIndexEntryFromRaw(std::span<const uint8_t> raw, uint64_t frame_offset, uint32_t frame_size,
                                 uint64_t frame_checksum, SeenProgramSet& seen_programs, StoreIndexEntry& out) {
	Reader reader {raw};
	Record type = Record::Module;
	IoAll(reader, type);
	if (!reader.ok) return false;
	switch (type) {
		case Record::Module: {
			ShaderProgramKey      key;
			ShaderModule          module;
			std::vector<uint8_t>  plan;
			std::vector<uint32_t> spirv;
			std::vector<uint32_t> plain_spirv;
			IoStoreModule(reader, key, module, plan, spirv, plain_spirv);
			if (!reader.ok || !reader.bytes.empty()) return false;
			key.guest_traversal   = module.guest_traversal;
			module.spirv_words    = static_cast<uint32_t>(spirv.size());
			if (module.info.stage == ShaderType::Mesh) {
				module.mesh_shared_bytes = ShaderRecompiler::Spirv::MeshWorkgroupBytes(spirv);
			}
			const bool include_plan = seen_programs.insert(key).second;
			MakeModuleIndexEntry(key, module, plan, include_plan, frame_offset, frame_size, frame_checksum,
			                     static_cast<uint32_t>(plain_spirv.size()), out);
			return true;
		}
		case Record::TableModule:
			out.type         = Record::TableModule;
			out.frame_offset = frame_offset;
			out.frame_size   = frame_size;
			return true;
		case Record::GraphicsPipeline:
		case Record::NativeGraphicsPipeline:
			out.type = type;
			reader.Raw(&out.pipeline, sizeof(out.pipeline));
			return reader.ok && reader.bytes.empty();
		case Record::TessellationLayout:
			out.type = type;
			IoAll(reader, out.layout_key, out.layout);
			return reader.ok && reader.bytes.empty();
	}
	return false;
}

struct ParsedIndexFile {
	uint64_t                         kept_bytes = 0;
	uint32_t                         total_entries = 0;
	std::vector<uint8_t>             bytes;
	std::vector<StoreIndexChunkDesc> descs;
	std::vector<size_t>              chunk_offsets;
	std::vector<size_t>              entry_offsets;
};

bool OpenStoreIndexFile(const std::filesystem::path& store_path, const StoreFile& store_file, uint64_t store_size,
                        std::span<const uint8_t> header, ParsedIndexFile& out) {
	const auto index_path = StoreIndexPath(store_path);
	if (!Common::File::IsFileExisting(index_path)) return false;
	Common::File file;
	if (!file.Open(index_path, Common::File::Mode::Read)) return false;
	const auto index_size = file.Size();
	if (index_size < sizeof(StoreIndexHeader) + header.size()) return false;
	if (!ReadFileRange(file, 0, index_size, out.bytes)) return false;
	file.Close();

	StoreIndexHeader index_header {};
	std::memcpy(&index_header, out.bytes.data(), sizeof(index_header));
	const size_t desc_offset = sizeof(StoreIndexHeader) + index_header.header_size;
	const size_t desc_bytes  = static_cast<size_t>(index_header.chunk_count) * sizeof(StoreIndexChunkDesc);
	if (index_header.magic != StoreIndexMagic || index_header.header_size != header.size() ||
	    index_header.store_kept_bytes < header.size() || index_header.store_kept_bytes > store_size ||
	    desc_offset + desc_bytes > out.bytes.size()) {
		return false;
	}
	const auto stored_header = std::span<const uint8_t>(out.bytes).subspan(sizeof(StoreIndexHeader), header.size());
	if (!std::ranges::equal(stored_header, header)) return false;
	uint64_t actual_tail = 0;
	if (!ComputeStoreTailChecksum(store_file, index_header.store_kept_bytes, actual_tail) ||
	    actual_tail != index_header.tail_checksum) {
		return false;
	}
	out.descs.resize(index_header.chunk_count);
	if (desc_bytes != 0) std::memcpy(out.descs.data(), out.bytes.data() + desc_offset, desc_bytes);
	out.chunk_offsets.resize(index_header.chunk_count);
	out.entry_offsets.resize(index_header.chunk_count);
	size_t data_pos  = desc_offset + desc_bytes;
	size_t entry_pos = 0;
	for (size_t c = 0; c < out.descs.size(); ++c) {
		out.chunk_offsets[c] = data_pos;
		out.entry_offsets[c] = entry_pos;
		data_pos += out.descs[c].compressed_size;
		entry_pos += out.descs[c].entry_count;
		if (data_pos > out.bytes.size()) return false;
	}
	if (data_pos != out.bytes.size() || entry_pos != index_header.total_entries) return false;
	out.kept_bytes    = index_header.store_kept_bytes;
	out.total_entries = index_header.total_entries;
	return true;
}

}

struct ShaderStoreWriter::IndexState {
	std::filesystem::path             path;
	std::vector<uint8_t>              header;
	uint64_t                          base_kept     = 0;
	uint64_t                          written_bytes = 0;
	bool                              write_failed  = false;
	SeenProgramSet                    seen_programs;
	std::vector<StoreIndexEntry>      pending_entries;
	std::vector<StoreIndexChunkDesc>  new_descs;
	std::vector<std::vector<uint8_t>> new_chunks;
};

ShaderStoreWriter::ShaderStoreWriter() {
	m_thread = std::jthread([this](std::stop_token stop) {
		std::unique_lock lock(m_mutex);
		while (m_ready.wait(lock, stop, [this] { return !m_jobs.empty(); })) {
			const auto job = std::move(m_jobs.front());
			m_jobs.pop();
			lock.unlock();
			job();
			lock.lock();
		}
	});
}

ShaderStoreWriter::~ShaderStoreWriter() {
	Finish();
}

void ShaderStoreWriter::Post(Common::UniqueFunction<void>&& job) {
	{
		std::scoped_lock lock(m_mutex);
		m_jobs.push(std::move(job));
	}
	m_ready.notify_one();
}

void ShaderStoreWriter::Open(const std::filesystem::path& path, std::span<const uint8_t> header, uint64_t kept) {
	m_index.reset();
	Common::File::CreateDirectories(path.parent_path());
	if (kept == 0) {
		std::error_code error;
		std::filesystem::remove(StoreIndexPath(path), error);
		if (m_file.Create(path)) {
			uint32_t written = 0;
			m_file.Write(header.data(), static_cast<uint32_t>(header.size()), &written);
			if (written == header.size()) {
				m_index                = std::make_unique<IndexState>();
				m_index->path          = path;
				m_index->header.assign(header.begin(), header.end());
				m_index->base_kept     = header.size();
				m_index->written_bytes = header.size();
			} else {
				m_file.Close();
			}
		}
	} else if (m_file.Open(path, Common::File::Mode::ReadWrite)) {
		m_file.Truncate(kept);
		m_file.Seek(kept);
		m_index                = std::make_unique<IndexState>();
		m_index->path          = path;
		m_index->header.assign(header.begin(), header.end());
		m_index->base_kept     = kept;
		m_index->written_bytes = kept;
	}
}

void ShaderStoreWriter::SeedSeenPrograms(std::vector<ShaderProgramKey>&& keys) {
	Post([this, keys = std::move(keys)] {
		if (!m_index) return;
		m_index->seen_programs.reserve(m_index->seen_programs.size() + keys.size());
		for (const auto& key: keys) {
			m_index->seen_programs.insert(key);
		}
	});
}

void ShaderStoreWriter::Append(std::vector<uint8_t>&& record) {
	MemoryTelemetry::PipelineBytes queued(record.capacity());
	Post([this, record = std::move(record), queued = std::move(queued)] {
		std::vector<uint8_t>           bytes(sizeof(Frame) + ZSTD_compressBound(record.size()));
		MemoryTelemetry::PipelineBytes compressed(bytes.capacity());
		const auto size = ZSTD_compress(bytes.data() + sizeof(Frame), bytes.size() - sizeof(Frame),
		                                record.data(), record.size(), 3);
		EXIT_IF(ZSTD_isError(size));
		const Frame frame {.compressed_size = static_cast<uint32_t>(size),
		                   .raw_size        = static_cast<uint32_t>(record.size()),
		                   .checksum        = XXH3_64bits(bytes.data() + sizeof(Frame), size)};
		std::memcpy(bytes.data(), &frame, sizeof(frame));
		const auto total_size = static_cast<uint32_t>(sizeof(Frame) + size);
		uint32_t   written    = 0;
		m_file.Write(bytes.data(), total_size, &written);
		if (!m_index || m_index->write_failed) return;
		if (written != total_size) {
			m_index->write_failed = true;
			return;
		}
		const uint64_t frame_offset = m_index->written_bytes;
		m_index->written_bytes += total_size;
		StoreIndexEntry entry;
		if (!BuildStoreIndexEntryFromRaw(record, frame_offset, total_size, frame.checksum, m_index->seen_programs, entry)) {
			m_index->write_failed = true;
			return;
		}
		m_index->pending_entries.push_back(std::move(entry));
		if (m_index->pending_entries.size() >= IndexChunkEntries) {
			StoreIndexChunkDesc  desc;
			std::vector<uint8_t> chunk;
			if (!CompressIndexChunk(m_index->pending_entries, desc, chunk)) {
				m_index->write_failed = true;
				return;
			}
			m_index->new_descs.push_back(desc);
			m_index->new_chunks.push_back(std::move(chunk));
			m_index->pending_entries.clear();
		}
	});
}

void ShaderStoreWriter::Finish() {
	m_thread = {};
	if (!m_index) {
		m_file.Close();
		return;
	}
	const auto index = std::move(m_index);
	if (m_file.IsInvalid()) {
		return;
	}
	if (index->write_failed || (index->pending_entries.empty() && index->new_chunks.empty())) {
		m_file.Flush();
		m_file.Close();
		return;
	}
	if (!index->pending_entries.empty()) {
		StoreIndexChunkDesc  desc;
		std::vector<uint8_t> chunk;
		if (!CompressIndexChunk(index->pending_entries, desc, chunk)) {
			m_file.Flush();
			m_file.Close();
			return;
		}
		index->new_descs.push_back(desc);
		index->new_chunks.push_back(std::move(chunk));
		index->pending_entries.clear();
	}
	m_file.Flush();
	m_file.Close();
	const auto store_file = StoreFile::Open(index->path);
	if (store_file == nullptr) {
		return;
	}
	std::vector<StoreIndexChunkDesc>      all_descs;
	std::vector<std::span<const uint8_t>> all_chunks;
	ParsedIndexFile                       existing;
	if (index->base_kept == index->header.size()) {
		all_descs = index->new_descs;
		all_chunks.reserve(index->new_chunks.size());
		for (const auto& chunk: index->new_chunks) {
			all_chunks.emplace_back(chunk);
		}
	} else {
		if (!OpenStoreIndexFile(index->path, *store_file, index->written_bytes, index->header, existing) ||
		    existing.kept_bytes != index->base_kept) {
			return;
		}
		all_descs.reserve(existing.descs.size() + index->new_descs.size());
		all_descs.insert(all_descs.end(), existing.descs.begin(), existing.descs.end());
		all_descs.insert(all_descs.end(), index->new_descs.begin(), index->new_descs.end());
		all_chunks.reserve(existing.descs.size() + index->new_chunks.size());
		for (size_t c = 0; c < existing.descs.size(); ++c) {
			all_chunks.push_back(
			    std::span<const uint8_t>(existing.bytes).subspan(existing.chunk_offsets[c], existing.descs[c].compressed_size));
		}
		for (const auto& chunk: index->new_chunks) {
			all_chunks.emplace_back(chunk);
		}
	}
	WriteStoreIndexChunks(index->path, *store_file, index->written_bytes, index->header, all_descs, all_chunks);
}

size_t PipelineCache::RestoreStoreRecords(std::span<const uint8_t> bytes, std::span<const uint8_t> header) {
	AssumeProgramsConfined();
	if (bytes.size() < header.size() || !std::ranges::equal(bytes.first(header.size()), header)) {
		return 0;
	}
	auto records = bytes.subspan(header.size());
	constexpr size_t RestoreBatchSize = 4096;
	const auto threads = Common::ParallelThreads();
	std::vector<std::span<const uint8_t>> frames;
	std::vector<StoreRecord> loaded;
	std::vector<uint8_t> read;
	while (records.size() >= sizeof(Frame)) {
		frames.clear();
		for (auto rest = records; frames.size() < RestoreBatchSize && rest.size() >= sizeof(Frame);) {
			Frame frame;
			std::memcpy(&frame, rest.data(), sizeof(frame));
			if (rest.size() - sizeof(frame) < frame.compressed_size) {
				break;
			}
			frames.push_back(rest.first(sizeof(frame) + frame.compressed_size));
			rest = rest.subspan(frames.back().size());
		}
		if (frames.empty()) break;
		loaded.resize(frames.size());
		read.resize(frames.size());
		Common::ParallelFor(frames.size(), [&](size_t i) {
			const auto offset = static_cast<uint64_t>(frames[i].data() - bytes.data());
			read[i] = ReadRecord(frames[i], offset, loaded[i]) ? 1 : 0;
		}, threads);
		size_t kept = 0;
		while (kept < frames.size() && read[kept] != 0 && AddRecord(loaded[kept])) {
			records = records.subspan(frames[kept].size());
			kept++;
		}
		for (size_t i = kept + 1; i < frames.size(); i++) {
			const auto& entry = loaded[i];
			if (read[i] != 0 && !entry.incompatible &&
			    (entry.type == Record::Module || entry.type == Record::TableModule)) {
				DestroyModule(entry.module);
			}
		}
		Common::ParallelFor(loaded.size(), [&](size_t i) {
			[[maybe_unused]] const auto released = std::move(loaded[i]);
		}, threads);
		if (kept != frames.size()) break;
		loaded.clear();
	}
	return bytes.size() - records.size();
}

size_t PipelineCache::RestoreShaderStore(const std::filesystem::path& path, std::span<const uint8_t> header,
                                         uint64_t stamp, bool& used_index, bool& read_failed,
                                         std::string& mismatch_reason) {
	AssumeProgramsConfined();
	used_index      = false;
	read_failed     = false;
	mismatch_reason = {};
	if (!Common::File::IsFileExisting(path)) return 0;
	Common::File file;
	if (!file.Open(path, Common::File::Mode::Read)) {
		read_failed = true;
		return 0;
	}
	const auto file_size = file.Size();
	std::vector<uint8_t> head;
	if (!ReadFileRange(file, 0, std::min<uint64_t>(file_size, header.size()), head)) {
		file.Close();
		read_failed = true;
		return 0;
	}
	if (head.size() < header.size() || !std::ranges::equal(head, header)) {
		file.Close();
		mismatch_reason = StoreMismatch(head, header, stamp);
		return 0;
	}
	m_store_file = StoreFile::Open(path);
	if (m_store_file == nullptr) {
		file.Close();
		read_failed = true;
		return 0;
	}

	const auto threads = Common::ParallelThreads();
	const bool split   = SplitDescriptorSets(m_graphics);
	const auto collect_entry = [](const StoreRecord& record, bool include_plan, StoreIndexEntry& out) {
		switch (record.type) {
			case Record::Module:
				MakeModuleIndexEntry(record.key, record.module, record.plan_bytes, include_plan, record.frame_offset,
				                     record.frame_size, record.frame_checksum, record.plain_spirv_words, out);
				break;
			case Record::TableModule:
				out.type         = Record::TableModule;
				out.frame_offset = record.frame_offset;
				out.frame_size   = record.frame_size;
				break;
			case Record::GraphicsPipeline:
			case Record::NativeGraphicsPipeline:
				out.type     = record.type;
				out.pipeline = record.pipeline;
				break;
			case Record::TessellationLayout:
				out.type       = Record::TessellationLayout;
				out.layout_key = record.layout_key;
				out.layout     = record.layout;
				break;
		}
	};
	SeenProgramSet seen_programs;
	const auto restore_span = [&](std::span<const uint8_t> span, uint64_t base_offset,
	                              std::vector<StoreIndexEntry>* index_entries) -> size_t {
		AssumeProgramsConfined();
		auto records = span;
		constexpr size_t RestoreBatchSize = 4096;
		std::vector<std::span<const uint8_t>> frames;
		std::vector<StoreRecord>              loaded;
		std::vector<uint8_t>                  ok;
		while (records.size() >= sizeof(Frame)) {
			frames.clear();
			for (auto rest = records; frames.size() < RestoreBatchSize && rest.size() >= sizeof(Frame);) {
				Frame frame;
				std::memcpy(&frame, rest.data(), sizeof(frame));
				if (rest.size() - sizeof(frame) < frame.compressed_size) break;
				frames.push_back(rest.first(sizeof(frame) + frame.compressed_size));
				rest = rest.subspan(frames.back().size());
			}
			if (frames.empty()) break;
			loaded.resize(frames.size());
			ok.resize(frames.size());
			Common::ParallelFor(frames.size(), [&](size_t i) {
				const auto offset = base_offset + static_cast<uint64_t>(frames[i].data() - span.data());
				ok[i] = ReadRecord(frames[i], offset, loaded[i]) ? 1 : 0;
			}, threads);
			std::vector<uint8_t>         include_plan;
			std::vector<StoreIndexEntry> batch_entries;
			if (index_entries != nullptr) {
				include_plan.resize(frames.size(), 0);
				batch_entries.resize(frames.size());
				for (size_t i = 0; i < frames.size(); ++i) {
					if (ok[i] == 0) break;
					if (!loaded[i].incompatible && loaded[i].type == Record::Module) {
						include_plan[i] = seen_programs.insert(loaded[i].key).second ? 1 : 0;
					}
				}
				Common::ParallelFor(frames.size(), [&](size_t i) {
					if (ok[i] != 0 && !loaded[i].incompatible) {
						collect_entry(loaded[i], include_plan[i] != 0, batch_entries[i]);
					}
				}, threads);
			}
			size_t kept = 0;
			while (kept < frames.size() && ok[kept] != 0 && AddRecord(loaded[kept])) {
				if (index_entries != nullptr && !loaded[kept].incompatible) {
					index_entries->push_back(std::move(batch_entries[kept]));
				}
				records = records.subspan(frames[kept].size());
				kept++;
			}
			for (size_t i = kept + 1; i < frames.size(); i++) {
				const auto& entry = loaded[i];
				if (ok[i] != 0 && !entry.incompatible &&
				    (entry.type == Record::Module || entry.type == Record::TableModule)) {
					DestroyModule(entry.module);
				}
			}
			Common::ParallelFor(loaded.size(), [&](size_t i) {
				[[maybe_unused]] const auto released = std::move(loaded[i]);
			}, threads);
			if (kept != frames.size()) break;
			loaded.clear();
		}
		return span.size() - records.size();
	};

	ParsedIndexFile parsed_index;
	if (OpenStoreIndexFile(path, *m_store_file, file_size, header, parsed_index)) {
		std::vector<StoreRecord> loaded(parsed_index.total_entries);
		std::vector<uint8_t>     ok(parsed_index.total_entries, 0);
		std::vector<uint8_t>     chunk_ok(parsed_index.descs.size(), 0);
		Common::ParallelFor(parsed_index.descs.size(), [&](size_t c) {
			const auto& desc = parsed_index.descs[c];
			const auto  compressed =
			    std::span<const uint8_t>(parsed_index.bytes).subspan(parsed_index.chunk_offsets[c], desc.compressed_size);
			if (XXH3_64bits(compressed.data(), compressed.size()) != desc.checksum) return;
			std::vector<uint8_t> raw(desc.raw_size);
			const auto decoded = ZSTD_decompress(raw.data(), raw.size(), compressed.data(), compressed.size());
			if (ZSTD_isError(decoded) || decoded != raw.size()) return;
			Reader       reader {raw};
			const size_t base = parsed_index.entry_offsets[c];
			for (uint32_t j = 0; j < desc.entry_count; ++j) {
				auto&  record = loaded[base + j];
				Record type   = Record::Module;
				IoAll(reader, type);
				if (!reader.ok) return;
				record.type = type;
				switch (type) {
					case Record::Module: {
						bool                 has_plan = false;
						uint64_t             frame_offset = 0;
						uint32_t             frame_size = 0;
						uint64_t             frame_checksum = 0;
						uint32_t             spirv_words = 0;
						uint32_t             plain_spirv_words = 0;
						uint32_t             mesh_shared_bytes = 0;
						std::vector<uint8_t> module_meta;
						IoAll(reader, has_plan, frame_offset, frame_size, frame_checksum, spirv_words,
						      plain_spirv_words, mesh_shared_bytes, module_meta);
						if (!reader.ok) return;
						Reader                meta_reader {module_meta};
						std::vector<uint8_t>  plan;
						std::vector<uint32_t> empty_spirv;
						std::vector<uint32_t> empty_plain;
						auto&                 module = record.module;
						IoStoreModule(meta_reader, record.key, module, plan, empty_spirv, empty_plain);
						if (!meta_reader.ok || !meta_reader.bytes.empty()) return;
						record.key.guest_traversal = module.guest_traversal;
						const auto& info           = module.info.info;
						const bool  legacy_rt =
						    module.bvh == ShaderBvh::None && (info.bvh || info.bvh8 || info.ray_query);
						if (GpuBreadcrumbs::NeedsBvhPaths(module) || legacy_rt ||
						    module.rt_mode !=
						        RayTracingModuleMode(module.bvh, module.info.stage,
						                             RayTracing::NativeTraversals() && !module.guest_traversal,
						                             Config::RayTracingEmulation(), Config::RayTracingOracle()) ||
						    ShaderRecompiler::MarkedProgram(record.key.hash)) {
							record.incompatible = true;
							ok[base + j]        = 1;
							break;
						}
						const std::array<const ShaderModule*, 1> stages {&module};
						if (!SampledDescriptorBudgetFits(stages)) return;
						if (has_plan) {
							record.plan_loaded = ShaderRecompiler::IR::LoadResourcePlan(plan, record.plan);
						}
						module.spirv_words       = spirv_words;
						module.mesh_shared_bytes = mesh_shared_bytes;
						module.stored            = std::make_shared<StoredSpirv>(
                            m_store_file, frame_offset, frame_size, frame_checksum, false, &DecodeStoredSpirv, split);
						if (plain_spirv_words != 0) {
							auto plain             = std::make_shared<ShaderModule>();
							plain->id              = module.id ^ PlainModuleIdXor;
							plain->bvh_paths       = module.bvh_paths;
							plain->info            = module.info;
							plain->specialization  = module.specialization;
							plain->function_code   = module.function_code;
							plain->vertex_formats  = module.vertex_formats;
							plain->rect_parameters = module.rect_parameters;
							plain->spirv_words     = plain_spirv_words;
							plain->stored          = std::make_shared<StoredSpirv>(
                                m_store_file, frame_offset, frame_size, frame_checksum, true, &DecodeStoredSpirv, split);
							module.plain = std::move(plain);
						}
						ok[base + j] = 1;
						break;
					}
					case Record::TableModule: {
						uint64_t frame_offset = 0;
						uint32_t frame_size   = 0;
						IoAll(reader, frame_offset, frame_size);
						if (!reader.ok) return;
						std::vector<uint8_t> frame_bytes(frame_size);
						if (!m_store_file->Read(frame_offset, frame_bytes) ||
						    !ReadRecord(frame_bytes, frame_offset, record)) {
							return;
						}
						ok[base + j] = 1;
						break;
					}
					case Record::GraphicsPipeline:
					case Record::NativeGraphicsPipeline:
						reader.Raw(&record.pipeline, sizeof(record.pipeline));
						if (!reader.ok) return;
						ok[base + j] = 1;
						break;
					case Record::TessellationLayout:
						IoAll(reader, record.layout_key, record.layout);
						if (!reader.ok) return;
						ok[base + j] = 1;
						break;
					default: return;
				}
			}
			if (!reader.bytes.empty()) return;
			chunk_ok[c] = 1;
		}, threads);
		bool all_ok = std::ranges::all_of(chunk_ok, [](uint8_t v) { return v != 0; });
		if (all_ok) {
			for (size_t i = 0; i < loaded.size(); ++i) {
				if (ok[i] == 0 || !AddRecord(loaded[i])) {
					all_ok = false;
					break;
				}
			}
		}
		if (all_ok) {
			used_index  = true;
			size_t kept = static_cast<size_t>(parsed_index.kept_bytes);
			if (file_size > parsed_index.kept_bytes) {
				std::vector<uint8_t> delta;
				if (ReadFileRange(file, parsed_index.kept_bytes, file_size - parsed_index.kept_bytes, delta)) {
					kept += restore_span(delta, parsed_index.kept_bytes, nullptr);
				}
			}
			file.Close();
			return kept;
		}
		m_program_cache.clear();
		m_table_programs.clear();
		m_graphics_pipelines.clear();
		m_native_graphics_pipelines.clear();
		m_tess_layouts.clear();
	}

	std::vector<uint8_t> rest;
	if (!ReadFileRange(file, header.size(), file_size - header.size(), rest)) {
		file.Close();
		m_store_file.reset();
		read_failed = true;
		return 0;
	}
	file.Close();
	std::vector<StoreIndexEntry> index_entries;
	const auto kept = header.size() + restore_span(rest, header.size(), &index_entries);
	if (kept > header.size()) {
		WriteStoreIndexFile(path, *m_store_file, kept, header, index_entries);
	}
	return kept;
}

bool DecodeStoredSpirv(std::span<const uint8_t> frame_bytes, uint64_t checksum, bool plain, std::vector<uint32_t>& spirv) {
	if (frame_bytes.size() < sizeof(Frame)) return false;
	Frame frame;
	std::memcpy(&frame, frame_bytes.data(), sizeof(frame));
	if (frame.checksum != checksum || frame_bytes.size() - sizeof(frame) != frame.compressed_size) return false;
	std::vector<uint8_t> raw;
	if (!DecodeShaderStoreFrame(frame, frame_bytes.subspan(sizeof(frame)), raw)) return false;
	Reader reader {raw};
	Record type = Record::Module;
	IoAll(reader, type);
	if (!reader.ok || type != Record::Module) return false;
	ShaderProgramKey      key;
	ShaderModule          module;
	std::vector<uint8_t>  plan;
	std::vector<uint32_t> code;
	std::vector<uint32_t> plain_code;
	IoStoreModule(reader, key, module, plan, code, plain_code);
	if (!reader.ok || !reader.bytes.empty()) return false;
	spirv = std::move(plain ? plain_code : code);
	return !spirv.empty();
}

static uint32_t StoredRayTracingMode(const ShaderModule& module) {
	return RayTracingModuleMode(module.bvh, module.info.stage, RayTracing::NativeTraversals() && !module.guest_traversal,
	                            Config::RayTracingEmulation(), Config::RayTracingOracle());
}

bool PipelineCache::ReadRecord(std::span<const uint8_t> frame_bytes, uint64_t offset, StoreRecord& record) const {
	Frame frame;
	std::memcpy(&frame, frame_bytes.data(), sizeof(frame));
	const auto compressed = frame_bytes.subspan(sizeof(frame), frame.compressed_size);
	std::vector<uint8_t> raw;
	if (!DecodeShaderStoreFrame(frame, compressed, raw)) {
		return false;
	}
	Reader     reader {raw};
	const auto complete = [&] { return reader.ok && reader.bytes.empty(); };
	record.frame_offset   = offset;
	record.frame_size     = static_cast<uint32_t>(frame_bytes.size());
	record.frame_checksum = frame.checksum;
	IoAll(reader, record.type);
	switch (record.type) {
		case Record::Module: {
			std::vector<uint8_t>  plan;
			auto&                 module = record.module;
			std::vector<uint32_t> spirv;
			std::vector<uint32_t> plain_spirv;
			IoStoreModule(reader, record.key, module, plan, spirv, plain_spirv);
			if (!complete()) {
				return false;
			}
			record.key.guest_traversal = module.guest_traversal;
			const auto& info = module.info.info;
			const bool legacy_rt = module.bvh == ShaderBvh::None && (info.bvh || info.bvh8 || info.ray_query);
			if (GpuBreadcrumbs::NeedsBvhPaths(module) || legacy_rt || module.rt_mode != StoredRayTracingMode(module) ||
			    ShaderRecompiler::MarkedProgram(record.key.hash)) {
				record.incompatible = true;
				return true;
			}
			const std::array<const ShaderModule*, 1> stages {&module};
			if (!SampledDescriptorBudgetFits(stages)) return false;
			record.plan_loaded       = ShaderRecompiler::IR::LoadResourcePlan(plan, record.plan);
			record.plan_bytes        = std::move(plan);
			module.spirv_words       = static_cast<uint32_t>(spirv.size());
			record.plain_spirv_words = static_cast<uint32_t>(plain_spirv.size());
			if (m_graphics.fn_get_shader_info != nullptr && module.info.stage == ShaderType::Mesh) {
				module.mesh_shared_bytes = ShaderRecompiler::Spirv::MeshWorkgroupBytes(spirv);
			}
			if (m_store_file != nullptr) {
				const auto size = static_cast<uint32_t>(frame_bytes.size());
				module.stored = std::make_shared<StoredSpirv>(m_store_file, offset, size, frame.checksum, false, &DecodeStoredSpirv,
				                                              SplitDescriptorSets(m_graphics));
				if (!plain_spirv.empty()) {
					auto plain             = std::make_shared<ShaderModule>();
					plain->id              = module.id ^ PlainModuleIdXor;
					plain->bvh_paths       = module.bvh_paths;
					plain->info            = module.info;
					plain->specialization  = module.specialization;
					plain->function_code   = module.function_code;
					plain->vertex_formats  = module.vertex_formats;
					plain->rect_parameters = module.rect_parameters;
					plain->spirv_words     = static_cast<uint32_t>(plain_spirv.size());
					plain->stored = std::make_shared<StoredSpirv>(m_store_file, offset, size, frame.checksum, true, &DecodeStoredSpirv,
					                                              SplitDescriptorSets(m_graphics));
					module.plain  = std::move(plain);
				}
				return true;
			}
			module.module = CompileStageSPV(spirv, m_graphics.device, SplitDescriptorSets(m_graphics));
			if (!plain_spirv.empty()) {
				module.plain = MakePlainModule(module, plain_spirv, m_graphics.device, SplitDescriptorSets(m_graphics));
				if (module.plain == nullptr) {
					m_graphics.device.destroyShaderModule(module.module, nullptr);
					return false;
				}
			}
			return true;
		}
		case Record::TableModule: {
			auto& module = record.module;
			std::vector<uint32_t> spirv, plain_spirv;
			reader.allocation_budget = 64u << 20;
			if (!DecodeTableModuleRecord(reader, record.key, record.table_cursor, module, spirv, plain_spirv)) return false;
			if (ShaderRecompiler::MarkedProgram(record.key.hash)) {
				record.incompatible = true;
				return true;
			}
			const std::array<const ShaderModule*, 1> stages {&module};
			if (!SampledDescriptorBudgetFits(stages)) return false;
			module.module = CompileStageSPV(spirv, m_graphics.device, SplitDescriptorSets(m_graphics));
			if (module.module == nullptr) return false;
			module.spirv_words = static_cast<uint32_t>(spirv.size());
			if (!plain_spirv.empty()) {
				module.plain = MakePlainModule(module, plain_spirv, m_graphics.device, SplitDescriptorSets(m_graphics));
				if (module.plain == nullptr) {
					DestroyModule(module);
					return false;
				}
			}
			return true;
		}
		case Record::GraphicsPipeline:
		case Record::NativeGraphicsPipeline: {
			reader.Raw(&record.pipeline, sizeof(record.pipeline));
			return complete();
		}
		case Record::TessellationLayout: {
			IoAll(reader, record.layout_key, record.layout);
			return complete();
		}
		default: return false;
	}
}

bool PipelineCache::AddRecord(StoreRecord& record) {
	switch (record.type) {
		case Record::Module: {
			if (record.incompatible) return true;
			const auto [program, inserted] = m_program_cache.try_emplace(std::move(record.key));
			if (inserted) {
				if (!record.plan_loaded) {
					m_program_cache.erase(program);
					DestroyModule(record.module);
					return false;
				}
				program->second.resource_plan = std::move(record.plan);
			}
			program->second.modules.push_back(std::move(record.module));
			program->second.modules.back().plan = &program->second.resource_plan;
			break;
		}
		case Record::TableModule: {
			if (record.incompatible) return true;
			auto& variants = m_table_programs[std::move(record.key)];
			if (std::ranges::any_of(variants, [&](const TableVariant& variant) {
				    return variant.push_data_cursor == record.table_cursor &&
				           variant.specialization == record.module.specialization;
			    })) {
				DestroyModule(record.module);
				break;
			}
			auto& variant = variants.emplace_back();
			variant.specialization = record.module.specialization;
			variant.push_data_cursor = record.table_cursor;
			variant.done = true;
			variant.module = std::move(record.module);
			break;
		}
		case Record::GraphicsPipeline: {
			m_graphics_pipelines.try_emplace(record.pipeline);
			break;
		}
		case Record::NativeGraphicsPipeline: {
			m_native_graphics_pipelines.try_emplace(record.pipeline);
			break;
		}
		case Record::TessellationLayout: {
			m_tess_layouts.try_emplace(record.layout_key, record.layout);
			break;
		}
	}
	return true;
}

void PipelineCache::StoreModule(const ProgramKey& key, const Program& program,
                                const ShaderModule& module, const std::vector<uint32_t>& spirv,
                                const std::vector<uint32_t>& plain_spirv) {
	if (!m_store || ShaderRecompiler::MarkedProgram(key.hash)) {
		return;
	}
	std::vector<uint8_t> record;
	if (EncodeModuleRecord(key.stage, key.hash, key.user_data_count, key.static_state,
	                       program.resource_plan, module, spirv, plain_spirv, record)) {
		m_store.Append(std::move(record));
	}
}

void PipelineCache::StoreTableModule(const ProgramKey& key, uint32_t cursor, const ShaderModule& module,
                                     const std::vector<uint32_t>& spirv, const std::vector<uint32_t>& plain_spirv) {
	if (!m_store || ShaderRecompiler::MarkedProgram(key.hash)) return;
	std::vector<uint8_t> record;
	if (EncodeTableModuleRecord(key, cursor, module, spirv, plain_spirv, record)) {
		m_store.Append(std::move(record));
	}
}

void PipelineCache::StorePipeline(const GraphicsPipelineKey& key) {
	if (!m_store) {
		return;
	}
	Writer record;
	IoAll(record, Record::GraphicsPipeline);
	record.Raw(&key, sizeof(key));
	m_store.Append(std::move(record.bytes));
}

void PipelineCache::StoreNativePipeline(const GraphicsPipelineKey& key,
                                        const std::array<const ShaderModule*, 4>& stages) {
	if (!m_store || !ValidNativeGraphicsStages(key, stages)) return;
	Writer record;
	IoAll(record, Record::NativeGraphicsPipeline);
	record.Raw(&key, sizeof(key));
	m_store.Append(std::move(record.bytes));
}

void PipelineCache::StoreLayout(uint64_t key, const ShaderTessellationInputInfo& layout) {
	RecordLayout(key, layout);
	if (!m_store) {
		return;
	}
	Writer record;
	IoAll(record, Record::TessellationLayout, key, layout);
	m_store.Append(std::move(record.bytes));
}

std::vector<PipelineCache::ProgramKey> PipelineCache::RestoredProgramKeys() {
	AssumeProgramsConfined();
	std::vector<ProgramKey> keys;
	keys.reserve(m_program_cache.size());
	for (const auto& key: m_program_cache | std::views::keys) {
		keys.push_back(key);
	}
	return keys;
}

#if defined(ANYPS5_KYTY)
std::vector<uint8_t> ComputeShaderStoreHeader(const GraphicContext& graphics) {
	return StoreHeader(graphics, ShaderStoreBuildStamp());
}

#endif

}
