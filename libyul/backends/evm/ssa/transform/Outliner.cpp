/*
	This file is part of solidity.

	solidity is free software: you can redistribute it and/or modify
	it under the terms of the GNU General Public License as published by
	the Free Software Foundation, either version 3 of the License, or
	(at your option) any later version.

	solidity is distributed in the hope that it will be useful,
	but WITHOUT ANY WARRANTY; without even the implied warranty of
	MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
	GNU General Public License for more details.

	You should have received a copy of the GNU General Public License
	along with solidity.  If not, see <http://www.gnu.org/licenses/>.
*/
// SPDX-License-Identifier: GPL-3.0

#include <libyul/backends/evm/ssa/transform/Outliner.h>

#include <libyul/backends/evm/ssa/ControlFlowGraphs.h>

#include <range/v3/view/enumerate.hpp>

#include <unordered_set>

#include "range/v3/view/map.hpp"

using namespace solidity;
using namespace solidity::yul;
using namespace solidity::yul::ssa;

namespace
{
struct BlockIdentifier
{
	ControlFlowGraphs::FunctionGraphID graphId;
	BlockId blockId;

	bool operator==(const BlockIdentifier& other) const
    {
        return graphId == other.graphId && blockId == other.blockId;
    }
};

struct BlockIdentifierHasher
{
	std::size_t operator()(BlockIdentifier const& v) const noexcept
    {
        std::size_t const h1 = std::hash<ControlFlowGraphs::FunctionGraphID>{}(v.graphId);
        std::size_t const h2 = std::hash<BlockId::ValueType>{}(v.blockId.value);

        // Standard hash combine
        return h1 ^ (h2 + 0x9e3779b97f4a7c15ULL + (h1 << 6) + (h1 >> 2));
    }
};

class Deduplicator
{
public:
	explicit Deduplicator(ControlFlowGraphs const & _cfgs) : program(_cfgs) {}
	void run();
	auto const & getEquivalenceClasses() const { return equivalenceClasses; }
private:
	void processBlock(BlockIdentifier);
	[[nodiscard]]
	bool isRevertBlock(BlockIdentifier) const;
	[[nodiscard]]
	bool isDeterministic(BlockIdentifier) const;
	[[nodiscard]]
	BlockIdentifier findRepresentative(BlockIdentifier) const;
	[[nodiscard]]
	bool areEquivalent(BlockIdentifier, BlockIdentifier) const;

