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

#include <liblangutil/Exceptions.h>

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <limits>
#include <vector>

namespace solidity::yul::ssa::util
{

namespace detail
{

template<std::integral NodeID>
struct TarjanSCC
{
	static constexpr std::size_t undefined = std::numeric_limits<std::size_t>::max();

	struct Frame
	{
		NodeID node;
		std::size_t childIdx;
	};

	std::vector<std::vector<NodeID>> const& successors;
	std::vector<std::size_t> index;
	std::vector<std::size_t> lowlink;
	std::vector<bool> onStack;
	std::vector<NodeID> nodeStack;
	std::vector<Frame> workStack;
	std::size_t nextIndex = 0;
	std::vector<std::vector<NodeID>> sccs;

	explicit TarjanSCC(std::vector<std::vector<NodeID>> const& _successors):
		successors(_successors),
		index(_successors.size(), undefined),
		lowlink(_successors.size(), 0),
		onStack(_successors.size(), false)
	{}

	void enter(NodeID const _v)
	{
		index[_v] = nextIndex;
		lowlink[_v] = nextIndex;
		++nextIndex;
		nodeStack.push_back(_v);
		onStack[_v] = true;
		workStack.push_back({_v, 0});
	}

	void emitSCC(NodeID const _root)
	{
		std::vector<NodeID> scc;
		NodeID w;
		do
		{
			w = nodeStack.back();
			nodeStack.pop_back();
			onStack[w] = false;
			scc.push_back(w);
		}
		while (w != _root);
		solAssert(!scc.empty());
		sccs.push_back(std::move(scc));
	}

	std::vector<std::vector<NodeID>> run() &&
	{
		for (std::size_t start = 0; start < successors.size(); ++start)
		{
			if (index[start] != undefined)
				continue;
			enter(static_cast<NodeID>(start));
			while (!workStack.empty())
			{
				NodeID const v = workStack.back().node;
				std::size_t const childIdx = workStack.back().childIdx;
				if (childIdx < successors[v].size())
				{
					NodeID const w = successors[v][childIdx];
					workStack.back().childIdx = childIdx + 1;
					if (index[w] == undefined)
						enter(w);
					else if (onStack[w])
						lowlink[v] = std::min(lowlink[v], index[w]);
				}
				else
				{
					if (lowlink[v] == index[v])
						emitSCC(v);
					workStack.pop_back();
					if (!workStack.empty())
					{
						NodeID const parent = workStack.back().node;
						lowlink[parent] = std::min(lowlink[parent], lowlink[v]);
					}
				}
			}
		}
		return std::move(sccs);
	}
};

}

/// Tarjan's strongly-connected-components algorithm.
///
/// Takes an adjacency list where `_successors[v]` is the list of successors of node `v`. Node IDs must lie in `[0, _successors.size())`.
///
/// Tarjan, R.E., "Depth-First Search and Linear Graph Algorithms", https://doi.org/10.1137/0201010
template<std::integral NodeID>
std::vector<std::vector<NodeID>> computeStronglyConnectedComponents(std::vector<std::vector<NodeID>> const& _successors)
{
	return detail::TarjanSCC<NodeID>(_successors).run();
}

}
