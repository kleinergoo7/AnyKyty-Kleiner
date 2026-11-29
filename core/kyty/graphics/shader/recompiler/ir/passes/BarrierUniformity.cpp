#include "graphics/shader/recompiler/ir/passes/BarrierUniformity.h"

#include "common/hackNotice.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Libs::Graphics::ShaderRecompiler::IR {
namespace {

constexpr size_t NoBlock = std::numeric_limits<size_t>::max();

bool Contains(const std::vector<uint64_t>& bits, size_t index) {
	return (bits[index / 64u] & (uint64_t {1} << (index % 64u))) != 0;
}

void Include(std::vector<uint64_t>& bits, size_t index) {
	bits[index / 64u] |= uint64_t {1} << (index % 64u);
}

size_t ImmediatePostdominator(const std::vector<std::vector<uint64_t>>& postdom, size_t block) {
	const auto count = postdom.size();
	size_t     best  = NoBlock;
	uint32_t   depth = 0;
	for (size_t candidate = 0; candidate < count; candidate++) {
		if (candidate == block || !Contains(postdom[block], candidate)) continue;
		uint32_t candidate_depth = 0;
		for (const auto word: postdom[candidate]) candidate_depth += std::popcount(word);
		if (candidate_depth > depth) {
			best  = candidate;
			depth = candidate_depth;
		}
	}
	if (best == NoBlock) return NoBlock;
	for (size_t other = 0; other < count; other++) {
		if (other != block && other != best && Contains(postdom[block], other) &&
		    !Contains(postdom[best], other)) return NoBlock;
	}
	return best;
}

}

