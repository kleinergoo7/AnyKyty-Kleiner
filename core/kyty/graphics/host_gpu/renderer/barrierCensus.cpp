#include "graphics/host_gpu/renderer/barrierCensus.h"

#include "common/frameProfile.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <execinfo.h>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace Libs::Graphics::BarrierCensus {

namespace {

constexpr uint64_t WriteAccess = 0x40ull | 0x100ull | 0x400ull | 0x1000ull | 0x4000ull | 0x10000ull | 0x40000ull |
                                 0x400000ull | 0x2000000ull | 0x8000000ull | (1ull << 34u);
constexpr uint64_t AllCommands = 0x10000ull;
constexpr uint32_t KindCount   = 24;
constexpr uint32_t SampleEvery = 16;
constexpr size_t   StackDepth  = 12;

enum Kind : uint32_t { Layout, WriteToAny, WriteToRead, WriteToWrite, ReadToWrite, Execution };

struct Element {
	uint64_t src_stage  = 0;
	uint64_t dst_stage  = 0;
	uint64_t src_access = 0;
	uint64_t dst_access = 0;
	bool     layout     = false;
};

uint32_t Classify(const Element& e) {
	if (e.layout) return Layout;
	const bool sw = (e.src_access & WriteAccess) != 0;
	const bool dw = (e.dst_access & WriteAccess) != 0;
	const bool dr = (e.dst_access & ~WriteAccess) != 0;
	if (sw && dr && dw) return WriteToAny;
	if (sw && dr) return WriteToRead;
	if (sw && dw) return WriteToWrite;
	if (dw) return ReadToWrite;
	return Execution;
}

struct SiteKey {
	uintptr_t address = 0;
	uint32_t  kind    = 0;
	bool operator==(const SiteKey& other) const noexcept {
		return address == other.address && kind == other.kind;
	}
};

struct SiteHash {
	size_t operator()(const SiteKey& key) const noexcept {
		return std::hash<uintptr_t> {}(key.address) * 31u + key.kind;
	}
};

struct State {
	std::mutex                                       mutex;
	FILE*                                            file   = nullptr;
	FILE*                                            stacks = nullptr;
	std::string                                      stacks_path;
	uint64_t                                         frame  = 0;
	uint64_t                                         calls  = 0;
	uint64_t                                         total  = 0;
	std::array<uint64_t, 6>                          elements {};
	std::unordered_map<SiteKey, uint64_t, SiteHash>  sites;
	std::unordered_map<uint32_t, uint64_t>           skipped;
	std::map<std::vector<uintptr_t>, std::array<uint64_t, KindCount>> sampled;
	std::unordered_map<uintptr_t, std::string>       names;
	std::unordered_map<std::string, uint32_t>        modules;
	std::unordered_map<const void*, uint64_t>        last;
};

State& Get() {
	static State* state = new State;
	return *state;
}

const std::string& Name(State& state, uintptr_t address) {
	auto it = state.names.find(address);
	if (it != state.names.end()) return it->second;
	Dl_info info {};
	std::string name;
	if (dladdr(reinterpret_cast<void*>(address), &info) != 0 && info.dli_fname != nullptr) {
		std::string path = info.dli_fname;
		auto        mod  = state.modules.find(path);
		if (mod == state.modules.end()) {
			mod = state.modules.emplace(path, static_cast<uint32_t>(state.modules.size())).first;
			std::fprintf(state.file, "{\"module\":%u,\"path\":\"%s\"}\n", mod->second, path.c_str());
		}
		char text[48];
		std::snprintf(text, sizeof(text), "%u:%llx", mod->second,
		              static_cast<unsigned long long>(address - reinterpret_cast<uintptr_t>(info.dli_fbase)));
		name = text;
	} else {
		char text[32];
		std::snprintf(text, sizeof(text), "?:%llx", static_cast<unsigned long long>(address));
		name = text;
	}
	return state.names.emplace(address, std::move(name)).first->second;
}

bool Open(State& state) {
	if (state.file != nullptr) return true;
	const char* dir  = std::getenv("KYTY_FRAME_PROFILE");
	std::string base = dir != nullptr && dir[0] != '\0' ? std::string(dir) + "/" : std::string();
	state.file        = std::fopen((base + "barrier-census.jsonl").c_str(), "w");
	state.stacks_path = base + "barrier-census-stacks.jsonl";
	return state.file != nullptr;
}

void FlushFrame(State& state) {
	std::fprintf(state.file, "{\"frame\":%llu,\"n\":%llu,\"elements\":[%llu,%llu,%llu,%llu,%llu,%llu],\"sites\":[",
	             static_cast<unsigned long long>(state.frame), static_cast<unsigned long long>(state.total),
	             static_cast<unsigned long long>(state.elements[0]), static_cast<unsigned long long>(state.elements[1]),
	             static_cast<unsigned long long>(state.elements[2]), static_cast<unsigned long long>(state.elements[3]),
	             static_cast<unsigned long long>(state.elements[4]), static_cast<unsigned long long>(state.elements[5]));
	bool first = true;
	for (const auto& [key, count]: state.sites) {
		std::fprintf(state.file, "%s[\"%s\",%u,%llu]", first ? "" : ",", Name(state, key.address).c_str(), key.kind,
		             static_cast<unsigned long long>(count));
		first = false;
	}
	std::fprintf(state.file, "],\"skipped\":{");
	first = true;
	for (const auto& [site, count]: state.skipped) {
		std::fprintf(state.file, "%s\"%u\":%llu", first ? "" : ",", site, static_cast<unsigned long long>(count));
		first = false;
	}
	std::fprintf(state.file, "}}\n");
	std::fflush(state.file);
	state.sites.clear();
	state.skipped.clear();
	state.total    = 0;
	state.elements = {};
	if (state.frame % 64 == 0) {
		FILE* out = std::fopen(state.stacks_path.c_str(), "w");
		if (out != nullptr) {
			for (const auto& [stack, kinds]: state.sampled) {
				std::fprintf(out, "{\"stack\":[");
				for (size_t i = 0; i < stack.size(); i++) {
					std::fprintf(out, "%s\"%s\"", i == 0 ? "" : ",", Name(state, stack[i]).c_str());
				}
				std::fprintf(out, "],\"kinds\":[");
				for (uint32_t k = 0; k < KindCount; k++) {
					std::fprintf(out, "%s%llu", k == 0 ? "" : ",", static_cast<unsigned long long>(kinds[k]));
				}
				std::fprintf(out, "]}\n");
			}
			std::fclose(out);
		}
	}
}

[[gnu::noinline]] void Record(uintptr_t site, const void* stream, uint64_t commands, const Element* elements,
                              size_t count) {
	uint32_t kind = Execution;
	bool     all  = false;
	std::array<uint32_t, 6> per {};
	for (size_t i = 0; i < count; i++) {
		const auto k = Classify(elements[i]);
		per[k]++;
		kind = std::min(kind, k);
		all |= ((elements[i].src_stage | elements[i].dst_stage) & AllCommands) != 0;
	}
	auto&           state = Get();
	std::lock_guard lock(state.mutex);
	if (!Open(state)) return;
	auto&          last     = state.last[stream];
	const bool     adjacent = stream != nullptr && commands != 0 && last == commands;
	last                    = commands + 1;
	const uint32_t key      = kind * 4u + (all ? 2u : 0u) + (adjacent ? 1u : 0u);
	const auto frame = Common::FrameProfile::OpenFrame();
	if (frame != state.frame) {
		if (state.total != 0 || !state.skipped.empty()) FlushFrame(state);
		state.frame = frame;
	}
	state.total++;
	for (size_t k = 0; k < per.size(); k++) state.elements[k] += per[k];
	state.sites[SiteKey {site, key}]++;
	if (++state.calls % SampleEvery == 0) {
		void*     frames[StackDepth + 2];
		const int depth = backtrace(frames, static_cast<int>(StackDepth + 2));
		std::vector<uintptr_t> stack;
		for (int i = 2; i < depth; i++) stack.push_back(reinterpret_cast<uintptr_t>(frames[i]));
		auto& kinds = state.sampled[stack];
		kinds[key] += SampleEvery;
	}
}

}

