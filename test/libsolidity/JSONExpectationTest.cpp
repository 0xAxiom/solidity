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

#include <test/libsolidity/JSONExpectationTest.h>
#include <test/libsolidity/util/Common.h>

#include <libsolutil/CommonIO.h>
#include <libsolutil/JSON.h>
#include <libsolutil/StringUtils.h>

#include <boost/throw_exception.hpp>

#include <stdexcept>

using namespace solidity;
using namespace solidity::frontend;
using namespace solidity::frontend::test;
using namespace solidity::util;
using namespace std::string_literals;

JSONExpectationTest::JSONExpectationTest(std::string const& _filename):
	EVMVersionRestrictedTestCase(_filename),
	m_sources(m_reader.sources())
{
	parseExpectations(m_reader.stream());
}

void JSONExpectationTest::parseExpectations(std::istream& _stream)
{
	std::string line;
	while (getline(_stream, line))
	{
		if (!line.starts_with("// "))
		{
			if (line == "//")
				continue;
			BOOST_THROW_EXCEPTION(std::runtime_error("Invalid expectation: expected \"// \" prefix in line: " + line));
		}

		std::string_view stripped(line);
		stripped.remove_prefix(3);

		if (stripped.empty() || stripped.find_first_not_of(" \t") == std::string_view::npos)
			continue;

		// Check if this is a multi-line value (line ends with ":" and no inline value after it)
		auto const colonPos = stripped.rfind(':');
		if (colonPos != std::string_view::npos &&
			stripped.find_first_not_of(" \t", colonPos + 1) == std::string_view::npos)
		{
			Expectation exp = parsePathPart(stripped.substr(0, colonPos));
			exp.value = extractExpectationJSON(_stream);
			m_expectations.push_back(std::move(exp));
		}
		else
		{
			// Single-line mode: "path: value"
			m_expectations.push_back(parseExpectationLine(stripped));
		}
	}
}

// TODO: Current implementation has quadratic complexity due to Json::accept()-ing check after every line is consumed.
//       It's only an issue for multi line object matching, especially when it comes to very large objects. Should be
//       swapped to a custom parser if it becomes problematic performance wise at some point.
std::string JSONExpectationTest::extractExpectationJSON(std::istream& _stream)
{
	std::string rawJSON;
	std::string line;
	while (getline(_stream, line))
	{
		std::string_view stripped;
		if (line.starts_with("// "))
			stripped = std::string_view(line).substr(3);
		else if (line == "//")
			stripped = "";
		else
			BOOST_THROW_EXCEPTION(std::runtime_error("Invalid expectation: expected \"// \" prefix in JSON block: " + line));

		rawJSON += stripped;
		rawJSON += "\n";

		if (Json::accept(rawJSON))
			return rawJSON;
	}
	BOOST_THROW_EXCEPTION(std::runtime_error(
		"Unterminated or malformed multi-line JSON expectation block:\n" + rawJSON
	));
}

JSONExpectationTest::Expectation JSONExpectationTest::parseExpectationLine(std::string_view _line)
{
	auto const colonPos = _line.find(": ");
	if (colonPos == std::string_view::npos)
		BOOST_THROW_EXCEPTION(std::runtime_error(
			"Missing ': ' separator in expectation line: "s.append(_line)
		));

	std::string_view const pathPart = _line.substr(0, colonPos);
	std::string value(_line.substr(colonPos + 2));

	Expectation result = parsePathPart(pathPart);
	result.value = std::move(value);
	return result;
}

JSONExpectationTest::Expectation JSONExpectationTest::parsePathPart(std::string_view _pathPart)
{
	Expectation result;

	auto const pipePos = _pathPart.find(" | ");
	if (pipePos != std::string_view::npos)
	{
		result.filter = std::string(_pathPart.substr(pipePos + 3));
		_pathPart = _pathPart.substr(0, pipePos);
	}

	result.fullPath = std::string(_pathPart);
	return result;
}

std::pair<std::string, std::string> JSONExpectationTest::resolveOutputKey(std::string_view _path) const
{
	if (_path.empty())
		BOOST_THROW_EXCEPTION(std::runtime_error("Empty path in expectation"));

	if (_path[0] == '.')
	{
		// Global path: ".compilation.compiler.name" -> outputKey=".compilation", jsonPath="compiler.name"
		// ".resources.compilation.sources" -> outputKey=".resources", jsonPath="compilation.sources"
		auto const secondDot = _path.find('.', 1);
		if (secondDot == std::string_view::npos)
			return {std::string(_path), ""};
		return {std::string(_path.substr(0, secondDot)), std::string(_path.substr(secondDot + 1))};
	}
	auto const [scope, jsonPath] = splitNonGlobalPath(_path);
	return {std::string(scope), std::string(jsonPath)};
}

