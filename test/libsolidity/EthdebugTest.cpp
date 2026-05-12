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

#include <test/libsolidity/EthdebugTest.h>
#include <test/Common.h>

#include <liblangutil/DebugInfoSelection.h>

#include <libsolidity/interface/OptimiserSettings.h>

#include <boost/throw_exception.hpp>

#include <stdexcept>

using namespace solidity;
using namespace solidity::frontend;
using namespace solidity::frontend::test;
using namespace solidity::langutil;

EthdebugTest::EthdebugTest(std::string const& _filename):
	JSONExpectationTest(_filename)
{
	m_optimise = m_reader.boolSetting("optimize", false);
	m_optimiseYul = m_reader.boolSetting("optimize-yul", false);
	m_useSSACFG = m_reader.boolSetting("compileViaSSACFG", false);

	auto const revertStrings = revertStringsFromString(m_reader.stringSetting("revertStrings", "default"));
	if (!revertStrings)
		BOOST_THROW_EXCEPTION(std::runtime_error("Invalid revertStrings setting."));
	m_revertStrings = *revertStrings;
}

void EthdebugTest::setupCompiler(CompilerStack& _compiler)
{
	AnalysisFramework::setupCompiler(_compiler);

	_compiler.setViaIR(true);
	_compiler.setExperimental(true);
	if (m_useSSACFG)
		_compiler.setViaSSACFG(true);

	DebugInfoSelection selection = DebugInfoSelection::Default();
	selection.enable("ethdebug");
	_compiler.selectDebugInfo(selection);

	_compiler.setMetadataFormat(CompilerStack::MetadataFormat::NoMetadata);
	_compiler.setRevertStringBehaviour(m_revertStrings);

	OptimiserSettings settings = m_optimise ? OptimiserSettings::standard() : OptimiserSettings::minimal();
	if (m_optimiseYul)
		settings.runYulOptimiser = true;
	_compiler.setOptimiserSettings(settings);
}

std::map<std::string, Json> EthdebugTest::collectScopes() const
{
	std::map<std::string, Json> result;

	if (compiler().state() < CompilerStack::State::CompilationSuccessful)
		return result;

	result[".resources"] = compiler().ethdebug();
	result[".compilation"] = compiler().ethdebugCompilation();

	static auto constexpr shortNameOf = [](std::string const& _qualified) {
		size_t const colon = _qualified.rfind(':');
		return colon == std::string::npos ? _qualified : _qualified.substr(colon + 1);
	};

	std::map<std::string, int> shortNameCount;
	for (std::string const& contractName: compiler().contractNames())
		++shortNameCount[shortNameOf(contractName)];

	for (std::string const& contractName: compiler().contractNames())
	{
		std::string const shortName = shortNameOf(contractName);
		Json const creation = compiler().ethdebug(contractName);
		Json const runtime = compiler().ethdebugRuntime(contractName);
		bool const emitShortAlias = shortNameCount[shortName] == 1;

		result[contractName + ".creation"] = creation;
		result[contractName + ".runtime"] = runtime;
		if (emitShortAlias)
		{
			result[shortName + ".creation"] = creation;
			result[shortName + ".runtime"] = runtime;
		}
		// Shortcut: "C.contract" -> the contract sub-object from creation
		if (!creation.is_null() && creation.contains("contract"))
		{
			result[contractName + ".contract"] = creation["contract"];
			if (emitShortAlias)
				result[shortName + ".contract"] = creation["contract"];
		}
	}

	return result;
}

std::pair<std::string_view, std::string_view> EthdebugTest::splitNonGlobalPath(std::string_view _path) const
{
	// Qualified paths look like "source.sol:C.kind.subpath" — used to disambiguate
	// when the same short contract name appears in multisource tests.
	auto const colonPos = _path.find(':');
	size_t const contractStart = colonPos == std::string_view::npos ? 0 : colonPos + 1;

	auto const firstDot = _path.find('.', contractStart);
	if (firstDot == std::string_view::npos)
		return {_path, ""};

	auto const secondDot = _path.find('.', firstDot + 1);
	if (secondDot == std::string_view::npos)
		return {_path, ""};

	solAssert(secondDot < _path.size());
	return {_path.substr(0, secondDot), _path.substr(secondDot + 1)};
}