bool Enabled() noexcept {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_BARRIER_CENSUS");
		return value != nullptr && value[0] == '1';
	}();
	return enabled;
}

[[gnu::noinline]] void Note(const void* stream, uint64_t commands, vk::PipelineStageFlags src_stages,
                            vk::PipelineStageFlags dst_stages, uint32_t memory_count, const vk::MemoryBarrier* memory, uint32_t buffer_count,
                            const vk::BufferMemoryBarrier* buffers, uint32_t image_count,
                            const vk::ImageMemoryBarrier* images) noexcept {
	const auto site = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
	std::vector<Element> elements;
	elements.reserve(memory_count + buffer_count + image_count + 1u);
	const uint64_t src = static_cast<VkPipelineStageFlags>(src_stages);
	const uint64_t dst = static_cast<VkPipelineStageFlags>(dst_stages);
	for (uint32_t i = 0; i < memory_count; i++) {
		elements.push_back({src, dst, static_cast<VkAccessFlags>(memory[i].srcAccessMask),
		                    static_cast<VkAccessFlags>(memory[i].dstAccessMask), false});
	}
	for (uint32_t i = 0; i < buffer_count; i++) {
		elements.push_back({src, dst, static_cast<VkAccessFlags>(buffers[i].srcAccessMask),
		                    static_cast<VkAccessFlags>(buffers[i].dstAccessMask), false});
	}
	for (uint32_t i = 0; i < image_count; i++) {
		elements.push_back({src, dst, static_cast<VkAccessFlags>(images[i].srcAccessMask),
		                    static_cast<VkAccessFlags>(images[i].dstAccessMask),
		                    images[i].oldLayout != images[i].newLayout});
	}
	if (elements.empty()) elements.push_back({src, dst, 0, 0, false});
	Record(site, stream, commands, elements.data(), elements.size());
}

