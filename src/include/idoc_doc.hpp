#pragma once

// Helpers to register table/scalar functions with full inline documentation
// (description + examples + categories + parameter names), following the erpl
// convention so the functions are self-documenting via duckdb_functions().

#include "duckdb.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb_compat.hpp"

namespace duckdb {

inline void RegisterDocTableFunction(ExtensionLoader &loader, TableFunction fun, string description,
                                     vector<string> examples, vector<string> parameter_names = {}) {
	duckdb_compat::NameParameters(fun, parameter_names);
	CreateTableFunctionInfo info(std::move(fun));
	FunctionDescription d;
	d.description = std::move(description);
	d.examples = std::move(examples);
	d.categories = {"sap", "idoc"};
	d.parameter_names = std::move(parameter_names);
	info.descriptions.push_back(std::move(d));
	loader.RegisterFunction(std::move(info));
}

// Same, for an overload set (e.g. a reader that accepts either a VARCHAR path/glob or
// a LIST(VARCHAR) of paths). The description applies to every overload.
//
// Push exactly ONE description, never one per overload.
//
// duckdb_functions() picks a description by matching FunctionDescription::parameter_types
// against the overload's types, and CalcDescriptionSpecificity rejects any candidate whose
// parameter_types has a different SIZE. There is one escape hatch: when descriptions
// holds exactly one entry it is used for every overload regardless.
//
// This helper sets no parameter_types -- deliberately, since the whole point of these
// sets is that the same function accepts a VARCHAR or a LIST(VARCHAR) first argument, and
// pinning types would knock out one of them. So pushing N copies meant N candidates of
// size 0 against an overload of size 1 or more: every one disqualified, and the whole
// reader family reported NULL descriptions and col0 parameter names even though the call
// sites below supply both. The metadata was written correctly and thrown away silently.
inline void RegisterDocTableFunctionSet(ExtensionLoader &loader, TableFunctionSet set, string description,
                                        vector<string> examples, vector<string> parameter_names = {}) {
	duckdb_compat::ForEachFunction(set, [&](TableFunction &fun) { duckdb_compat::NameParameters(fun, parameter_names); });
	CreateTableFunctionInfo info(std::move(set));
	FunctionDescription d;
	d.description = std::move(description);
	d.examples = std::move(examples);
	d.categories = {"sap", "idoc"};
	d.parameter_names = std::move(parameter_names);
	info.descriptions.push_back(std::move(d));
	loader.RegisterFunction(std::move(info));
}

inline void RegisterDocScalarFunction(ExtensionLoader &loader, ScalarFunction fun, string description,
                                      vector<string> examples, vector<string> parameter_names = {}) {
	duckdb_compat::NameParameters(fun, parameter_names);
	// Every idoc scalar can throw on malformed input. DuckDB 2.0 turns an execution
	// error from a function not marked fallible into an INTERNAL error.
	duckdb_compat::SetFallible(fun);
	CreateScalarFunctionInfo info(std::move(fun));
	FunctionDescription d;
	d.description = std::move(description);
	d.examples = std::move(examples);
	d.categories = {"sap", "idoc"};
	d.parameter_names = std::move(parameter_names);
	info.descriptions.push_back(std::move(d));
	loader.RegisterFunction(std::move(info));
}

// Overloads of one scalar: each is named with as many of parameter_names as it takes and gets
// a description of its own that states its parameter_types -- duckdb_functions() matches a
// description to an overload by those types, and discards untyped ones when there are several
// (see RegisterDocTableFunctionSet and test/sql/idoc_function_docs.test).
namespace idoc_doc_detail {
// A function's argument types: the signature's parameters on DuckDB 2.0, the public field before.
template <class F>
auto Arguments(const F &f, int) -> decltype(f.GetSignature().GetParameters()[0].GetType(), vector<LogicalType>()) {
	vector<LogicalType> types;
	for (auto &parameter : f.GetSignature().GetParameters()) {
		types.push_back(parameter.GetType());
	}
	return types;
}
template <class F>
auto Arguments(const F &f, long) -> decltype(f.arguments, vector<LogicalType>()) {
	return f.arguments;
}
} // namespace idoc_doc_detail

inline void RegisterDocScalarFunctionSet(ExtensionLoader &loader, const string &name,
                                         vector<ScalarFunction> overloads, string description,
                                         vector<string> examples, vector<string> parameter_names = {}) {
	// Named and marked fallible before they join the set: in DuckDB 2.0 a set holds its
	// overloads as shared_ptr<const ScalarFunction>.
	vector<FunctionDescription> descriptions;
	ScalarFunctionSet set(duckdb_compat::FunctionName(name));
	for (auto &fun : overloads) {
		auto arguments = idoc_doc_detail::Arguments(fun, 0);
		vector<string> names(parameter_names.begin(),
		                     parameter_names.begin() + std::min(parameter_names.size(), arguments.size()));
		duckdb_compat::NameParameters(fun, names);
		duckdb_compat::SetFallible(fun);
		FunctionDescription d;
		d.description = description;
		d.examples = examples;
		d.categories = {"sap", "idoc"};
		d.parameter_names = names;
		d.parameter_types = arguments;
		descriptions.push_back(std::move(d));
		set.AddFunction(std::move(fun));
	}
	CreateScalarFunctionInfo info(std::move(set));
	info.descriptions = std::move(descriptions);
	loader.RegisterFunction(std::move(info));
}

} // namespace duckdb
