#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

namespace Libs::Graphics {

// One exact module that the manifest knows but did not prepare during the
// blocking startup window. Mesh modules are considered because a title without
// native mesh shaders still runs them as compute, and those translations have
// the same first-draw cost.
struct LateModuleCandidate {
	uint32_t index                    = 0;
	uint32_t rank                     = std::numeric_limits<uint32_t>::max();
	uint64_t code_words               = 0;
	bool     referenced_by_pipeline   = false;
	bool     mesh_as_compute          = false;
};

// Dependency-aware and bounded: modules that a recorded pipeline references
// come first, then mesh-as-compute modules, then earlier `.use` ranks, then
// smaller inputs. The caller only passes eligible modules. The returned indices
// are in queue order; the selection never exceeds either budget. A zero word
// budget means "no word limit".
inline std::vector<uint32_t> SelectLateModules(std::span<const LateModuleCandidate> candidates,
                                               size_t max_modules, uint64_t max_code_words) {
	std::vector<const LateModuleCandidate*> ordered;
	ordered.reserve(candidates.size());
	for (const auto& candidate: candidates) ordered.push_back(&candidate);
	std::ranges::stable_sort(ordered, [](const LateModuleCandidate* first, const LateModuleCandidate* second) {
		if (first->referenced_by_pipeline != second->referenced_by_pipeline) {
			return first->referenced_by_pipeline;
		}
		if (first->mesh_as_compute != second->mesh_as_compute) return first->mesh_as_compute;
		if (first->rank != second->rank) return first->rank < second->rank;
		if (first->code_words != second->code_words) return first->code_words < second->code_words;
		return first->index < second->index;
	});
	std::vector<uint32_t> selected;
	selected.reserve(std::min(ordered.size(), max_modules));
	uint64_t words = 0;
	for (const auto* candidate: ordered) {
		if (selected.size() >= max_modules) break;
		if (candidate->code_words != 0 && max_code_words != 0 &&
		    words + candidate->code_words > max_code_words) {
			continue;
		}
		selected.push_back(candidate->index);
		words += candidate->code_words;
	}
	return selected;
}

}
