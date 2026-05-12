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

#include <test/libsolidity/AnalysisFramework.h>
#include <test/TestCase.h>
#include <test/TestCaseReader.h>
#include <libsolutil/JSON.h>

#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace solidity::frontend::test
{
/// Base class for isoltest test cases that drive a Solidity compilation and assert
/// against a JSON output.
///
/// Each expectation has the form:
///     // path [| filter]: expected
///
/// `expected` is a literal value or a JSON literal. When the JSON spans multiple
/// lines, the path ends with `:` and the JSON continues on subsequent `// ` lines.
///
/// Example:
///     // C.instructions[0].offset: 0
///     // C.instructions | length: 3
///     // C.instructions | keys: ["context", "mnemonic", "offset"]
///     // C.compilation:
///     // {
///     //     "compiler": {"name": "solc", "version": "<VERSION>"},
///     //     "settings": {"optimizer": {"enabled": false}}
///     // }
///
/// Filters (applied to the resolved value before comparison):
///   - `| length` — array/object/string size as a number
///   - `| type`   — JSON type name ("object", "array", "number", …)
///   - `| keys`   — list of keys (object only); always lexicographically sorted
///
/// Placeholders at string leaves match any string. Subclasses extend the
/// recognized set via `placeholders()`. The placeholder name is descriptive
/// only — content is not validated beyond JSON type.
class JSONExpectationTest: public AnalysisFramework, public EVMVersionRestrictedTestCase
{
public:
	JSONExpectationTest(std::string const& _filename);

	TestResult run(std::ostream& _stream, std::string const& _linePrefix = "", bool _formatted = false) override;
	void printSource(std::ostream& _stream, std::string const& _linePrefix = "", bool _formatted = false) const override;
	void printUpdatedExpectations(std::ostream& _stream, std::string const& _linePrefix) const override;

protected:
	struct Expectation
	{
		std::string fullPath;
		std::string filter;     // optional filter, e.g. "length"
		std::string value;      // expected value (could be multi-line JSON or a primitive)
	};

	virtual std::map<std::string, Json> collectScopes() const = 0;
	virtual std::pair<std::string_view, std::string_view> splitNonGlobalPath(std::string_view _path) const;
	virtual std::set<std::string> placeholders() const { return {"<VERSION>"}; }

private:
	void parseExpectations(std::istream& _stream);
	Expectation parseExpectationLine(std::string_view _line);
	Expectation parsePathPart(std::string_view _pathPart);
	std::pair<std::string, std::string> resolveOutputKey(std::string_view _path) const;
	std::string extractExpectationJSON(std::istream& _stream);

	std::optional<Json> resolvePath(Json const& _json, std::string const& _path) const;
	Json applyFilter(Json const& _json, std::string const& _filter) const;
	std::string formatValue(Json const& _json) const;
	void applyPlaceholders(Json const& _expected, Json& _obtained) const;
	bool isPlaceholder(std::string const& _value) const;
	std::string formatExpectations(std::vector<Expectation> const& _expectations) const;

	SourceMap m_sources;
	std::vector<Expectation> m_expectations;
};

} // namespace
