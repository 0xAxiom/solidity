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

#include <libyul/backends/evm/ssa/ControlFlowGraphs.h>
#include <libyul/backends/evm/ssa/StackLayout.h>

#include <fmt/format.h>

#include <cstdlib>
#include <iostream>
#include <span>
#include <vector>

namespace solidity::yul::ssa::spill
{

/// Reserves the per-subobject memory region for spilled SSA values.
///
/// The ctor sums slot counts across the layouts' Assignments, bumps
/// `_cfgs.memoryGuard` once to reserve a contiguous region, and remembers each
/// CFG's base address inside that region. CFGs whose assignment has no spilled
/// values get a base address of 0 (never read — codegen only consults it when
/// constructing an Emitter, which it skips for empty assignments).
class Region
{
public:
	Region(
		ControlFlowGraphs& _cfgs,
		std::span<SSACFGStackLayout const> _layouts
	):
		m_baseAddresses(_layouts.size(), u256(0))
	{
		yulAssert(_layouts.size() == _cfgs.functionGraphs.size());

		std::uint32_t totalSlots = 0;
		for (auto const& layout: _layouts)
			totalSlots += static_cast<std::uint32_t>(layout.spillAssignment.numSpilled());

		if (totalSlots == 0)
			return;

		yulAssert(
			_cfgs.memoryGuard.has_value(),
			"Spilling requires a memoryguard boundary, but none is set for this subobject."
		);
		u256 const originalGuard = *_cfgs.memoryGuard;
		*_cfgs.memoryGuard += u256(totalSlots) * 32;

		std::uint32_t accumulated = 0;
		for (std::size_t i = 0; i < _layouts.size(); ++i)
		{
			auto const numSpilled = static_cast<std::uint32_t>(_layouts[i].spillAssignment.numSpilled());
			if (numSpilled == 0)
				continue;
			m_baseAddresses[i] = originalGuard + u256(32) * accumulated;
			accumulated += numSpilled;
		}

		if (std::getenv("SOLC_LOG_SPILL"))
			std::cerr << fmt::format(
				"[spill] memoryguard bumped: {} -> {} ({} slots reserved across {} CFGs)\n",
				originalGuard.str(),
				_cfgs.memoryGuard->str(),
				totalSlots,
				_layouts.size()
			);
	}

	u256 baseAddressFor(FunctionGraphID const _id) const { return m_baseAddresses[_id]; }

private:
	std::vector<u256> m_baseAddresses;
};

}