	ControlFlowGraphs const & program;
	std::unordered_map<BlockIdentifier, std::vector<BlockIdentifier>, BlockIdentifierHasher> equivalenceClasses;
};

bool Deduplicator::isRevertBlock(BlockIdentifier _identifier) const
{
	auto const & [gid, bid] = _identifier;
	yulAssert(gid < program.functionGraphs.size());
	auto const & cfg = *program.functionGraphs[gid];
	auto const& block = cfg.block(bid);
	if (not block.isTerminationBlock())
		return false;
	if (block.instructions.empty())
		return false;
	auto const& inst = cfg.inst(block.instructions.back());
	if (inst.opcode != InstOpcode::BuiltinCall)
		return false;
	auto const& builtin = cfg.builtinPayload(block.instructions.back());
	auto const& maybeEVMInstruction = cfg.evmDialect.builtin(builtin.builtin).instruction;
	if (not maybeEVMInstruction)
		return false;
	if (maybeEVMInstruction.value() != evmasm::Instruction::REVERT)
		return false;
	return true;
}

bool Deduplicator::isDeterministic(BlockIdentifier _identifier) const
{
	yulAssert(_identifier.graphId < program.functionGraphs.size());
	auto const & cfg = *program.functionGraphs[_identifier.graphId];
	auto const & block = cfg.block(_identifier.blockId);
	std::unordered_set<InstId::ValueType> allowed;
	for (auto const instId: block.instructions)
	{
		auto const& instruction = cfg.inst(instId);
		switch (instruction.opcode)
		{
			case InstOpcode::FunctionArg:
			case InstOpcode::Phi:
			case InstOpcode::Upsilon:
				return false;
			case InstOpcode::Const:
			case InstOpcode::MemoryGuard:
			case InstOpcode::Nop:
			case InstOpcode::Tombstone:
			case InstOpcode::Unreachable:
				{ break; /* These instructions are deterministic */}
			case InstOpcode::Projection:
			{
				allowed.insert(instId.value);
				break; // Projection are deterministic if the corresponding call is deterministic
			}
			case InstOpcode::BuiltinCall:
			case InstOpcode::Call:
			case InstOpcode::Identity:
			{
				// Check if arguments are constants or instructions we have seen before in this block
				bool const deterministic = ranges::all_of(instruction.inputs, [&](InstId const arg) {
					return cfg.isLiteral(arg) || allowed.contains(arg.value);
				});
				if (!deterministic)
					return false;
				allowed.insert(instId.value);
				break;
			}
		}
	}
	return true;
}

bool Deduplicator::areEquivalent(BlockIdentifier const _bid1, BlockIdentifier const _bid2) const
{
	auto const& cfg1 = *program.functionGraphs[_bid1.graphId];
	auto const& cfg2 = *program.functionGraphs[_bid2.graphId];
	auto const& block1 = cfg1.block(_bid1.blockId);
	auto const& block2 = cfg2.block(_bid2.blockId);

	if (block1.instructions.size() != block2.instructions.size())
		return false;

	std::unordered_map<InstId::ValueType, InstId::ValueType> instMapping;
	auto knownToBeEquivalent = [&](auto const& idPair) {
		auto && [id1, id2] = idPair;
		if (id1 == id2)
			return true;
		auto const it = instMapping.find(id1.value);
		return it != instMapping.end() && it->second == id2.value;
	};

	for (auto&& [iid1, iid2] : ranges::views::zip(block1.instructions, block2.instructions))
	{
		auto const& inst1 = cfg1.inst(iid1);
		auto const& inst2 = cfg2.inst(iid2);
		if (inst1.opcode != inst2.opcode)
			return false;
		switch (inst1.opcode)
		{
			case InstOpcode::FunctionArg:
			case InstOpcode::Phi:
			case InstOpcode::Upsilon:
				yulAssert(false, "Blocks with these instructions should have been excluded");
			case InstOpcode::MemoryGuard:
			case InstOpcode::Nop:
			case InstOpcode::Tombstone:
			case InstOpcode::Unreachable:
			{
				yulAssert(inst1.inputs.empty());
				break;
			}
			case InstOpcode::Projection:
			{
				instMapping.insert({iid1.value, iid2.value});
				break; /* We check equivalence of the corresponding function call */
			}
			case InstOpcode::Const:
			{
				if (iid1 != iid2)
					return false;
				break;
			}
			case InstOpcode::Identity:
			case InstOpcode::BuiltinCall:
			case InstOpcode::Call:
			{
				yulAssert(inst1.inputs.size() == inst2.inputs.size());
				bool const inputsEquiv = ranges::all_of(ranges::views::zip(inst1.inputs, inst2.inputs), knownToBeEquivalent);
				if (!inputsEquiv)
					return false;
				instMapping.insert({iid1.value, iid2.value});
				break;
			}
		}
	}
	return true;
}

BlockIdentifier Deduplicator::findRepresentative(BlockIdentifier const _identifier) const
{
	for (BlockIdentifier const other : equivalenceClasses | ranges::views::keys)
	{
		if (areEquivalent(_identifier, other))
			return other;
	}
	return _identifier;
}

void Deduplicator::processBlock(BlockIdentifier _identifier)
{
	// For now, we are only interested in reverting blocks
	if (!isRevertBlock(_identifier))
		return;
	// For now, we are only interested in blocks that are deterministic, i.e., independent of the program's state
	if (!isDeterministic(_identifier))
		return;
	// Does it already have known representative?
	auto const representative = findRepresentative(_identifier);
	if (representative == _identifier)
		equivalenceClasses.insert({_identifier, {}});
	else
		equivalenceClasses.at(representative).push_back(_identifier);
}

void Deduplicator::run()
{
	for (auto const& [id, cfg]: program.functionGraphs | ranges::views::enumerate)
	{
		if (cfg->numBlocks() == 1)
			continue;
		auto const graphId = static_cast<ControlFlowGraphs::FunctionGraphID>(id);
		for (BlockId const blockId: cfg->liveBlocks())
			processBlock({.graphId = graphId, .blockId = blockId});
	}
}

} // namespace

