#include "graphics/shader/recompiler/ir/passes/SsaRewrite.h"
#include "graphics/shader/recompiler/ir/passes/RelativeVgprLowering.h"

#include <algorithm>
#include <array>
#include <variant>
#include <vector>

namespace Libs::Graphics::ShaderRecompiler::IR {
namespace {

struct ThreadBitScalarReg {
	ScalarReg reg {};
	auto      operator<=>(const ThreadBitScalarReg&) const = default;
};
struct ScalarMaskTag {
	ScalarReg reg {};
	auto      operator<=>(const ScalarMaskTag&) const = default;
};
enum class Flag : uint8_t { Scc, Exec, ExecLo, ExecHi, Vcc, VccLo, VccHi, M0, Count };
static_assert(std::tuple_size_v<decltype(Block::ssa_flag_values)> ==
              static_cast<size_t>(Flag::Count));
struct GotoVariable {
	uint32_t index                                  = 0;
	auto     operator<=>(const GotoVariable&) const = default;
};

using Variable =
    std::variant<ScalarReg, ThreadBitScalarReg, ScalarMaskTag, VectorReg, GotoVariable, Flag>;
struct DefTable {
	void Init(size_t blocks) { block_count = blocks; }

	const Value& Get(Block* block, ScalarReg reg) {
		if (RegIndex(reg) >= NumScalarRegs) {
			EXIT("SSA scalar read index is out of range: %u", RegIndex(reg));
		}
		return block->ssa_sreg_values[RegIndex(reg)];
	}
	void Set(Block* block, ScalarReg reg, Value value) {
		if (RegIndex(reg) >= NumScalarRegs) {
			EXIT("SSA scalar write index is out of range: %u", RegIndex(reg));
		}
		block->ssa_sreg_values[RegIndex(reg)] = value;
	}
	const Value& Get(Block* block, ThreadBitScalarReg value) {
		EXIT_IF(RegIndex(value.reg) >= NumScalarRegs);
		return block->ssa_thread_bit_sreg_values[RegIndex(value.reg)];
	}
	void Set(Block* block, ThreadBitScalarReg value, Value definition) {
		EXIT_IF(RegIndex(value.reg) >= NumScalarRegs);
		block->ssa_thread_bit_sreg_values[RegIndex(value.reg)] = definition;
	}
	const Value& Get(Block* block, ScalarMaskTag value) {
		EXIT_IF(RegIndex(value.reg) >= NumScalarRegs);
		return block->ssa_sreg_mask_tags[RegIndex(value.reg)];
	}
	void Set(Block* block, ScalarMaskTag value, Value definition) {
		EXIT_IF(RegIndex(value.reg) >= NumScalarRegs);
		block->ssa_sreg_mask_tags[RegIndex(value.reg)] = definition;
	}

	const Value& Get(Block* block, VectorReg reg) {
		EXIT_IF(RegIndex(reg) >= NumVectorRegs);
		return block->ssa_vreg_values[RegIndex(reg)];
	}
	void Set(Block* block, VectorReg reg, Value value) {
		EXIT_IF(RegIndex(reg) >= NumVectorRegs);
		block->ssa_vreg_values[RegIndex(reg)] = value;
	}
	const Value& Get(Block* block, GotoVariable value) {
		static const Value empty {};
		if (value.index >= goto_variables.size()) return empty;
		const auto& values = goto_variables[value.index];
		if (values.empty()) return empty;
		return values[block->Definition()];
	}
	void Set(Block* block, GotoVariable value, Value definition) {
		if (value.index >= goto_variables.size()) goto_variables.resize(value.index + 1u);
		auto& values = goto_variables[value.index];
		if (values.empty()) values.resize(block_count);
		values[block->Definition()] = definition;
	}

	const Value& Get(Block* block, Flag flag) {
		return block->ssa_flag_values[static_cast<size_t>(flag)];
	}
	void Set(Block* block, Flag flag, Value value) {
		block->ssa_flag_values[static_cast<size_t>(flag)] = value;
	}

	std::vector<std::vector<Value>> goto_variables;
	size_t                          block_count = 0u;
};

Value InitialValue(ScalarReg) {
	return Value(0u);
}
Value InitialValue(ThreadBitScalarReg) {
	return Value(false);
}
Value InitialValue(ScalarMaskTag) {
	return Value(false);
}
Value InitialValue(VectorReg) {
	return Value(0u);
}
Value InitialValue(GotoVariable) {
	return Value(false);
}

template <typename T>
uint64_t PhiFlags(T variable) {
	const auto type = static_cast<uint32_t>(InitialValue(variable).GetType());
	if constexpr (std::is_same_v<T, VectorReg>) {
		return RelativeVgprPhiFlags(type, RegIndex(variable));
	} else {
		return type;
	}
}
Value InitialValue(Flag flag) {
	const bool u1 = flag == Flag::Scc || flag == Flag::Exec || flag == Flag::Vcc;
	return u1 ? Value(false) : Value(0u);
}

enum class ReadStep { Start, SetValue, PushPhiArgument };

struct ReadState {
	Block*   block = nullptr;
	Value    result;
	Inst*    phi  = nullptr;
	size_t   pred = 0;
	ReadStep step = ReadStep::Start;
};

class Pass {
public:
	explicit Pass(size_t block_count): incomplete_phis(block_count) {
		definitions.Init(block_count);
		stack.reserve(32u);
	}

