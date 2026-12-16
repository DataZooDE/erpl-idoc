#pragma once
// The connection erpl_idoc opens for itself on the caller's database: to read a dictionary or a
// structure, or to read EDID4 in batches (sap_idoc_sap_records). DuckDB cannot run a query on the
// caller's context while the caller's query runs, so these reads get a connection of their own.
//
// It carries the caller's session settings, and the caller's ClientContextState entries under the
// keys that erpl_idoc_inherit_states names (comma-separated). A host that judges a call by state on
// the caller's connection (a guard, an audit) names its keys there, and then sees these reads as the
// caller's. Only entries the caller has are carried over, so a caller cannot give the child
// connection anything it does not have itself; a key the caller has no entry under (a typo too) is
// skipped without an error, and the child connection then has no entry under it.
//
// The entries are shared, not copied, so their callbacks also run for the child connection's
// queries, and they run inside the caller's statement: after the caller's QueryBegin, per query on
// the child connection TransactionBegin, QueryBegin, TransactionCommit (or TransactionRollback),
// QueryEnd (that order is DuckDB 1.5's BeginQueryInternal/EndQueryInternal; 2.0 arranges them
// differently) -- a dictionary read makes one to three
// such queries, sap_idoc_sap_records one per batch of IDocs, on worker threads, possibly at the same
// time -- and on every DuckDB line all of them before the caller's QueryEnd.

#include "duckdb.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/connection.hpp"

#include "idoc_setting.hpp"

#include <string>
#include <vector>

namespace duckdb {

//! The keys of erpl_idoc_inherit_states: trimmed, empty ones dropped.
inline std::vector<std::string> IdocInheritStateKeys(const std::string &setting) {
	std::vector<std::string> keys;
	for (auto &part : StringUtil::Split(setting, ',')) {
		auto key = part;
		StringUtil::Trim(key);
		if (!key.empty()) {
			keys.push_back(key);
		}
	}
	return keys;
}

//! Puts the caller's state under each key into `child` (replacing what the child has there).
inline void IdocInheritStates(ClientContext &caller, ClientContext &child, const std::vector<std::string> &keys) {
	for (auto &key : keys) {
		auto state = caller.registered_state->Get<ClientContextState>(key);
		if (!state) {
			continue;
		}
		child.registered_state->Remove(key);
		child.registered_state->Insert(key, std::move(state));
	}
}

inline unique_ptr<Connection> IdocChildConnection(ClientContext &context) {
	auto con = make_uniq<Connection>(*context.db);
	// the caller's session settings (the RFC backend, trace, read-table options) apply too
	con->context->config.user_settings = context.config.user_settings;
	auto keys = IdocSetting(context, "erpl_idoc_inherit_states");
	if (!keys.IsNull()) {
		IdocInheritStates(context, *con->context, IdocInheritStateKeys(keys.ToString()));
	}
	return con;
}

} // namespace duckdb
