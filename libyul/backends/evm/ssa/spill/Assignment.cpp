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

#include <libyul/backends/evm/ssa/spill/Assignment.h>

namespace solidity::yul::ssa::spill
{

void Assignment::add(InstId const _producer)
{
	bool const inserted = m_slots.try_emplace(_producer, m_nextSlot).second;
	yulAssert(inserted, fmt::format("can't spill a value ({}) twice", _producer));
	++m_nextSlot;

	if (!m_cfg)
		return;  // no-cfg mode (test fixtures): just track slot allocation.

	yulAssert(!m_cfg->isLiteral(_producer), fmt::format("can't spill literal value: {}", _producer));

	if (m_cfg->isPhi(_producer))
		cascade(_producer, _producer);
	else
		m_spillPoints.push_back({_producer, _producer});
}

void Assignment::spillPhiAtDefSite(InstId const _phi)
{
	yulAssert(m_cfg->isPhi(_phi), fmt::format("spillPhiAtDefSite called on non-phi: {}", _phi));
	bool const inserted = m_slots.try_emplace(_phi, m_nextSlot).second;
	yulAssert(inserted, fmt::format("can't spill a value ({}) twice", _phi));
	++m_nextSlot;
	m_spillPoints.push_back({_phi, _phi});
}

void Assignment::cascade(InstId const _rootPhi, InstId const _currentPhi)
{
	for (SSACFG::BlockId blockId{0}; blockId.value < m_cfg->numBlocks(); ++blockId.value)
		m_cfg->forEachUpsilon(m_cfg->block(blockId), [&](InstId const _upsId, SSACFG::Inst const& _upsInst) {
			if (m_cfg->upsilonPhi(_upsId) != _currentPhi)
				return;
			InstId const preImage = _upsInst.inputs.at(0);
			if (m_cfg->isLiteral(preImage))
				m_spillPoints.push_back({_rootPhi, _upsId});
			else if (m_cfg->isPhi(preImage))
				cascade(_rootPhi, preImage);
			else
				m_spillPoints.push_back({_rootPhi, preImage});
		});
}

}