	template <typename T>
	void Write(T variable, Block* block, Value value) {
		definitions.Set(block, variable, value);
	}

	template <typename T>
	Value Read(T variable, Block* root) {
		if (const auto& def = definitions.Get(root, variable); !def.IsEmpty()) {
			return def;
		}
		stack.clear();
		stack.emplace_back();
		stack.push_back({.block = root});
		const auto prepare_phi = [&]() {
			auto&      state        = stack.back();
			const auto predecessors = state.block->ImmPredecessors();
			if (state.pred == predecessors.size()) {
				const auto result = TryRemoveTrivialPhi(*state.phi, InitialValue(variable));
				const auto block  = state.block;
				stack.pop_back();
				stack.back().result = result;
				Write(variable, block, result);
				return;
			}
			state.step = ReadStep::PushPhiArgument;
			stack.push_back({.block = predecessors[state.pred]});
		};

		do {
			auto& state = stack.back();
			auto* block = state.block;
			switch (state.step) {
				case ReadStep::Start: {
					if (const auto& def = definitions.Get(block, variable); !def.IsEmpty()) {
						stack.pop_back();
						stack.back().result = def;
						break;
					} else if (!block->IsSsaSealed()) {
						auto& phi = *block->PrependNewInst(block->begin(), ValueOpcode::Phi);
						phi.SetFlags(PhiFlags(variable));
						incomplete_phis[block->Definition()].emplace_back(Variable(variable), &phi);
						state.result = Value(&phi);
					} else if (const auto predecessors = block->ImmPredecessors();
					           predecessors.size() == 1) {
						state.step = ReadStep::SetValue;
						stack.push_back({.block = predecessors.front()});
						break;
					} else {
						auto& phi = *block->PrependNewInst(block->begin(), ValueOpcode::Phi);
						phi.SetFlags(PhiFlags(variable));
						Write(variable, block, Value(&phi));
						state.phi = &phi;
						prepare_phi();
						break;
					}
					[[fallthrough]];
				}
				case ReadStep::SetValue: {
					const auto result = state.result;
					Write(variable, block, result);
					stack.pop_back();
					stack.back().result = result;
					break;
				}
				case ReadStep::PushPhiArgument: {
					const auto predecessors = block->ImmPredecessors();
					state.phi->AddPhiOperand(predecessors[state.pred], state.result);
					state.pred++;
					prepare_phi();
					break;
				}
			}
		} while (stack.size() > 1);
		return stack.back().result;
	}

	void Seal(Block* block) {
		auto& phis = incomplete_phis[block->Definition()];
		if (!phis.empty()) {
			if (phis.size() > 1u) {
				std::ranges::sort(phis, [](const auto& lhs, const auto& rhs) {
					return lhs.first < rhs.first;
				});
			}
			for (auto& [variable, phi]: phis) {
				std::visit([&](auto value) { AddPhiOperands(value, *phi, block); }, variable);
			}
			phis.clear();
		}
		block->SsaSeal();
	}

private:
	template <typename T>
	Value AddPhiOperands(T variable, Inst& phi, Block* block) {
		for (auto* predecessor: block->ImmPredecessors()) {
			phi.AddPhiOperand(predecessor, Read(variable, predecessor));
		}
		return TryRemoveTrivialPhi(phi, InitialValue(variable));
	}

	Value TryRemoveTrivialPhi(Inst& phi, Value initial_value) {
		Value same;
		for (size_t index = 0; index < phi.NumArgs(); index++) {
			const auto operand = phi.Arg(index).Resolve();
			if (operand == same || operand == Value(&phi)) {
				continue;
			}
			if (!same.IsEmpty()) {
				return Value(&phi);
			}
			same = operand;
		}
		if (same.IsEmpty()) {
			same = initial_value;
		}
		std::array<Inst*, 8> inline_phis {};
		size_t               inline_count = 0u;
		std::vector<Inst*>   overflow_phis;
		for (const auto& use: phi.Uses()) {
			if (use.user != &phi && use.user->GetOpcode() == ValueOpcode::Phi) {
				if (inline_count < inline_phis.size()) {
					inline_phis[inline_count++] = use.user;
				} else {
					overflow_phis.push_back(use.user);
				}
			}
		}
		phi.ReplaceUsesWith(same);
		for (size_t i = 0; i < inline_count; ++i) {
			if (inline_phis[i]->GetOpcode() == ValueOpcode::Phi) {
				TryRemoveTrivialPhi(*inline_phis[i], initial_value);
			}
		}
		for (auto* user: overflow_phis) {
			if (user->GetOpcode() == ValueOpcode::Phi) {
				TryRemoveTrivialPhi(*user, initial_value);
			}
		}
		return same;
	}