std::pair<std::string_view, std::string_view> JSONExpectationTest::splitNonGlobalPath(std::string_view _path) const
{
	// Default: first segment is the scope key, the rest is the JSON path.
	auto const firstDot = _path.find('.');
	if (firstDot == std::string_view::npos)
		return {_path, ""};
	solAssert(firstDot < _path.size());
	return {_path.substr(0, firstDot), _path.substr(firstDot + 1)};
}

namespace
{
// Convert expectation path, e.g. "instructions[0].offset" to RFC 6901 JSON pointer, i.e.
// /instructions/0/offset to be later used in JSON lookups.
nlohmann::json::json_pointer pathToPointer(std::string_view _path)
{
	if (_path.empty())
		return nlohmann::json::json_pointer{};

	std::string ptr = "/";
	for (char c: _path)
	{
		if (c == '.' || c == '[')
			ptr += '/';
		else if (c != ']')
			ptr += c;
	}
	return nlohmann::json::json_pointer(ptr);
}
}

std::optional<Json> JSONExpectationTest::resolvePath(Json const& _json, std::string const& _path) const
{
	auto const ptr = pathToPointer(_path);
	if (!_json.contains(ptr))
		return std::nullopt;
	return _json.at(ptr);
}

Json JSONExpectationTest::applyFilter(Json const& _json, std::string const& _filter) const
{
	if (_filter == "length")
	{
		if (_json.is_array() || _json.is_object())
			return Json(static_cast<uint64_t>(_json.size()));
		if (_json.is_string())
			return Json(static_cast<uint64_t>(_json.get<std::string>().size()));
		BOOST_THROW_EXCEPTION(std::runtime_error(
			"'length' filter requires an array, object, or string; got "s + _json.type_name()
		));
	}
	if (_filter == "type")
		return Json(_json.type_name());
	if (_filter == "keys")
	{
		if (!_json.is_object())
			BOOST_THROW_EXCEPTION(std::runtime_error(
				"'keys' filter requires an object; got "s + _json.type_name()
			));
		Json result = Json::array();
		// Json uses std::map for object storage, so items() iterates keys in
		// lexicographic order. Tests rely on this for stable output.
		for (auto const& [key, _]: _json.items())
			result.push_back(key);
		return result;
	}

	BOOST_THROW_EXCEPTION(std::runtime_error("Unknown filter: " + _filter));
}

std::string JSONExpectationTest::formatValue(Json const& _json) const
{
	if (_json.is_string())
		return _json.get<std::string>();
	if (_json.is_object() || _json.is_array())
		return jsonCompactPrint(_json);
	return _json.dump();
}

bool JSONExpectationTest::isPlaceholder(std::string const& _value) const
{
	return placeholders().count(_value) > 0;
}

void JSONExpectationTest::applyPlaceholders(Json const& _expected, Json& _obtained) const
{
	if (_expected.type() != _obtained.type())
		return;

	if (_expected.is_string() && isPlaceholder(_expected.get<std::string>()))
	{
		_obtained = _expected.get<std::string>();
		return;
	}
	if (_expected.is_object())
	{
		for (auto const& [key, expectedVal]: _expected.items())
			if (_obtained.contains(key))
				applyPlaceholders(expectedVal, _obtained[key]);
	}
	else if (_expected.is_array())
	{
		for (size_t i = 0; i < std::min(_expected.size(), _obtained.size()); ++i)
			applyPlaceholders(_expected[i], _obtained[i]);
	}
}

