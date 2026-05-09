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

#include <libyul/backends/evm/ssa/CodeTransform.h>

#include <libyul/backends/evm/ssa/StackLayoutGenerator.h>
#include <libyul/backends/evm/ssa/StackShuffler.h>
#include <libyul/backends/evm/ssa/StackUtils.h>

#include <libyul/backends/evm/EVMBuiltins.h>

#include <libsolutil/Visitor.h>

#include <range/v3/view/take_last.hpp>
#include <range/v3/view/zip.hpp>

using namespace solidity::yul;
using namespace solidity::yul::ssa;

namespace
{
void assertLayoutCompatibility(StackData const& _layout1, StackData const& _layout2)
{
	auto const compatibility = checkLayoutCompatibility(_layout1, _layout2);
	yulAssert(compatibility.ok(), compatibility.formatErrors());
}
}

void CodeTransform::run
(
	AbstractAssembly& _assembly,
	ControlFlowGraphs& _controlFlowGraphs,
	ControlFlowGraphsLiveness const& _controlFlowLiveness,
	BuiltinContext& _builtinContext
)
{
	yulAssert(!_controlFlowLiveness.cfgLiveness.empty());
	yulAssert(&_controlFlowLiveness.controlFlowGraphs.get() == &_controlFlowGraphs);
	yulAssert(_controlFlowGraphs.functionGraphs.size() == _controlFlowLiveness.cfgLiveness.size());
	if (std::getenv("SOLC_LOG_SPILL"))
		std::cerr << fmt::format(
			"[spill] CodeTransform::run entered: {} CFG(s), memoryguard={}\n",
			_controlFlowGraphs.functionGraphs.size(),
			_controlFlowGraphs.memoryGuard ? _controlFlowGraphs.memoryGuard->str() : std::string("<unset>")
		);
	FunctionLabels const functionLabels = registerFunctionLabels(_assembly, _controlFlowGraphs);

	// Pass 1: produce a stack layout for every CFG. Each layout's spillSet records the values
	// the layout decided to spill to memory.
	std::vector<CallSites> callSitesPerCFG;
	std::vector<SSACFGStackLayout> layouts;
	callSitesPerCFG.reserve(_controlFlowGraphs.functionGraphs.size());
	layouts.reserve(_controlFlowGraphs.functionGraphs.size());
	for (std::size_t functionIndex = 0; functionIndex < _controlFlowGraphs.functionGraphs.size(); ++functionIndex)
	{
		std::unique_ptr<SSACFG> const& functionGraphPtr = _controlFlowGraphs.functionGraphs[functionIndex];
		yulAssert(functionGraphPtr);
		SSACFG const& cfg = *functionGraphPtr;
		auto const& liveness = _controlFlowLiveness.cfgLiveness[functionIndex];
		yulAssert(liveness);
		auto const graphID = static_cast<ControlFlowGraphs::FunctionGraphID>(functionIndex);
		callSitesPerCFG.push_back(gatherCallSites(cfg));
		layouts.push_back(StackLayoutGenerator::generate(*liveness, callSitesPerCFG.back(), graphID));
	}

	// Phi-spill cascade: when a phi v_k is in the spill set, codegen emits `DUP v_i; PUSH addr;
	// MSTORE` at each predecessor edge. The DUP fails when v_i sits at depth > 16 — a constraint
	// the layout shuffler doesn't model. Defensively spill every non-literal upsilon input of a
	// spilled phi (recursing through phi → phi chains). Literals stay un-spilled (push instead of
	// MLOAD); function args inherit the same "logical-only" spill behavior as elsewhere in the
	// pipeline (no MSTORE at function entry today — pre-existing).
	for (std::size_t functionIndex = 0; functionIndex < _controlFlowGraphs.functionGraphs.size(); ++functionIndex)
	{
		SSACFG const& cfg = *_controlFlowGraphs.functionGraphs[functionIndex];
		SpilledVariables& spillSet = layouts[functionIndex].spillSet;
		std::vector<InstId> queue(spillSet.spilledValues().begin(), spillSet.spilledValues().end());
		while (!queue.empty())
		{
			InstId const id = queue.back();
			queue.pop_back();
			if (!cfg.isPhi(id))
				continue;
			// Sweep all upsilons in the CFG targeting this phi.
			for (SSACFG::BlockId blockId{0}; blockId.value < cfg.numBlocks(); ++blockId.value)
				cfg.forEachUpsilon(cfg.block(blockId), [&](InstId const upsId, SSACFG::Inst const& upsInst) {
					if (cfg.upsilonPhi(upsId) != id)
						return;
					InstId const preImage = upsInst.inputs.at(0);
					if (cfg.isLiteral(preImage) || spillSet.isSpilled(preImage))
						return;
					spillSet.spill(preImage);
					queue.push_back(preImage);
					if (std::getenv("SOLC_LOG_SPILL"))
						std::cerr << fmt::format(
							"[spill] cascade: cfg='{}' phi={} preImage={} (now {} in this CFG)\n",
							cfg.name, id, preImage, spillSet.numSpilled()
						);
				});
		}
	}

	// Reserve spill region: capture the original memoryguard, accumulate per-CFG bases, bump
	// `memoryGuard` once. Every existing `MemoryGuard` Inst already reads the bumped value via
	// `*m_controlFlow.memoryGuard`; codegen uses `originalMemoryGuard` for spill addresses.
	{
		std::uint32_t cumulative = 0;
		_controlFlowGraphs.spillBases.assign(layouts.size(), 0);
		for (std::size_t i = 0; i < layouts.size(); ++i)
		{
			_controlFlowGraphs.spillBases[i] = cumulative;
			cumulative += static_cast<std::uint32_t>(layouts[i].spillSet.numSpilled());
		}
		if (cumulative > 0)
		{
			yulAssert(
				_controlFlowGraphs.memoryGuard.has_value(),
				"Spilling requires a memoryguard boundary, but none is set for this subobject."
			);
			_controlFlowGraphs.originalMemoryGuard = _controlFlowGraphs.memoryGuard;
			*_controlFlowGraphs.memoryGuard += u256(cumulative) * 32;
			if (std::getenv("SOLC_LOG_SPILL"))
				std::cerr << fmt::format(
					"[spill] memoryguard bumped: {} -> {} ({} slots reserved across {} CFGs)\n",
					_controlFlowGraphs.originalMemoryGuard->str(),
					_controlFlowGraphs.memoryGuard->str(),
					cumulative,
					layouts.size()
				);
		}
	}

	// Pass 2: codegen using the laid-out stacks and the (possibly bumped) memoryguard.
	for (std::size_t functionIndex = 0; functionIndex < _controlFlowGraphs.functionGraphs.size(); ++functionIndex)
	{
		SSACFG const& cfg = *_controlFlowGraphs.functionGraphs[functionIndex];
		auto const graphID = static_cast<ControlFlowGraphs::FunctionGraphID>(functionIndex);
		CodeTransform transform(
			_assembly,
			_builtinContext,
			_controlFlowGraphs,
			functionLabels,
			callSitesPerCFG[functionIndex],
			cfg,
			layouts[functionIndex],
			graphID
		);
		transform(cfg.entry);
	}
}