void DiagnoseBarrierUniformity(const Decoder::Program& decoded, const CFG::Graph& cfg,
                               const Program& program, ShaderStageInputInfo input) {
	const auto* workgroup = ShaderWorkgroupInput(program.stage, input);
	if (program.stage != ShaderType::TessellationControl && workgroup == nullptr) return;
	if (workgroup != nullptr) {
		uint32_t remaining = program.wave_size;
		bool     one_wave  = true;
		for (size_t axis = 0; axis < 3u; axis++) {
			const auto fallback  = axis < 2u ? 2u : 1u;
			const auto dimension = workgroup->threads_num[axis] != 0u ? workgroup->threads_num[axis] : fallback;
			if (dimension > remaining) {
				one_wave = false;
				break;
			}
			remaining /= dimension;
		}
		if (one_wave) return;
	}
	if (std::ranges::none_of(decoded.instructions, [](const Decoder::Instruction& inst) {
		return inst.opcode == Decoder::Opcode::S_BARRIER;
	})) return;

	const size_t block_count = program.blocks.size();
	if (block_count == 0) return;
	const size_t exit = block_count;
	std::unordered_map<uint32_t, const CFG::BasicBlock*> cfg_blocks;
	for (const auto& block: cfg.blocks) cfg_blocks.emplace(block.id, &block);
	std::unordered_map<const Block*, size_t> block_indices;
	for (size_t index = 0; index < block_count; index++) block_indices.emplace(program.blocks[index], index);

	std::vector<std::vector<uint32_t>> barrier_pcs(block_count);
	bool                               has_barrier = false;
	for (size_t index = 0; index < block_count; index++) {
		const auto* block = program.blocks[index];
		if (std::ranges::none_of(*block, [](const Inst& inst) {
			return inst.GetOpcode() == ValueOpcode::Barrier;
		})) continue;
		const auto found = cfg_blocks.find(block->id);
		if (found == cfg_blocks.end()) continue;
		const auto* source = found->second;
		for (size_t at = source->inst_begin; at < source->inst_end && at < decoded.instructions.size(); at++) {
			const auto& inst = decoded.instructions[at];
			if (inst.opcode == Decoder::Opcode::S_BARRIER) barrier_pcs[index].push_back(inst.pc);
		}
		has_barrier |= !barrier_pcs[index].empty();
	}
	if (!has_barrier) return;

	std::vector<std::vector<size_t>> successors(block_count + 1u);
	std::vector<std::vector<size_t>> predecessors(block_count + 1u);
	for (size_t index = 0; index < block_count; index++) {
		for (const auto* successor: program.blocks[index]->ImmSuccessors()) {
			const auto found = block_indices.find(successor);
			if (found != block_indices.end()) successors[index].push_back(found->second);
		}
		if (successors[index].empty()) successors[index].push_back(exit);
		for (const auto successor: successors[index]) predecessors[successor].push_back(index);
	}

	std::vector<uint8_t> reachable(block_count + 1u);
	std::vector<size_t>  work {0};
	while (!work.empty()) {
		const auto block = work.back();
		work.pop_back();
		if (reachable[block] != 0) continue;
		reachable[block] = 1;
		for (const auto successor: successors[block]) work.push_back(successor);
	}

	std::vector<uint8_t> possible(block_count);
	bool dispatcher = program.dispatcher_fallback;
	for (size_t index = 0; index < block_count; index++) {
		if (reachable[index] == 0) continue;
		const auto kind = program.blocks[index]->terminator.kind;
		if (kind == CFG::TerminatorKind::IndirectBranch || kind == CFG::TerminatorKind::Unsupported) dispatcher = true;
	}
	if (!dispatcher) {
		bool uncertain_branch = false;
		for (size_t index = 0; index < block_count; index++) {
			if (reachable[index] == 0 || program.blocks[index]->terminator.kind != CFG::TerminatorKind::ConditionalBranch ||
			    successors[index].size() < 2u) continue;
			const auto condition = program.blocks[index]->condition.Resolve();
			uncertain_branch |= !condition.IsImmediate() || condition.GetType() != Type::U1;
		}
		if (!uncertain_branch) return;
		if (block_count > 1024u) dispatcher = true;
	}
	if (dispatcher) {
		for (size_t index = 0; index < block_count; index++) possible[index] = reachable[index];
	} else {
		std::vector<uint8_t> can_exit(block_count + 1u);
		work = {exit};
		while (!work.empty()) {
			const auto block = work.back();
			work.pop_back();
			if (can_exit[block] != 0) continue;
			can_exit[block] = 1;
			for (const auto predecessor: predecessors[block]) work.push_back(predecessor);
		}
		std::vector<uint8_t> can_reach_nonexit(block_count + 1u);
		work.clear();
		for (size_t index = 0; index < block_count; index++) {
			if (can_exit[index] == 0) work.push_back(index);
		}
		while (!work.empty()) {
			const auto block = work.back();
			work.pop_back();
			if (can_reach_nonexit[block] != 0) continue;
			can_reach_nonexit[block] = 1;
			for (const auto predecessor: predecessors[block]) work.push_back(predecessor);
		}

		const size_t words = (block_count + 1u + 63u) / 64u;
		std::vector<uint64_t> all(words, UINT64_MAX);
		all.back() &= UINT64_MAX >> (words * 64u - block_count - 1u);
		std::vector<std::vector<uint64_t>> postdom(block_count + 1u, all);
		postdom[exit].assign(words, 0);
		Include(postdom[exit], exit);
		for (bool changed = true; changed;) {
			changed = false;
			for (size_t index = block_count; index-- > 0;) {
				if (can_exit[index] == 0) continue;
				auto next = postdom[successors[index].front()];
				for (size_t successor = 1; successor < successors[index].size(); successor++) {
					for (size_t word = 0; word < words; word++) next[word] &= postdom[successors[index][successor]][word];
				}
				Include(next, index);
				if (next == postdom[index]) continue;
				postdom[index] = std::move(next);
				changed = true;
			}
		}

		for (size_t index = 0; index < block_count; index++) {
			if (reachable[index] == 0) continue;
			const auto* block = program.blocks[index];
			if (block->terminator.kind != CFG::TerminatorKind::ConditionalBranch ||
			    successors[index].size() < 2u) continue;
			const auto condition = block->condition.Resolve();
			if (condition.IsImmediate() && condition.GetType() == Type::U1) continue;
			const auto stop = can_reach_nonexit[index] != 0 ? NoBlock : ImmediatePostdominator(postdom, index);
			std::vector<uint8_t> visited(block_count + 1u);
			work = successors[index];
			while (!work.empty()) {
				const auto at = work.back();
				work.pop_back();
				if (at == exit || at == stop || visited[at] != 0) continue;
				visited[at] = 1;
				possible[at] = 1;
				for (const auto successor: successors[at]) work.push_back(successor);
			}
		}
	}

	std::unordered_set<uint32_t> unique;
	for (size_t index = 0; index < block_count; index++) {
		if (possible[index] == 0) continue;
		for (const auto pc: barrier_pcs[index]) unique.insert(pc);
	}
	std::vector<uint32_t> sorted(unique.begin(), unique.end());
	std::ranges::sort(sorted);
	for (const auto pc: sorted) {
		Common::HackNotice::Report("possible divergent S_BARRIER", "IR::DiagnoseBarrierUniformity",
		                           program.shader_hash, pc);
	}
}

}
