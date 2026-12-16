#pragma once
// Reading an erpl_idoc setting from a ClientContext: the key is a string before DuckDB 2.0, an
// Identifier after.

#include "duckdb.hpp"
#include "duckdb/main/client_context.hpp"

#include "duckdb_compat.hpp"

#include <string>

namespace duckdb {

namespace idoc_detail {
template <class C>
auto Setting(C &context, const std::string &key, Value &v, int) -> decltype(context.TryGetCurrentSetting(key, v)) {
	return context.TryGetCurrentSetting(key, v);
}
template <class C>
auto Setting(C &context, const std::string &key, Value &v, long)
    -> decltype(context.TryGetCurrentSetting(duckdb_compat::IdentifierType(key), v)) {
	return context.TryGetCurrentSetting(duckdb_compat::IdentifierType(key), v);
}
} // namespace idoc_detail

//! The setting's value, or NULL when it is not set (or not registered).
inline Value IdocSetting(ClientContext &context, const std::string &key) {
	Value v;
	if (!idoc_detail::Setting(context, key, v, 0)) {
		return Value();
	}
	return v;
}

} // namespace duckdb