CodeTransform::FunctionLabels CodeTransform::registerFunctionLabels(
	AbstractAssembly& _assembly, ControlFlowGraphs const& _controlFlow)
{
	FunctionLabels functionLabels;
	std::set<std::string> assignedFunctionNames;

	for (std::size_t index = 0; index < _controlFlow.functionGraphs.size(); ++index)
	{
		std::unique_ptr<SSACFG> const& functionGraphPtr = _controlFlow.functionGraphs[index];
		yulAssert(functionGraphPtr);
		SSACFG const& functionGraph = *functionGraphPtr;
		if (functionGraph.isMainGraph())
			continue;
		auto const graphID = static_cast<ControlFlowGraphs::FunctionGraphID>(index);
		bool const nameAlreadySeen = !assignedFunctionNames.insert(functionGraph.name).second;
		auto const sourceID = [&]() -> std::optional<std::size_t> {
			if (functionGraph.debugInfo && functionGraph.debugInfo->graphDebugData)
				return functionGraph.debugInfo->graphDebugData->astID;
			return std::nullopt;
		}();
		functionLabels[graphID] = !nameAlreadySeen ?
			_assembly.namedLabel(
				functionGraph.name,
				functionGraph.arguments.size(),
				functionGraph.numReturns,
				sourceID
			) :
			_assembly.newLabelId();
	}
	return functionLabels;
}