void transform::runOutliner(ControlFlowGraphs& _cfgs)
{
	Deduplicator deduplicator(_cfgs);
	deduplicator.run();
	auto const & equivalenceClasses = deduplicator.getEquivalenceClasses();
	for (auto const& equivClass : equivalenceClasses)
	{
		if (equivClass.second.empty())
			continue;
		auto const& sourceBlockIdentifier = equivClass.first;
		// Create new CFG and add it to the collection
		auto const& evmDialect = _cfgs.mainGraph()->evmDialect;
		auto newCFG = std::make_unique<SSACFG>(evmDialect);
		auto const entryBlockId = newCFG->makeBlock(nullptr);
		newCFG->entry = entryBlockId;
		newCFG->canContinue = false;
		newCFG->exits.insert(entryBlockId);
		newCFG->name = "__revert_" + std::to_string(sourceBlockIdentifier.graphId) + std::to_string(sourceBlockIdentifier.blockId.value); // TODO: How to pick a name for the new function?
		newCFG->numReturns = 0;
		// copy instructions
		auto const& sourceCfg = *_cfgs.functionGraphs[sourceBlockIdentifier.graphId];
		auto const& sourceBlock = sourceCfg.block(sourceBlockIdentifier.blockId);
		std::unordered_map<InstId::ValueType, InstId::ValueType> instMapping;
		for (auto const instId : sourceBlock.instructions)
		{
			auto const& instruction = sourceCfg.inst(instId);
			switch (instruction.opcode)
			{
				case InstOpcode::Nop:
				case InstOpcode::Tombstone:
					break; // No need to copy these
				case InstOpcode::Const:
				{
					/* Const instructions are handled on demand */
					break;
				}
				case InstOpcode::Unreachable:
				case InstOpcode::Phi:
				case InstOpcode::Upsilon:
				case InstOpcode::FunctionArg:
				{
					yulAssert(false, "Instruction should not be present at this stage of outlining");
				}
				case InstOpcode::MemoryGuard:
				{
					newCFG->makeMemoryGuard(entryBlockId);
					break;
				}
				case InstOpcode::Identity:
				case InstOpcode::Projection:
				{
					yulAssert(false, "TODO: Figure out how to handle these");
				}
				case InstOpcode::BuiltinCall:
				case InstOpcode::Call:
				{
					std::vector<InstId> newInputs;
					newInputs.reserve(instruction.inputs.size());
					std::transform(
						instruction.inputs.begin(),
						instruction.inputs.end(),
						std::back_inserter(newInputs),
						[&](InstId const originalInput) {
							if (sourceCfg.isLiteral(originalInput))
							{
								// TODO: Can literals live on the program level?
								auto const & literalPayload = sourceCfg.literalPayload(originalInput);
								InstId newId = newCFG->newLiteral({}, literalPayload);
								instMapping.insert({originalInput.value, newId.value});
							}
							auto const it = instMapping.find(originalInput.value);
							yulAssert(it != instMapping.end());
							return InstId{it->second};
						}
					);
					InstId newId = [&]()
					{
						if (instruction.opcode == InstOpcode::BuiltinCall)
							return newCFG->makeBuiltinCallWithProjections(
								entryBlockId,
								sourceCfg.builtinPayload(instId),
								std::move(newInputs),
								static_cast<InstructionStore::NumReturnsSizeType>(evmDialect.builtin(sourceCfg.builtinPayload(instId).builtin).numReturns),
								{}
							);
						else
							return newCFG->makeCallWithProjections(
								entryBlockId,
								sourceCfg.callPayload(instId),
								std::move(newInputs),
								static_cast<InstructionStore::NumReturnsSizeType>(sourceCfg.callPayload(instId).numReturns),
								{}
							);
						}();
					auto [_, inserted] = instMapping.insert({instId.value, newId.value});
					yulAssert(inserted);
					break;
				}
			}
		}
		auto newGraphId = static_cast<FunctionGraphID>(_cfgs.functionGraphs.size());
		_cfgs.functionGraphs.push_back(std::move(newCFG));

		// Replace all instructions in the corresponding basic block with a function call
		auto replaceWithCall = [&](BlockIdentifier identifier)
		{
			auto&& [graphId, blockId] = identifier;
			auto& cfg = *_cfgs.functionGraphs.at(graphId);
			auto& block = cfg.block(blockId);
			block.instructions.clear();
			cfg.makeCallWithProjections(blockId, {.graphID = newGraphId, .canContinue = false, .numReturns = 0}, {}, 0);
		};
		replaceWithCall(equivClass.first);
		std::for_each(equivClass.second.begin(), equivClass.second.end(), replaceWithCall);
	}
}
