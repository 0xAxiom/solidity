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

#include <libyul/backends/evm/ssa/SSACFG.h>

#include <range/v3/view/map.hpp>

#include <cstdint>
#include <map>
#include <span>
#include <vector>

namespace solidity::yul::ssa::spill
{

/// One MSTORE the codegen will emit, described by two InstIds.
///
///   slotOwner  - key into Assignment's slot map; identifies the destination slot.
///   emitAt     - SSA instruction at whose codegen position the MSTORE fires.
///
/// Dispatch is by cfg.opcodeOf(emitAt):
///   Upsilon   PUSH cfg.inst(emitAt).inputs[0] (must be literal), then PUSH addr, MSTORE.
///   Phi       Find phi on the symbolic stack, DUP it, then PUSH addr, MSTORE.
///             Used in the phi-at-def-site mode where the phi is shallow enough to DUP.
///   any op    DUP the spilled output off the symbolic stack, then PUSH addr, MSTORE.
struct Point
{
	InstId slotOwner;
	InstId emitAt;
};

/// Per-CFG: which producers own a memory slot, and every MSTORE that will fire.
///
/// Production use binds a cfg via the constructor. Test fixtures that exercise
/// only the shuffler's read path may default-construct an Assignment; in that
/// mode `spill` simply allocates a slot without cascading.
class Assignment
{
public:
	Assignment() = default;
	explicit Assignment(SSACFG const& _cfg): m_cfg(&_cfg) {}

	/// Auto-classifying single-step spill, used by SLG / shuffler discovery.
	/// - op-output: allocate own slot, push {producer, producer}.
	/// - phi:       allocate slot, cascade through upsilons (see below).
	/// Asserts !cfg.isLiteral(producer) and !isSpilled(producer).
	/// In no-cfg mode (default-constructed) just allocates a slot and pushes
	/// no Points — sufficient for shuffler unit tests that don't generate
	/// code.
	void add(InstId _producer);

	/// Spill a phi at its block entry instead of cascading. Allocates own slot
	/// and pushes {phi, phi}. Caller must ensure the phi's stack-in depth is
	/// at most 16 at codegen time. Not used by current discovery paths.
	/// Requires a cfg-bound Assignment.
	void spillPhiAtDefSite(InstId _phi);

	bool isSpilled(InstId _producer) const { return m_slots.contains(_producer); }

	std::uint32_t slot(InstId _producer) const
	{
		auto const it = m_slots.find(_producer);
		yulAssert(it != m_slots.end(), fmt::format("not spilled: {}", _producer));
		return it->second;
	}

	std::size_t numSpilled() const { return m_slots.size(); }

	auto spilledValues() const { return m_slots | ranges::views::keys; }

	std::span<Point const> spillPoints() const { return m_spillPoints; }

	/// Walk every upsilon u in the CFG with cfg.upsilonPhi(u) == _currentPhi.
	/// For each non-literal pre-image v_i:
	///   - v_i is op-output: push {_rootPhi, v_i}      (cascade MSTORE at v_i's def).
	///   - v_i is phi:       recurse with _currentPhi := v_i, keeping _rootPhi.
	///                       Intermediate phis keep no m_slots entry; their leaves
	///                       all write to the root phi's slot.
	/// For each literal pre-image v_i:
	///   push {_rootPhi, u}                            (literal-cascade at upsilon).
private:
	void cascade(InstId _rootPhi, InstId _currentPhi);

	SSACFG const* m_cfg{nullptr};
	std::map<InstId, std::uint32_t> m_slots;
	std::vector<Point> m_spillPoints;
	std::uint32_t m_nextSlot{0};
};

}