CodeTransform::CodeTransform(
	AbstractAssembly& _assembly,
	BuiltinContext& _builtinContext,
	ControlFlowGraphs const& _controlFlow,
	FunctionLabels const& _functionLabels,
	CallSites const& _callSites,
	SSACFG const& _cfg,
	SSACFGStackLayout const& _stackLayout,
	ControlFlowGraphs::FunctionGraphID _graphID
):
	m_assembly(_assembly),
	m_builtinContext(_builtinContext),
	m_controlFlow(_controlFlow),
	m_functionLabels(_functionLabels),
	m_callSites(_callSites),
	m_cfg(_cfg),
	m_stackLayout(_stackLayout),
	m_graphID(_graphID),
	m_blockIsTransformed(_cfg.numBlocks(), false),
	m_blockLabels([this] {
		std::vector<AbstractAssembly::LabelID> blockLabels;
		blockLabels.reserve(m_cfg.numBlocks());
		for (std::size_t i = 0; i < m_cfg.numBlocks(); ++i)
			blockLabels.push_back(m_assembly.newLabelId());
		return blockLabels;
	}()),
	m_assemblyCallbacks{
		.cfg = &_cfg,
		.assembly = &_assembly,
		.callSites = &_callSites,
		.returnLabels = &m_returnLabels,
		.spilledVariables = _stackLayout.spillSet.numSpilled() > 0 ? &_stackLayout.spillSet : nullptr,
		.spillBaseAddress = _stackLayout.spillSet.numSpilled() > 0
			? *_controlFlow.originalMemoryGuard + u256(32) * _controlFlow.spillBases[_graphID]
			: u256(0)
	},
	m_stackData([&]
	{
		auto const& entryLayout = m_stackLayout[m_cfg.entry];
		yulAssert(entryLayout);
		return entryLayout->stackIn;
	}()),
	m_stack(m_stackData, m_assemblyCallbacks)
{
	bool const isFunctionGraph = !m_cfg.isMainGraph();
	if (isFunctionGraph)
	{
		auto const findIt = m_functionLabels.find(_graphID);
		yulAssert(findIt != m_functionLabels.end());
		m_assembly.appendLabel(findIt->second);
		m_assembly.setStackHeight(static_cast<int>(m_cfg.arguments.size()) + (m_cfg.canContinue ? 1 : 0));
	}
	StackData expectedStackTop;
	expectedStackTop.reserve(m_cfg.arguments.size() + (isFunctionGraph && m_cfg.canContinue ? 1 : 0));
	if (isFunctionGraph && m_cfg.canContinue)
		expectedStackTop.push_back(StackSlot::makeFunctionReturnLabel(m_graphID));
	for (auto const& arg: m_cfg.arguments | ranges::views::reverse)
		expectedStackTop.push_back(StackSlot::makeValue(_cfg, arg));
	assertLayoutCompatibility(m_stack.data(), expectedStackTop);
}

