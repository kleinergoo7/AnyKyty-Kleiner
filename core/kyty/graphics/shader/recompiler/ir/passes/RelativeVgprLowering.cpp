#include "graphics/shader/recompiler/ir/passes/RelativeVgprLowering.h"

#include "graphics/shader/recompiler/ir/ShaderIR.h"

#include <algorithm>
#include <map>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Libs::Graphics::ShaderRecompiler::IR {
namespace {

using Slots = std::unordered_map<uint32_t, Value>;

struct Match {
	Value    index;
	uint32_t offset = 0;
};

uint32_t FlagBase(uint64_t flags) {
	return static_cast<uint32_t>((flags >> 24u) & 0xffu);
}

std::optional<Match> IndexMatch(Value condition) {
	const auto* inst = condition.Resolve().TryInstruction();
	if (inst == nullptr || inst->GetOpcode() != ValueOpcode::IEqual32) return std::nullopt;
	const auto offset = inst->Arg(1).Resolve();
	if (!offset.IsImmediate()) return std::nullopt;
	return Match {inst->Arg(0).Resolve(), offset.U32()};
}

bool IsMarked(const Inst* inst, bool write) {
	if (inst == nullptr || inst->GetOpcode() != ValueOpcode::SelectU32) return false;
	const auto flags = inst->Flags<uint64_t>();
	return (flags & RelativeVgprMark) != 0 && ((flags & RelativeVgprWrite) != 0) == write;
}

std::optional<uint32_t> PhiRegister(const Inst& inst) {
	if (inst.GetOpcode() != ValueOpcode::Phi) return std::nullopt;
	const auto flags = inst.Flags<uint64_t>();
	if ((flags & RelativeVgprMark) == 0) return std::nullopt;
	return static_cast<uint32_t>((flags >> 40u) & 0xffu);
}

struct ReadSite {
	uint32_t           base = 0;
	Value              index;
	std::vector<Value> registers;
};

std::optional<ReadSite> MatchRead(Inst& head) {
	if (std::ranges::any_of(head.Uses(), [&](const Use& use) { return use.operand == 2 && IsMarked(use.user, false); })) {
		return std::nullopt;
	}
	const auto                        flags = head.Flags<uint64_t>();
	const auto                        steps = static_cast<uint32_t>((flags >> 32u) & 0xffffu);
	ReadSite                          site {.base = FlagBase(flags)};
	std::vector<std::optional<Value>> present(steps + 1u);
	Inst*                             select = &head;
	uint32_t                          below  = steps + 1u;
	Value                             bottom;
	while (true) {
		const auto match = IndexMatch(select->Arg(0));
		if (!match || match->offset == 0 || match->offset >= below ||
		    (below != steps + 1u && !(match->index == site.index))) {
			return std::nullopt;
		}
		site.index             = match->index;
		below                  = match->offset;
		present[match->offset] = select->Arg(1).Resolve();
		const auto next        = select->Arg(2).Resolve();
		auto*      next_select = next.TryInstruction();
		if (!IsMarked(next_select, false) || next_select->Uses().size() != 1u ||
		    FlagBase(next_select->Flags<uint64_t>()) != site.base) {
			bottom = next;
			break;
		}
		select = next_select;
	}
	site.registers.resize(steps + 1u, bottom);
	for (uint32_t offset = 1; offset <= steps; offset++) {
		if (present[offset]) site.registers[offset] = *present[offset];
	}
	return site;
}

struct WriteSite {
	uint32_t           base = 0;
	std::vector<Inst*> selects;
	Value              index;
	Value              exec;
	Value              value;
};

std::optional<WriteSite> MatchWrite(Block::iterator first, Block::iterator end) {
	const auto flags = first->Flags<uint64_t>();
	const auto site  = static_cast<uint32_t>(flags & 0xffffffu);
	const auto count = static_cast<uint32_t>((flags >> 48u) & 0x3fffu);
	WriteSite  write {.base = FlagBase(flags), .selects = std::vector<Inst*>(count, nullptr)};
	bool       seen = false;
	for (auto it = first; it != end; ++it) {
		if (!IsMarked(&*it, true) || static_cast<uint32_t>(it->Flags<uint64_t>() & 0xffffffu) != site ||
		    FlagBase(it->Flags<uint64_t>()) != write.base) {
			continue;
		}
		const auto offset = static_cast<uint32_t>((it->Flags<uint64_t>() >> 32u) & 0xffffu);
		if (offset >= count || write.selects[offset] != nullptr) return std::nullopt;
		auto        condition = it->Arg(0).Resolve();
		Value       exec      = Value(true);
		const auto* both      = condition.TryInstruction();
		if (both != nullptr && both->GetOpcode() == ValueOpcode::LogicalAnd) {
			exec      = both->Arg(0).Resolve();
			condition = both->Arg(1).Resolve();
		}
		const auto match = IndexMatch(condition);
		const auto value = it->Arg(1).Resolve();
		if (!match || match->offset != offset ||
		    (seen && (!(match->index == write.index) || !(exec == write.exec) || !(value == write.value)))) {
			return std::nullopt;
		}
		write.index           = match->index;
		write.exec            = exec;
		write.value           = value;
		write.selects[offset] = &*it;
		seen                  = true;
	}
	return seen ? std::optional<WriteSite>(write) : std::nullopt;
}

struct Window {
	uint32_t                     end    = 0;
	bool                         writes = false;
	std::unordered_set<uint32_t> registers;
};

Window FindWindow(const Program& program) {
	Window window;
	for (const auto* block: program.blocks) {
		for (const auto& inst: *block) {
			if (inst.GetOpcode() != ValueOpcode::SelectU32) continue;
			const auto flags = inst.Flags<uint64_t>();
			if ((flags & RelativeVgprMark) == 0) continue;
			const auto base  = FlagBase(flags);
			const auto count = (flags & RelativeVgprWrite) != 0 ? static_cast<uint32_t>((flags >> 48u) & 0x3fffu)
			                                                    : static_cast<uint32_t>((flags >> 32u) & 0xffffu) + 1u;
			for (uint32_t reg = base; reg < base + count; reg++) window.registers.insert(reg);
			window.writes = window.writes || (flags & RelativeVgprWrite) != 0;
			window.end = std::max(window.end, base + count);
		}
	}
	return window;
}

std::vector<Block*> ReversePostorder(Block* entry) {
	std::vector<Block*>                    order;
	std::unordered_set<const Block*>       visited {entry};
	std::vector<std::pair<Block*, size_t>> stack {{entry, 0u}};
	while (!stack.empty()) {
		auto [block, next]    = stack.back();
		const auto successors = block->ImmSuccessors();
		if (next == successors.size()) {
			order.push_back(block);
			stack.pop_back();
			continue;
		}
		stack.back().second++;
		if (visited.insert(successors[next]).second) stack.emplace_back(successors[next], 0u);
	}
	std::ranges::reverse(order);
	return order;
}

struct Dominators {
	std::vector<Block*>                        order;
	std::unordered_map<const Block*, uint32_t> index;
	std::vector<uint32_t>                      parent;