	std::vector<std::vector<std::pair<Variable, Inst*>>> incomplete_phis;
	DefTable                                             definitions;
	std::vector<ReadState>                               stack;
};

void VisitInstruction(Pass& pass, Block* block, Inst& inst) {
	switch (inst.GetOpcode()) {
		case ValueOpcode::SetScalarRegister:
			pass.Write(inst.Arg(0).ScalarRegister(), block, inst.Arg(1));
			break;
		case ValueOpcode::SetThreadBitScalarRegister:
			pass.Write(ThreadBitScalarReg {inst.Arg(0).ScalarRegister()}, block, inst.Arg(1));
			break;
		case ValueOpcode::SetScalarMaskTag:
			pass.Write(ScalarMaskTag {inst.Arg(0).ScalarRegister()}, block, inst.Arg(1));
			break;
		case ValueOpcode::SetVectorRegister:
			pass.Write(inst.Arg(0).VectorRegister(), block, inst.Arg(1));
			break;
		case ValueOpcode::SetGotoVariable:
			pass.Write(GotoVariable {inst.Arg(0).U32()}, block, inst.Arg(1));
			break;
		case ValueOpcode::SetScc: pass.Write(Flag::Scc, block, inst.Arg(0)); break;
		case ValueOpcode::SetExec: pass.Write(Flag::Exec, block, inst.Arg(0)); break;
		case ValueOpcode::SetExecLo: pass.Write(Flag::ExecLo, block, inst.Arg(0)); break;
		case ValueOpcode::SetExecHi: pass.Write(Flag::ExecHi, block, inst.Arg(0)); break;
		case ValueOpcode::SetVcc: pass.Write(Flag::Vcc, block, inst.Arg(0)); break;
		case ValueOpcode::SetVccLo: pass.Write(Flag::VccLo, block, inst.Arg(0)); break;
		case ValueOpcode::SetVccHi: pass.Write(Flag::VccHi, block, inst.Arg(0)); break;
		case ValueOpcode::SetM0: pass.Write(Flag::M0, block, inst.Arg(0)); break;
		case ValueOpcode::GetScalarRegister:
			inst.ReplaceUsesWith(pass.Read(inst.Arg(0).ScalarRegister(), block));
			break;
		case ValueOpcode::GetThreadBitScalarRegister:
			inst.ReplaceUsesWith(
			    pass.Read(ThreadBitScalarReg {inst.Arg(0).ScalarRegister()}, block));
			break;
		case ValueOpcode::GetScalarMaskTag:
			inst.ReplaceUsesWith(pass.Read(ScalarMaskTag {inst.Arg(0).ScalarRegister()}, block));
			break;
		case ValueOpcode::GetVectorRegister:
			inst.ReplaceUsesWith(pass.Read(inst.Arg(0).VectorRegister(), block));
			break;
		case ValueOpcode::GetGotoVariable:
			inst.ReplaceUsesWith(pass.Read(GotoVariable {inst.Arg(0).U32()}, block));
			break;
		case ValueOpcode::GetScc: inst.ReplaceUsesWith(pass.Read(Flag::Scc, block)); break;
		case ValueOpcode::GetExec: inst.ReplaceUsesWith(pass.Read(Flag::Exec, block)); break;
		case ValueOpcode::GetExecLo: inst.ReplaceUsesWith(pass.Read(Flag::ExecLo, block)); break;
		case ValueOpcode::GetExecHi: inst.ReplaceUsesWith(pass.Read(Flag::ExecHi, block)); break;
		case ValueOpcode::GetVcc: inst.ReplaceUsesWith(pass.Read(Flag::Vcc, block)); break;
		case ValueOpcode::GetVccLo: inst.ReplaceUsesWith(pass.Read(Flag::VccLo, block)); break;
		case ValueOpcode::GetVccHi: inst.ReplaceUsesWith(pass.Read(Flag::VccHi, block)); break;
		case ValueOpcode::GetM0: inst.ReplaceUsesWith(pass.Read(Flag::M0, block)); break;
		default: break;
	}
}

}

void RewriteToSsa(const BlockList& blocks) {
	struct DefinitionGuard {
		const BlockList& blocks;
		explicit DefinitionGuard(const BlockList& list): blocks(list) {
			for (uint32_t i = 0; i < blocks.size(); ++i) blocks[i]->SetDefinition(i);
		}
		~DefinitionGuard() {
			for (auto* block: blocks) block->SetDefinition(0u);
		}
	} guard {blocks};

	Pass                pass(blocks.size());
	std::vector<size_t> filled_predecessors(blocks.size(), 0u);
	for (auto* block: blocks) {
		if (block->ImmPredecessors().empty()) {
			pass.Seal(block);
		}
		for (auto& inst: *block) {
			VisitInstruction(pass, block, inst);
		}
		for (auto* successor: block->ImmSuccessors()) {
			if (++filled_predecessors[successor->Definition()] == successor->ImmPredecessors().size()) {
				pass.Seal(successor);
			}
		}
	}
}

}
