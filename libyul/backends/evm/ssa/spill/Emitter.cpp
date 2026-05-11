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

#include <libyul/backends/evm/ssa/spill/Emitter.h>

#include <libevmasm/Instruction.h>

#include <algorithm>
#include <cstdlib>
#include <iostream>

namespace solidity::yul::ssa::spill
{

Emitter::Emitter(
	Assignment const& _assignment,
	u256 _baseAddress,
	SSACFG const& _cfg,
	AbstractAssembly& _assembly
):
	m_assignment(&_assignment),
	m_baseAddress(std::move(_baseAddress)),
	m_cfg(&_cfg),
	m_assembly(&_assembly)
{
	for (Point const& sp: m_assignment->spillPoints())
		m_byEmitAt[sp.emitAt.value].push_back(&sp);
}

void Emitter::emitStoresAt(InstId const _at, StackData const& _currentStack) const
{
	auto const it = m_byEmitAt.find(_at.value);
	if (it == m_byEmitAt.end())
		return;

	InstOpcode const opcode = m_cfg->kindOf(_at);

	if (opcode == InstOpcode::Upsilon)
	{
		// Literal-cascade: PUSH lit; PUSH addr; MSTORE  (stack delta per emit: 0)
		// Invariant: Assignment::cascade only picks emitAt = upsilon when the upsilon's
		// pre-image is a literal. Non-literal pre-images get emitAt = the producer's
		// def-site instead, handled by the DUP branch below. So reaching this branch
		// implies a literal pre-image — not a property of upsilons in general.
		InstId const preImage = m_cfg->inst(_at).inputs.at(0);
		yulAssert(
			m_cfg->isLiteral(preImage),
			fmt::format("Upsilon Point requires literal pre-image; got {}", preImage)
		);
		u256 const litValue = m_cfg->literalPayload(preImage);
		for (Point const* sp: it->second)
		{
			m_assembly->appendConstant(litValue);
			u256 const addr = addressOf(sp->slotOwner);
			m_assembly->appendConstant(addr);
			m_assembly->appendInstruction(evmasm::Instruction::MSTORE);
			if (std::getenv("SOLC_LOG_SPILL"))
				std::cerr << fmt::format(
					"[spill] mstore literal: cfg='{}' upsilon={} slotOwner={} addr={}\n",
					m_cfg->name, _at, sp->slotOwner, addr.str()
				);
		}
	}
	else
	{
		// op-output or phi-at-def-site: DUP off the symbolic stack, PUSH addr, MSTORE.
		// (Phi case is wired but not currently triggered by any discovery path.)
		auto const found = std::find_if(
			_currentStack.rbegin(),
			_currentStack.rend(),
			[&](StackSlot const& _slot) { return _slot.isValue() && _slot.value() == _at; }
		);
		yulAssert(
			found != _currentStack.rend(),
			fmt::format("emitAt value {} not on symbolic stack at spill emit", _at)
		);
		std::size_t const offset = static_cast<std::size_t>(std::distance(_currentStack.rbegin(), found));
		std::size_t const dupDepth = offset + 1;
		yulAssert(
			dupDepth >= 1 && dupDepth <= 16,
			fmt::format("spill DUP depth out of range: {} (stack size {})", dupDepth, _currentStack.size())
		);
		for (Point const* sp: it->second)
		{
			m_assembly->appendInstruction(evmasm::dupInstruction(static_cast<unsigned>(dupDepth)));
			u256 const addr = addressOf(sp->slotOwner);
			m_assembly->appendConstant(addr);
			m_assembly->appendInstruction(evmasm::Instruction::MSTORE);
			if (std::getenv("SOLC_LOG_SPILL"))
				std::cerr << fmt::format(
					"[spill] mstore: cfg='{}' emitAt={} slotOwner={} addr={}\n",
					m_cfg->name, _at, sp->slotOwner, addr.str()
				);
		}
	}
}

void Emitter::emitLoad(InstId const _producer) const
{
	u256 const addr = addressOf(_producer);
	m_assembly->appendConstant(addr);
	m_assembly->appendInstruction(evmasm::Instruction::MLOAD);
	if (std::getenv("SOLC_LOG_SPILL"))
		std::cerr << fmt::format(
			"[spill] mload: cfg='{}' producer={} addr={}\n",
			m_cfg->name, _producer, addr.str()
		);
}

}