	bool Dominates(const Block* dominator, const Block* block) const {
		const auto top = index.find(dominator);
		const auto at  = index.find(block);
		if (top == index.end() || at == index.end()) return false;
		auto position = at->second;
		while (position > top->second) position = parent[position];
		return position == top->second;
	}
};

Dominators FindDominators(const Program& program) {
	Dominators dominators;
	if (program.blocks.empty()) return dominators;
	dominators.order = ReversePostorder(program.blocks.front());
	for (uint32_t i = 0; i < dominators.order.size(); i++) dominators.index.emplace(dominators.order[i], i);
	auto& parent = dominators.parent;
	parent.assign(dominators.order.size(), UINT32_MAX);
	parent[0]            = 0;
	const auto intersect = [&](uint32_t left, uint32_t right) {
		while (left != right) {
			while (left > right) left = parent[left];
			while (right > left) right = parent[right];
		}
		return left;
	};
	for (bool changed = true; changed;) {
		changed = false;
		for (uint32_t i = 1; i < dominators.order.size(); i++) {
			auto dominator = UINT32_MAX;
			for (const auto* predecessor: dominators.order[i]->ImmPredecessors()) {
				const auto found = dominators.index.find(predecessor);
				if (found == dominators.index.end() || parent[found->second] == UINT32_MAX) continue;
				dominator = dominator == UINT32_MAX ? found->second : intersect(found->second, dominator);
			}
			if (parent[i] == dominator) continue;
			parent[i] = dominator;
			changed   = true;
		}
	}
	return dominators;
}

struct Loop {
	Block*                           preheader = nullptr;
	std::unordered_set<const Block*> blocks;
};

std::vector<Loop> FindLoops(const Dominators& dominators) {
	std::vector<Loop> loops;
	for (auto* header: dominators.order) {
		std::vector<Block*> pending;
		for (auto* predecessor: header->ImmPredecessors()) {
			if (dominators.Dominates(header, predecessor)) pending.push_back(predecessor);
		}
		if (pending.empty()) continue;
		Loop loop {.blocks = {header}};
		while (!pending.empty()) {
			auto* block = pending.back();
			pending.pop_back();
			if (!loop.blocks.insert(block).second) continue;
			for (auto* predecessor: block->ImmPredecessors()) pending.push_back(predecessor);
		}
		for (auto* predecessor: header->ImmPredecessors()) {
			if (loop.blocks.contains(predecessor)) continue;
			if (loop.preheader != nullptr || predecessor->ImmSuccessors().size() != 1u) {
				loop.preheader = nullptr;
				break;
			}
			loop.preheader = predecessor;
		}
		if (loop.preheader != nullptr) loops.push_back(std::move(loop));
	}
	return loops;
}

}