[[gnu::noinline]] void Note(const void* stream, uint64_t commands, const vk::DependencyInfo& dependency) noexcept {
	const auto site = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
	std::vector<Element> elements;
	for (uint32_t i = 0; i < dependency.memoryBarrierCount; i++) {
		const auto& b = dependency.pMemoryBarriers[i];
		elements.push_back({static_cast<VkPipelineStageFlags2>(b.srcStageMask),
		                    static_cast<VkPipelineStageFlags2>(b.dstStageMask),
		                    static_cast<VkAccessFlags2>(b.srcAccessMask), static_cast<VkAccessFlags2>(b.dstAccessMask),
		                    false});
	}
	for (uint32_t i = 0; i < dependency.bufferMemoryBarrierCount; i++) {
		const auto& b = dependency.pBufferMemoryBarriers[i];
		elements.push_back({static_cast<VkPipelineStageFlags2>(b.srcStageMask),
		                    static_cast<VkPipelineStageFlags2>(b.dstStageMask),
		                    static_cast<VkAccessFlags2>(b.srcAccessMask), static_cast<VkAccessFlags2>(b.dstAccessMask),
		                    false});
	}
	for (uint32_t i = 0; i < dependency.imageMemoryBarrierCount; i++) {
		const auto& b = dependency.pImageMemoryBarriers[i];
		elements.push_back({static_cast<VkPipelineStageFlags2>(b.srcStageMask),
		                    static_cast<VkPipelineStageFlags2>(b.dstStageMask),
		                    static_cast<VkAccessFlags2>(b.srcAccessMask), static_cast<VkAccessFlags2>(b.dstAccessMask),
		                    b.oldLayout != b.newLayout});
	}
	if (elements.empty()) elements.push_back({});
	Record(site, stream, commands, elements.data(), elements.size());
}

void NoteSkipped(uint32_t site) noexcept {
	auto&           state = Get();
	std::lock_guard lock(state.mutex);
	if (!Open(state)) return;
	const auto frame = Common::FrameProfile::OpenFrame();
	if (frame != state.frame) {
		if (state.total != 0 || !state.skipped.empty()) FlushFrame(state);
		state.frame = frame;
	}
	state.skipped[site]++;
}

}
