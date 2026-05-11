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

#include <libyul/backends/evm/AbstractAssembly.h>
#include <libyul/backends/evm/ssa/SSACFG.h>
#include <libyul/backends/evm/ssa/Stack.h>
#include <libyul/backends/evm/ssa/spill/Assignment.h>

#include <unordered_map>
#include <vector>

namespace solidity::yul::ssa::spill
{

/// Per-CFG codegen helper that emits the MSTOREs the assignment recorded plus
/// MLOADs for spilled producers. Bound to one assignment, one base address,
/// one cfg, one assembly. The constructor builds an emitAt -> Points index for
/// amortized O(1) dispatch.
///
/// The base address is supplied by the per-subobject Region; this class has no
/// knowledge of region allocation.
class Emitter
{
public:
	Emitter(
		Assignment const& _assignment,
		u256 _baseAddress,
		SSACFG const& _cfg,
		AbstractAssembly& _assembly
	);

	/// Emit every MSTORE in the assignment whose emitAt == _at. Dispatch:
	///   - cfg.opcodeOf(_at) == Upsilon: PUSH literal pre-image, PUSH addr, MSTORE.
	///   - cfg.opcodeOf(_at) is anything else (op-output or phi): find _at on
	///     the current stack, DUP, PUSH addr, MSTORE. dupDepth asserted 1..16.
	/// No-op if no Points reference _at.
	void emitStoresAt(InstId _at, StackData const& _currentStack) const;

	/// PUSH addr(slot(_producer)), MLOAD. Used by AssemblyCallbacks::push when
	/// a spilled producer needs to be brought back onto the stack.
	void emitLoad(InstId _producer) const;

	bool isSpilled(InstId const _producer) const { return m_assignment->isSpilled(_producer); }

private:
	u256 addressOf(InstId _slotOwner) const
	{
		return m_baseAddress + u256(32) * m_assignment->slot(_slotOwner);
	}

	Assignment const* m_assignment;
	u256 m_baseAddress;
	SSACFG const* m_cfg;
	AbstractAssembly* m_assembly;
	/// emitAt -> Points (pointers into m_assignment->spillPoints()). Built once
	/// in the constructor. Keyed on the underlying integer since InstId has no
	/// std::hash specialization.
	std::unordered_map<InstId::ValueType, std::vector<Point const*>> m_byEmitAt;
};

}