void CodeTransform::operator()(SSACFG::BlockId const _blockId)
{
	yulAssert(!m_blockIsTransformed[_blockId.value], "Each block is transformed exactly once.");
	m_blockIsTransformed[_blockId.value] = true;

	m_assembly.appendLabel(m_blockLabels[_blockId.value]);

	auto const& blockLayout = m_stackLayout[_blockId];
	yulAssert(blockLayout);
	assertLayoutCompatibility(m_stack.data(), blockLayout->stackIn);
	yulAssert(static_cast<int>(m_stack.size()) == m_assembly.stackHeight());

	auto const& block = m_cfg.block(_blockId);

	std::size_t operationIndex = 0;
	m_cfg.forEachOperation(block, [&](InstId const instId, SSACFG::Inst const&) {
		yulAssert(operationIndex < blockLayout->operationIn.size());
		auto const& operationInLayout = blockLayout->operationIn[operationIndex];
		(*this)(instId, operationInLayout);
		++operationIndex;
	});
	yulAssert(operationIndex == blockLayout->operationIn.size());

	// Shuffle to the block's exit layout before dispatching the exit.
	// This ensures the condition is on top for ConditionalJump, phi pre-images are
	// in the right positions for jumps, and return values are accessible for FunctionReturn.
	auto const shuffleResult = StackShuffler<AssemblyCallbacks>::shuffle(
		m_stack, blockLayout->exitIn, m_assemblyCallbacks.spilledVariables
	);
	yulAssert(shuffleResult.status == StackShufflerResult::Status::Admissible);

	// handle the block exit
	std::visit(solidity::util::GenericVisitor{ [this, &_blockId](auto const& exit) { (*this)(_blockId, exit); } }, block.exit);
}