uint32_t LowerRelativeVgprs(Program& program) {
	if (program.stage == ShaderType::Pixel) return 0;
	const auto window = FindWindow(program);
	if (window.end == 0) return 0;
	const auto spare = window.end;

	std::vector<std::pair<Block*, Block::iterator>>                         phis;
	std::unordered_map<const Block*, Block::iterator>                      bodies;
	std::unordered_map<const Block*, std::unordered_map<uint32_t, Value>> incoming_by_edge;
	std::unordered_set<uint32_t>                                           split_registers;
	for (auto* block: program.blocks) {
		if (!window.writes) break;
		auto& instructions = block->Instructions();
		auto  body         = std::ranges::find_if(instructions, [](const Inst& inst) {
			return inst.GetOpcode() != ValueOpcode::Phi && inst.GetOpcode() != ValueOpcode::Identity;
		});
		bodies.emplace(block, body);
		for (auto it = instructions.begin(); it != body; ++it) {
			const auto reg = PhiRegister(*it);
			if (!reg || !window.registers.contains(*reg)) continue;
			phis.emplace_back(block, it);
			for (size_t index = 0; index < it->NumArgs(); index++) {
				const auto incoming = it->Arg(index).Resolve();
				const auto [found, inserted] = incoming_by_edge[it->PhiBlock(index)].try_emplace(*reg, incoming);
				if (!inserted && !(found->second == incoming)) split_registers.insert(*reg);
			}
		}
	}

	uint32_t                                                                   lowered = 0;
	std::unordered_map<const Block*, Slots>                                    entry;
	std::unordered_map<const Block*, std::vector<std::pair<uint32_t, Value>>> outgoing;
	for (auto& [block, it]: phis) {
		const auto reg = *PhiRegister(*it);
		if (split_registers.contains(reg)) continue;
		for (size_t index = 0; index < it->NumArgs(); index++) {
			outgoing[it->PhiBlock(index)].emplace_back(reg, it->Arg(index));
		}
		const auto loaded =
		    Value(&*block->PrependNewInst(bodies.at(block), ValueOpcode::LoadRelativeVgpr, {Value(reg)}));
		entry[block][reg] = loaded;
		it->SetFlags(it->Flags<Type>());
		it->ReplaceUsesWith(loaded);
		lowered++;
	}

	std::unordered_map<const Inst*, Value> replaced;
	std::unordered_map<const Inst*, Value> lowered_as;
	const auto identity = [&](Value value) {
		value = value.Resolve();
		if (const auto* inst = value.TryInstruction(); inst != nullptr) {
			if (const auto found = replaced.find(inst); found != replaced.end()) return found->second;
		}
		return value;
	};
	const auto current = [&](Value value) {
		if (const auto* inst = value.TryInstruction(); inst != nullptr) {
			if (const auto found = lowered_as.find(inst); found != lowered_as.end()) return found->second;
		}
		return value;
	};
	using Touched = std::vector<std::pair<uint32_t, std::optional<Value>>>;
	std::unordered_map<const Block*, std::vector<std::pair<uint32_t, Value>>> hoisted;
	const auto walk = [&](Block* block, Slots stored, bool apply, Touched* touched) {
		std::unordered_set<const Inst*> written;
		const auto sync = [&](Block::iterator at, uint32_t slot, Value value) {
			const auto known = identity(value);
			if (touched != nullptr) touched->emplace_back(slot, known);
			const auto found = stored.find(slot);
			if (found != stored.end() && found->second == known) return;
			if (apply) block->PrependNewInst(at, ValueOpcode::StoreRelativeVgpr, {Value(slot), value});
			stored[slot] = known;
		};
		const auto emit = [&](Block::iterator at, ValueOpcode opcode, std::initializer_list<Value> args) {
			return Value(&*block->PrependNewInst(at, opcode, args));
		};
		auto& instructions = block->Instructions();
		for (auto it = instructions.begin(); it != instructions.end(); ++it) {
			if (it->GetOpcode() != ValueOpcode::SelectU32 || written.contains(&*it)) continue;
			const auto flags = it->Flags<uint64_t>();
			if ((flags & RelativeVgprMark) == 0) continue;
			if ((flags & RelativeVgprWrite) == 0) {
				const auto read = MatchRead(*it);
				if (!read) continue;
				const auto count = static_cast<uint32_t>(read->registers.size());
				for (uint32_t offset = 0; offset < count; offset++) {
					sync(it, read->base + offset, read->registers[offset]);
				}
				if (!apply) continue;
				const auto in_range = emit(it, ValueOpcode::ULessThan32, {read->index, Value(count)});
				const auto shifted  = emit(it, ValueOpcode::IAdd32, {read->index, Value(read->base)});
				const auto slot     = emit(it, ValueOpcode::SelectU32, {in_range, shifted, Value(read->base)});
				const auto loaded   = emit(it, ValueOpcode::LoadRelativeVgpr, {slot});
				replaced.emplace(loaded.TryInstruction(), Value(&*it));
				lowered_as.emplace(&*it, loaded);
				it->SetFlags(uint64_t {0});
				it->ReplaceUsesWith(loaded);
				lowered++;
				continue;
			}
			const auto write = MatchWrite(it, instructions.end());
			if (!write) continue;
			const auto count = static_cast<uint32_t>(write->selects.size());
			for (uint32_t offset = 0; offset < count; offset++) {
				if (write->selects[offset] != nullptr) {
					written.insert(write->selects[offset]);
					sync(it, write->base + offset, write->selects[offset]->Arg(2).Resolve());
				}
			}
			if (apply) {
				const auto in_range = emit(it, ValueOpcode::ULessThan32, {write->index, Value(count)});
				const auto active   = emit(it, ValueOpcode::LogicalAnd, {write->exec, in_range});
				const auto shifted  = emit(it, ValueOpcode::IAdd32, {write->index, Value(write->base)});
				const auto slot     = emit(it, ValueOpcode::SelectU32, {active, shifted, Value(spare)});
				block->PrependNewInst(it, ValueOpcode::StoreRelativeVgpr, {slot, write->value});
			}
			for (uint32_t offset = 0; offset < count; offset++) {
				const auto reg = write->base + offset;
				auto*      select = write->selects[offset];
				if (touched != nullptr) touched->emplace_back(reg, std::nullopt);
				if (select == nullptr) {
					stored.erase(reg);
					continue;
				}
				stored[reg] = Value(select);
				if (!apply) continue;
				const auto loaded = emit(it, ValueOpcode::LoadRelativeVgpr, {Value(reg)});
				replaced.emplace(loaded.TryInstruction(), Value(select));
				lowered_as.emplace(select, loaded);
				select->SetFlags(uint64_t {0});
				select->ReplaceUsesWith(loaded);
			}
			if (apply) lowered++;
		}
		if (const auto found = hoisted.find(block); found != hoisted.end()) {
			for (const auto& [slot, value]: found->second) sync(block->end(), slot, current(value));
		}
		if (const auto found = outgoing.find(block); found != outgoing.end()) {
			for (const auto& [reg, incoming]: found->second) {
				sync(block->end(), reg, incoming.Resolve());
			}
		}
		return stored;
	};

	const std::unordered_set<const Block*>   listed(program.blocks.begin(), program.blocks.end());
	std::unordered_map<const Block*, Slots> exit_state;
	const auto known_on_entry = [&](const Block* block) {
		Slots stored;
		bool  first = true;
		for (const auto* predecessor: block->ImmPredecessors()) {
			if (!listed.contains(predecessor)) {
				stored.clear();
				break;
			}
			const auto found = exit_state.find(predecessor);
			if (found == exit_state.end()) continue;
			if (first) {
				stored = found->second;
				first  = false;
				continue;
			}
			std::erase_if(stored, [&](const auto& item) {
				const auto other = found->second.find(item.first);
				return other == found->second.end() || !(other->second == item.second);
			});
		}
		for (const auto& [slot, value]: entry[block]) stored.insert_or_assign(slot, value);
		return stored;
	};
	std::unordered_map<const Block*, Touched> touched;
	for (auto* block: program.blocks) static_cast<void>(walk(block, {}, false, &touched[block]));
	const auto dominators = FindDominators(program);
	for (const auto& loop: FindLoops(dominators)) {
		if (!listed.contains(loop.preheader)) continue;
		std::map<uint32_t, std::optional<Value>> slots;
		for (const auto* block: loop.blocks) {
			if (const auto found = touched.find(block); found != touched.end()) {
				for (const auto& [slot, value]: found->second) {
					const auto [at, inserted] = slots.try_emplace(slot, value);
					if (!inserted && at->second != value) at->second.reset();
				}
			}
			if (const auto found = entry.find(block); found != entry.end()) {
				for (const auto& item: found->second) slots.insert_or_assign(item.first, std::nullopt);
			}
		}
		for (const auto& [slot, value]: slots) {
			if (!value) continue;
			const auto* inst = value->TryInstruction();
			if (inst != nullptr && !dominators.Dominates(inst->Parent(), loop.preheader)) continue;
			hoisted[loop.preheader].emplace_back(slot, *value);
		}
	}

	for (bool changed = true; changed;) {
		changed = false;
		for (auto* block: program.blocks) {
			auto state = walk(block, known_on_entry(block), false, nullptr);
			const auto found = exit_state.find(block);
			if (found != exit_state.end() && found->second == state) continue;
			exit_state.insert_or_assign(block, std::move(state));
			changed = true;
		}
	}
	std::unordered_map<const Block*, Slots> on_entry;
	for (auto* block: program.blocks) on_entry.emplace(block, known_on_entry(block));
	for (auto* block: program.blocks) static_cast<void>(walk(block, std::move(on_entry.at(block)), true, nullptr));
	program.relative_vgpr_dwords = spare + 1u;
	return lowered;
}

}