TestCase::TestResult JSONExpectationTest::run(std::ostream& _stream, std::string const& _linePrefix, bool _formatted)
{
	if (!runFramework(withPreamble(m_sources.sources), PipelineStage::Compilation))
	{
		printPrefixed(_stream, formatErrors(filteredErrors(false /* _includeWarningsAndInfos */), _formatted), _linePrefix);
		return TestResult::FatalError;
	}

	auto const scopeOutputs = collectScopes();
	bool allMatch = true;

	for (auto const& expectation: m_expectations)
	{
		auto const [scopeKey, jsonPath] = resolveOutputKey(expectation.fullPath);
		auto const scopeIt = scopeOutputs.find(scopeKey);
		if (scopeIt == scopeOutputs.end())
		{
			allMatch = false;
			continue;
		}

		auto const actualLookup = resolvePath(scopeIt->second, jsonPath);
		if (!actualLookup)
		{
			allMatch = false;
			continue;
		}

		Json actualJson = *actualLookup;
		if (!expectation.filter.empty())
			actualJson = applyFilter(actualJson, expectation.filter);

		std::string const obtained = formatValue(actualJson);

		if (expectation.value.find('\n') != std::string::npos)
		{
			Json expectedJson;
			std::string errors;
			if (!jsonParseStrict(expectation.value, expectedJson, &errors))
			{
				allMatch = false;
				continue;
			}
			Json patchedObtained = actualJson;
			applyPlaceholders(expectedJson, patchedObtained);

			if (jsonPrint(patchedObtained, {JsonFormat::Pretty, 4}) !=
				jsonPrint(expectedJson, {JsonFormat::Pretty, 4}))
				allMatch = false;
		}
		else if (isPlaceholder(expectation.value))
		{
			if (!actualJson.is_string())
				allMatch = false;
		}
		else if (actualJson.is_object() || actualJson.is_array())
		{
			// Compound single-line value: parse expected as JSON and compare structurally
			Json expectedJson;
			std::string errors;
			if (!jsonParseStrict(expectation.value, expectedJson, &errors) ||
				actualJson != expectedJson)
				allMatch = false;
		}
		else if (obtained != expectation.value)
			allMatch = false;
	}

	if (allMatch)
		return TestResult::Success;

	_stream << _linePrefix << "Expected:" << std::endl;
	printPrefixed(_stream, formatExpectations(m_expectations), _linePrefix + "  ");
	_stream << _linePrefix << "Obtained:" << std::endl;
	printUpdatedExpectations(_stream, _linePrefix + "  ");
	return TestResult::Failure;
}

void JSONExpectationTest::printSource(std::ostream& _stream, std::string const& _linePrefix, bool /*_formatted*/) const
{
	if (m_sources.sources.empty())
		return;

	bool const outputSourceNames = m_sources.sources.size() != 1 || !m_sources.sources.begin()->first.empty();
	for (auto const& [name, source]: m_sources.sources)
	{
		if (outputSourceNames)
			_stream << _linePrefix << "==== Source: " << name << " ====" << std::endl;
		printPrefixed(_stream, source, _linePrefix);
	}
}

std::string JSONExpectationTest::formatExpectations(std::vector<Expectation> const& _expectations) const
{
	std::string output;
	for (auto const& exp: _expectations)
	{
		std::string pathPrefix = exp.fullPath;
		if (!exp.filter.empty())
			pathPrefix += " | " + exp.filter;

		if (exp.value.find('\n') != std::string::npos)
		{
			output += pathPrefix + ":\n";
			output += exp.value;
		}
		else
			output += pathPrefix + ": " + exp.value + "\n";
	}
	return output;
}

void JSONExpectationTest::printUpdatedExpectations(std::ostream& _stream, std::string const& _linePrefix) const
{
	auto const outputs = collectScopes();

	for (auto const& exp: m_expectations)
	{
		auto const [outputKey, jsonPath] = resolveOutputKey(exp.fullPath);
		auto const it = outputs.find(outputKey);

		std::string pathPrefix = exp.fullPath;
		if (!exp.filter.empty())
			pathPrefix += " | " + exp.filter;

		if (it == outputs.end())
		{
			_stream << _linePrefix << pathPrefix << ": <SCOPE NOT FOUND>" << std::endl;
			continue;
		}

		auto const resolved = resolvePath(it->second, jsonPath);
		if (!resolved)
		{
			_stream << _linePrefix << pathPrefix << ": <PATH NOT FOUND>" << std::endl;
			continue;
		}

		Json value = *resolved;
		if (!exp.filter.empty())
			value = applyFilter(value, exp.filter);

		// Preserve placeholders
		if (isPlaceholder(exp.value))
		{
			_stream << _linePrefix << pathPrefix << ": " << exp.value << std::endl;
			continue;
		}

		if (exp.value.find('\n') != std::string::npos)
		{
			Json expectedJson;
			std::string errors;
			Json patchedObtained = value;
			if (jsonParseStrict(exp.value, expectedJson, &errors))
				applyPlaceholders(expectedJson, patchedObtained);

			std::string const formatted = jsonPrint(patchedObtained, {JsonFormat::Pretty, 4});
			_stream << _linePrefix << pathPrefix << ":" << std::endl;
			printPrefixed(_stream, formatted, _linePrefix);
		}
		else
		{
			std::string const formatted = formatValue(value);
			_stream << _linePrefix << pathPrefix << ": " << formatted << std::endl;
		}
	}
}