void CodeTransform::operator()(InstId _instId, StackData const& _operationInputLayout)
{
	SSACFG::Inst const& _inst = m_cfg.inst(_instId);
	yulAssert(_inst.isOperation());
	bool const isCall = _inst.opcode == InstOpcode::Call;
	bool const hasReturnLabel = isCall && m_cfg.callPayload(_instId).canContinue;

	if (hasReturnLabel)
	{
		auto const [it, inserted] = m_returnLabels.try_emplace(_instId, 0);
		yulAssert(inserted, "Call sites should be unique.");
		it->second = m_assembly.newLabelId();
	}

	// check that the assembly stack height corresponds to the stack size before shuffling
	yulAssert(static_cast<int>(m_stack.size()) == m_assembly.stackHeight());

	// prepare stack for operation
	{
		auto const shuffleResult = StackShuffler<AssemblyCallbacks>::shuffle(
			m_stack, _operationInputLayout, m_assemblyCallbacks.spilledVariables
		);
		yulAssert(shuffleResult.status == StackShufflerResult::Status::Admissible);
	}

	// check that the assembly stack height corresponds to the stack size after shuffling
	yulAssert(static_cast<int>(m_stack.size()) == m_assembly.stackHeight());

	// check that the stack is compatible with the operation input layout
	assertLayoutCompatibility(m_stack.data(), _operationInputLayout);

	// Assert that we have the inputs of the operation on stack top.
	yulAssert(m_stack.size() >= _inst.inputs.size());
	for (auto const& [stackEntry, input]: ranges::views::zip(
		m_stack | ranges::views::take_last(_inst.inputs.size()),
		_inst.inputs
	))
		yulAssert(stackEntry.isValue() && stackEntry.value() == input);

	// if the function can continue (doesn't always abort), make sure we have the correct return label slot in place
	if (hasReturnLabel)
	{
		yulAssert(m_stack.size() > _inst.inputs.size());
		auto const returnLabelSlot = m_stack.slot(StackDepth{_inst.inputs.size()});
		yulAssert(isCall);
		yulAssert(
			returnLabelSlot.isFunctionCallReturnLabel() &&
			m_callSites.instId(returnLabelSlot.functionCallReturnLabel()) == _instId
		);
	}

	// height of the stack sans function return label and operation inputs
	std::size_t const baseHeight = m_stack.size() - _inst.inputs.size() - (hasReturnLabel ? 1 : 0);

	auto const opOriginLocation = [&]() -> langutil::SourceLocation {
		if (m_cfg.debugInfo)
			if (auto const& dbg = m_cfg.debugInfo->instDebugData(_instId))
				return dbg->originLocation;
		return {};
	}();

	// generate code for the operation
	m_assembly.setSourceLocation(opOriginLocation);
	switch (_inst.opcode)
	{
	case InstOpcode::Call:
	{
		SSACFG::Call const& call = m_cfg.callPayload(_instId);
		auto const* returnLabel = solidity::util::valueOrNullptr(m_returnLabels, _instId);
		// check that if we have a return label, the call can continue
		yulAssert(!!returnLabel == call.canContinue);
		SSACFG const* calleeCFG = m_controlFlow.functionGraph(call.graphID);
		yulAssert(calleeCFG);
		m_assembly.appendJumpTo(
			m_functionLabels.at(call.graphID),
			static_cast<int>(calleeCFG->numReturns) - static_cast<int>(calleeCFG->arguments.size()) - (call.canContinue ? 1 : 0),
			AbstractAssembly::JumpType::IntoFunction
		);
		// if we have a return label, append it to assembly and pop the label from the stack
		// it might also be one of the inputs that is popped here but then the label will be popped below with
		// the other inputs
		if (returnLabel)
		{
			m_assembly.appendLabel(*returnLabel);
			m_stack.pop<false>();
		}
		break;
	}
	case InstOpcode::BuiltinCall:
	{
		SSACFG::BuiltinCall const& builtinCall = m_cfg.builtinPayload(_instId);
		auto const& builtin = m_cfg.evmDialect.builtin(builtinCall.builtin);
		// build up the call with transient args to handle literal arguments as needed
		std::vector<Expression> transientArgs;
		transientArgs.reserve(builtin.literalArguments.size());
		auto litIt = builtinCall.literalArguments.begin();
		for (size_t i = 0; i < builtin.literalArguments.size(); ++i)
			if (builtin.literalArgument(i).has_value())
				transientArgs.emplace_back(*litIt++);
			else
				transientArgs.emplace_back(Identifier{});
		FunctionCall const transient{{}, BuiltinName{{}, builtinCall.builtin}, std::move(transientArgs)};
		builtin.generateCode(transient, m_assembly, m_builtinContext);
		break;
	}
	case InstOpcode::MemoryGuard:
	{
		yulAssert(m_controlFlow.memoryGuard.has_value());
		m_assembly.appendConstant(*m_controlFlow.memoryGuard);
		break;
	}
	default:
		yulAssert(false);
	}
	// simulate that the inputs are consumed
	for (size_t i = 0; i < _inst.inputs.size(); ++i)
		m_stack.pop<false>();
	// simulate that the outputs are produced
	auto const numOutputs = m_cfg.numReturnsOf(_instId);
	for (InstId const id: m_cfg.outputsOf(_instId))
		m_stack.push<false>(StackSlot::makeValue(m_cfg, id));

	// For each output the layout decided to spill, emit DUP+PUSH(addr)+MSTORE: write a copy to
	// the reserved memory slot while leaving the original on stack (subsequent shuffles can pop
	// it and bring it back via MLOAD when needed). Net stack delta per spilled output: +0.
	if (m_assemblyCallbacks.spilledVariables)
	{
		std::size_t outputIndex = 0;
		for (InstId const outputId: m_cfg.outputsOf(_instId))
		{
			if (m_assemblyCallbacks.spilledVariables->isSpilled(outputId))
			{
				std::size_t const dupDepth = numOutputs - outputIndex;
				yulAssert(dupDepth >= 1 && dupDepth <= 16, "Spilled output beyond DUP range.");
				m_assembly.appendInstruction(evmasm::dupInstruction(static_cast<unsigned>(dupDepth)));
				u256 const addr =
					m_assemblyCallbacks.spillBaseAddress
					+ u256(32) * m_assemblyCallbacks.spilledVariables->slot(outputId);
				m_assembly.appendConstant(addr);
				m_assembly.appendInstruction(evmasm::Instruction::MSTORE);
				if (std::getenv("SOLC_LOG_SPILL"))
					std::cerr << fmt::format(
						"[spill] mstore: cfg='{}' value={} addr={}\n",
						m_cfg.name, outputId, addr.str()
					);
			}
			++outputIndex;
		}
	}

	yulAssert(m_stack.size() == baseHeight + numOutputs);
	for (auto const& [stackEntry, output]: ranges::views::zip(
		m_stack.data() | ranges::views::take_last(numOutputs),
		m_cfg.outputsOf(_instId)
	))
		yulAssert(stackEntry.isValue() && stackEntry.value() == output);
	yulAssert(
		static_cast<int>(m_stack.size()) == m_assembly.stackHeight(),
		fmt::format("symbolic stack size = {} =/= {} = assembly stack height", m_stack.size(), m_assembly.stackHeight())
	);
}

