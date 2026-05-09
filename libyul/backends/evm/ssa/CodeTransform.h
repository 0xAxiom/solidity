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

#pragma once

#include <libyul/backends/evm/ssa/PhiInverse.h>
#include <libyul/backends/evm/ssa/Stack.h>
#include <libyul/backends/evm/ssa/StackLayout.h>
#include <libyul/backends/evm/ssa/StackToMemorySpilling.h>

#include <libyul/backends/evm/AbstractAssembly.h>

#include <libevmasm/Instruction.h>

#include <libsolutil/Numeric.h>

#include <fmt/format.h>

#include <cstdlib>
#include <iostream>

namespace solidity::yul
{
struct BuiltinContext;
}
namespace solidity::yul::ssa
{

struct AssemblyCallbacks
{
	void swap(StackDepth const _depth)
	{
		assembly->appendInstruction(evmasm::swapInstruction(static_cast<unsigned>(_depth.value)));
	}

	void pop()
	{
		assembly->appendInstruction(evmasm::Instruction::POP);
	}

	void push(StackSlot const& _slot)
	{
		switch (_slot.kind())
		{
		case StackSlot::Kind::Value:
		{
			auto const id = _slot.value();
			if (cfg->isLiteral(id))
			{
				assembly->appendConstant(cfg->literalPayload(id));
				return;
			}
			if (spilledVariables && spilledVariables->isSpilled(id))
			{
				u256 const addr = spillBaseAddress + u256(32) * spilledVariables->slot(id);
				assembly->appendConstant(addr);
				assembly->appendInstruction(evmasm::Instruction::MLOAD);
				if (std::getenv("SOLC_LOG_SPILL"))
					std::cerr << fmt::format("[spill] mload: cfg='{}' value={} addr={}\n", cfg->name, id, addr.str());
				return;
			}
			yulAssert(false, fmt::format("Tried bringing up non-spilled non-const {}", id));
		}
		case StackSlot::Kind::Junk:
		{
			if (assembly->evmVersion().hasPush0())
				assembly->appendConstant(0);
			else
				assembly->appendInstruction(evmasm::Instruction::CODESIZE);
			return;
		}
		case StackSlot::Kind::FunctionCallReturnLabel:
		{
			auto const instId = callSites->instId(_slot.functionCallReturnLabel());
			yulAssert(returnLabels->count(instId), "FunctionCallReturnLabel not pre-registered before shuffle.");
			assembly->appendLabelReference(returnLabels->at(instId));
			return;
		}
		case StackSlot::Kind::FunctionReturnLabel:
		{
			yulAssert(false, "Cannot produce function return label.");
		}
		}
	}

	void dup(StackDepth const _depth)
	{
		assembly->appendInstruction(evmasm::dupInstruction(static_cast<unsigned>(_depth.value)));
	}

	SSACFG const* cfg{};
	AbstractAssembly* assembly{};
	CallSites const* callSites{};
	std::map<InstId, AbstractAssembly::LabelID> const* returnLabels{};
	/// Spill set decided at layout time. nullptr when this CFG has no spilling.
	SpilledVariables const* spilledVariables{};
	/// Absolute byte address of the first spill slot for this CFG (i.e. the slot at index 0).
	/// Equal to `*controlFlowGraphs.originalMemoryGuard + 32 * spillBases[graphID]`.
	/// Slot `s` lives at `spillBaseAddress + 32 * s`. Zero when this CFG has no spilling.
	u256 spillBaseAddress{};
};
static_assert(StackManipulationCallbackConcept<AssemblyCallbacks>);

class CodeTransform
{
public:
	static void run(
		AbstractAssembly& _assembly,
		ControlFlowGraphs& _controlFlowGraphs,
		ControlFlowGraphsLiveness const& _liveness,
		BuiltinContext& _builtinContext
	);

private:
	using FunctionLabels = std::map<ControlFlowGraphs::FunctionGraphID, AbstractAssembly::LabelID>;

	static FunctionLabels registerFunctionLabels(
		AbstractAssembly& _assembly,
		ControlFlowGraphs const& _controlFlow
	);

	CodeTransform(
		AbstractAssembly& _assembly,
		BuiltinContext& _builtinContext,
		ControlFlowGraphs const& _controlFlow,
		FunctionLabels const& _functionLabels,
		CallSites const& _callSites,
		SSACFG const& _cfg,
		SSACFGStackLayout const& _stackLayout,
		ControlFlowGraphs::FunctionGraphID _graphID);

	void operator()(SSACFG::BlockId _blockId);
	void operator()(InstId _instId, StackData const& _operationInputLayout);
	void operator()(SSACFG::BlockId const& _currentBlock, SSACFG::BasicBlock::MainExit const& _mainExit);
	void operator()(SSACFG::BlockId const& _currentBlock, SSACFG::BasicBlock::ConditionalJump const& _conditionalJump);
	void operator()(SSACFG::BlockId const& _currentBlock, SSACFG::BasicBlock::Jump const& _jump);
	void operator()(SSACFG::BlockId const& _currentBlock, SSACFG::BasicBlock::FunctionReturn const& _functionReturn);
	void operator()(SSACFG::BlockId const& _currentBlock, SSACFG::BasicBlock::Terminated const& _terminated);

	void prepareBlockExitStack(StackData const& _target, PhiInverse const& _phiInverse);

	/// For each spilled phi in `_to`, emit `<materialize v_i>; PUSH addr; MSTORE` on the edge
	/// `_from -> _to`. v_i is the upsilon input from `_from`; materialization picks DUP / PUSH
	/// const / MLOAD depending on whether v_i lives on stack, is a literal, or is itself spilled.
	/// Net EVM stack delta is zero, so the symbolic stack stays consistent.
	void emitSpilledPhiMStores(SSACFG::BlockId _from, SSACFG::BlockId _to);

	AbstractAssembly& m_assembly;
	BuiltinContext& m_builtinContext;
	ControlFlowGraphs const& m_controlFlow;
	FunctionLabels const& m_functionLabels;
	CallSites const& m_callSites;
	SSACFG const& m_cfg;
	SSACFGStackLayout const& m_stackLayout;
	ControlFlowGraphs::FunctionGraphID const m_graphID;

	std::vector<std::uint8_t> m_blockIsTransformed;
	std::vector<AbstractAssembly::LabelID> m_blockLabels;
	AssemblyCallbacks m_assemblyCallbacks;
	StackData m_stackData;
	Stack<AssemblyCallbacks> m_stack;
	std::map<InstId, AbstractAssembly::LabelID> m_returnLabels;
};

}