void CodeTransform::operator()(SSACFG::BlockId const&, SSACFG::BasicBlock::MainExit const&)
{
	yulAssert(static_cast<int>(m_stack.size()) == m_assembly.stackHeight());
	m_assembly.appendInstruction(evmasm::Instruction::STOP);
}

void CodeTransform::operator()(SSACFG::BlockId const& _currentBlock, SSACFG::BasicBlock::ConditionalJump const& _conditionalJump)
{
	yulAssert(static_cast<int>(m_stack.size()) == m_assembly.stackHeight());
	// condition must be at the top of the stack
	yulAssert(m_stack.top().isValue() && m_stack.top().value() == _conditionalJump.condition);
	// Spilled phi MSTOREs for the nonZero edge are emitted here, BEFORE JUMPI: this is the only
	// point on the nonZero path that this handler controls — bytes laid down between zero's
	// subgraph and the nonZero block label are unreachable. Writing nonZero's spill slots
	// unconditionally is safe: each phi has a unique slot and the zero path never reads it.
	// Lookup uses the current symbolic stack (= predecessor's exitIn with condition on top), in
	// which v_i for this edge is live (handlePhiFunctions on the proposal forces it to be).
	emitSpilledPhiMStores(_currentBlock, _conditionalJump.nonZero);
	// emit JUMPI to nonZero block
	m_assembly.appendJumpToIf(m_blockLabels[_conditionalJump.nonZero.value]);
	// update symbolic stack by popping the condition as it'll be consumed by JUMPI
	m_stack.pop<false>();

	{
		// restore stack to previous state once zero-path is handled
		ScopedSaveAndRestore restoreStack(m_stackData, StackData(m_stackData));
		yulAssert(m_stackLayout[_conditionalJump.zero]);

		// MSTOREs for the zero edge: emitted before prepareBlockExitStack so the symbolic stack
		// still names v_i (post-pop predecessor stack), not the renamed phi.
		emitSpilledPhiMStores(_currentBlock, _conditionalJump.zero);
		// transform stack to a state in which we can jump to the zero branch
		prepareBlockExitStack(
			m_stackLayout[_conditionalJump.zero]->stackIn,
			PhiInverse(m_cfg, _currentBlock, _conditionalJump.zero)
		);
		assertLayoutCompatibility(m_stack.data(), m_stackLayout[_conditionalJump.zero]->stackIn);
		m_assembly.appendJumpTo(m_blockLabels[_conditionalJump.zero.value]);

		if (!m_blockIsTransformed[_conditionalJump.zero.value])
			(*this)(_conditionalJump.zero);
	}
	{
		yulAssert(m_stackLayout[_conditionalJump.nonZero]);
		m_assembly.setStackHeight(static_cast<int>(m_stack.size()));
		// transform stack to a state in which we can jump to the nonZero branch
		// (nonZero MSTOREs were already emitted pre-JUMPI; do not re-emit here)
		prepareBlockExitStack(
			m_stackLayout[_conditionalJump.nonZero]->stackIn,
			PhiInverse(m_cfg, _currentBlock, _conditionalJump.nonZero)
		);
		assertLayoutCompatibility(m_stack.data(), m_stackLayout[_conditionalJump.nonZero]->stackIn);
		if (!m_blockIsTransformed[_conditionalJump.nonZero.value])
			(*this)(_conditionalJump.nonZero);
	}
}

void CodeTransform::operator()(SSACFG::BlockId const& _currentBlock, SSACFG::BasicBlock::Jump const& _jump)
{
	yulAssert(static_cast<int>(m_stack.size()) == m_assembly.stackHeight());
	yulAssert(m_stackLayout[_jump.target]);
	// MSTOREs first: lookup names v_i directly (m_stackData hasn't been renamed to phi yet).
	emitSpilledPhiMStores(_currentBlock, _jump.target);
	prepareBlockExitStack(m_stackLayout[_jump.target]->stackIn, PhiInverse(m_cfg, _currentBlock, _jump.target));
	assertLayoutCompatibility(m_stack.data(), m_stackLayout[_jump.target]->stackIn);
	m_assembly.appendJumpTo(m_blockLabels[_jump.target.value]);
	if (!m_blockIsTransformed[_jump.target.value])
		(*this)(_jump.target);
}

void CodeTransform::operator()(SSACFG::BlockId const&, SSACFG::BasicBlock::FunctionReturn const& _functionReturn)
{
	yulAssert(static_cast<int>(m_stack.size()) == m_assembly.stackHeight());
	// Each CodeTransform instance handles exactly one function's CFG, so a FunctionReturn exit
	// here necessarily belongs to a function graph. No identity cross-check is needed.
	yulAssert(!m_cfg.isMainGraph());
	yulAssert(m_cfg.canContinue);
	yulAssert(m_stack.size() == _functionReturn.returnValues.size() + 1, "There must be at least the function return label element on stack");
	yulAssert(m_stack.top().isFunctionReturnLabel());
	yulAssert(m_stack.top().functionReturnLabel() == m_graphID);
	for (std::size_t i = 0; i < _functionReturn.returnValues.size(); ++i)
	{
		auto const& returnValueSlot = m_stack.slot(StackOffset{i});
		yulAssert(returnValueSlot.isValue());
		yulAssert(returnValueSlot.value() == _functionReturn.returnValues[i]);
	}
	m_assembly.appendJump(0, AbstractAssembly::JumpType::OutOfFunction);
}

void CodeTransform::operator()(SSACFG::BlockId const& _blockId, SSACFG::BasicBlock::Terminated const&)
{
	yulAssert(static_cast<int>(m_stack.size()) == m_assembly.stackHeight());
	auto const& block = m_cfg.block(_blockId);
	// Find the last BuiltinCall/Call Inst in the block.
	InstId lastOpInstId{};
	for (InstId const instId: block.instructions | ranges::views::reverse)
		if (m_cfg.isOperation(instId))
		{
			lastOpInstId = instId;
			break;
		}
	yulAssert(lastOpInstId.hasValue(), "Terminated block must have at least one operation.");
	auto const lastOpcode = m_cfg.inst(lastOpInstId).opcode;
	if (lastOpcode == InstOpcode::BuiltinCall)
		yulAssert(
			m_cfg.evmDialect.builtin(m_cfg.builtinPayload(lastOpInstId).builtin).controlFlowSideEffects.terminatesOrReverts(),
			"Last operation of Terminated block must terminate or revert."
		);
	else if (lastOpcode == InstOpcode::Call)
		yulAssert(
			!m_cfg.callPayload(lastOpInstId).canContinue,
			"Last operation of Terminated block must be a non-continuable call."
		);
	else
		yulAssert(false, "Last operation of Terminated block must be a non-continuable Call or terminating BuiltinCall.");
	// To be sure just emit another INVALID - should be removed by optimizer.
	m_assembly.appendInstruction(evmasm::Instruction::INVALID);
}

void CodeTransform::prepareBlockExitStack(StackData const& _target, PhiInverse const& _phiInverse)
{
	// pull back target to live in current variable space
	auto const pulledBackTarget = stackPreImage(m_cfg, _target, _phiInverse);
	// shuffle to target
	{
		auto const shuffleResult = StackShuffler<AssemblyCallbacks>::shuffle(
			m_stack, pulledBackTarget, m_assemblyCallbacks.spilledVariables
		);
		yulAssert(shuffleResult.status == StackShufflerResult::Status::Admissible);
	}
	// check that shuffling was successful
	assertLayoutCompatibility(m_stack.data(), pulledBackTarget);
	// now we can simply set the target to the actual one which will take care of the application of phi functions
	m_stackData = _target;
}

void CodeTransform::emitSpilledPhiMStores(SSACFG::BlockId const _from, SSACFG::BlockId const _to)
{
	SpilledVariables const* const sv = m_assemblyCallbacks.spilledVariables;
	if (!sv || sv->numSpilled() == 0)
		return;

	PhiInverse const phiInverse(m_cfg, _from, _to);
	if (phiInverse.noOp())
		return;

	auto const stackHeightBefore = m_assembly.stackHeight();
	auto const spillBase = m_assemblyCallbacks.spillBaseAddress;
	for (auto const& [phiId, preImageId]: phiInverse.data())
	{
		if (!sv->isSpilled(phiId))
			continue;
		yulAssert(m_cfg.isPhi(phiId));

		// Materialize v_i (this edge's upsilon input) on top of the EVM stack: prefer pushing a
		// literal directly; else find v_i on the symbolic stack and DUP; else MLOAD if v_i is
		// itself spilled. The lookup-by-find works as long as the caller invokes us with a
		// symbolic stack that still names v_i (i.e. before phi renaming via prepareBlockExitStack).
		if (m_cfg.isLiteral(preImageId))
		{
			m_assembly.appendConstant(m_cfg.literalPayload(preImageId));
		}
		else
		{
			auto const preImageSlot = StackSlot::makeValue(m_cfg, preImageId);
			auto const& data = m_stack.data();
			// shallowest occurrence first → smallest dup depth
			auto const rIt = std::find(data.rbegin(), data.rend(), preImageSlot);
			if (rIt != data.rend())
			{
				std::size_t const offset = static_cast<std::size_t>(std::distance(rIt, data.rend())) - 1;
				std::size_t const dupDepth = m_stack.size() - offset;
				yulAssert(
					dupDepth >= 1 && dupDepth <= 16,
					fmt::format("spilled-phi DUP depth out of range: {} (stack size {}, offset {})", dupDepth, m_stack.size(), offset)
				);
				m_assembly.appendInstruction(evmasm::dupInstruction(static_cast<unsigned>(dupDepth)));
			}
			else
			{
				yulAssert(
					sv->isSpilled(preImageId),
					fmt::format("upsilon input {} for spilled phi {} is not on stack, literal, or spilled", preImageId, phiId)
				);
				u256 const srcAddr = spillBase + u256(32) * sv->slot(preImageId);
				m_assembly.appendConstant(srcAddr);
				m_assembly.appendInstruction(evmasm::Instruction::MLOAD);
			}
		}

		u256 const dstAddr = spillBase + u256(32) * sv->slot(phiId);
		m_assembly.appendConstant(dstAddr);
		m_assembly.appendInstruction(evmasm::Instruction::MSTORE);
		if (std::getenv("SOLC_LOG_SPILL"))
			std::cerr << fmt::format(
				"[spill] phi mstore: cfg='{}' edge {}->{} phi={} preImage={} addr={}\n",
				m_cfg.name, _from.value, _to.value, phiId, preImageId, dstAddr.str()
			);
	}
	// Net stack delta is zero per emit: +1 (DUP / PUSH lit / MLOAD) +1 (PUSH addr) -2 (MSTORE).
	yulAssert(m_assembly.stackHeight() == stackHeightBefore);
}
