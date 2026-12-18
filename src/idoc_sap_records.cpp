// sap_idoc_sap_records, the EDID4 half (perf plan phase 6): the segments of the IDocs a filter
// selects, read from SAP in batches of batch_size IDocs -- one /SAPDS/RFC_READ_TABLE2 call per
// batch, so neither SAP nor DuckDB holds a whole DOCNUM range at once.
//
// sap_rfc_invoke takes its arguments as constants at bind time, so a macro cannot call it once
// per batch. This in-out function takes the IDoc numbers (from sap_idoc_sap_control) as its input
// table and runs each batch's call on a connection of its own (IdocChildConnection), which sees the
// same database, secrets and session settings, and the caller's states that erpl_idoc_inherit_states
// names. A batch names its IDocs (DOCNUM IN (...)), not a range: input
// split across threads gives each thread IDoc numbers that interleave with another's.

#include "duckdb.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

#include "duckdb_compat.hpp"
#include "idoc_child_connection.hpp"
#include "idoc_doc.hpp"
#include "idoc_functions.hpp"
#include "idoc_sap_options.hpp"

#include <deque>

namespace duckdb {

namespace {

constexpr int64_t DEFAULT_BATCH = 100;

struct Edid4Bind : public TableFunctionData {
	idx_t batch_size = DEFAULT_BATCH;
	std::string secret; // the sap_rfc secret for every batch's call; empty = erpl_rfc's default
};

struct Edid4Local : public LocalTableFunctionState {
	vector<std::string> pending;   // IDoc numbers waiting for their batch
	std::deque<std::string> rows;  // fetched EDID4 work areas, not yet emitted
	bool input_taken = false;      // the current input chunk is in `pending` already
	unique_ptr<Connection> con;
};

unique_ptr<FunctionData> Edid4BindFun(ClientContext &context, TableFunctionBindInput &input,
                                      vector<LogicalType> &return_types,
                                      duckdb_compat::BindNames &names) {
	auto bind = make_uniq<Edid4Bind>();
	if (input.input_table_types.size() != 1 || input.input_table_types[0].id() != LogicalTypeId::VARCHAR) {
		throw BinderException("__erpl_idoc_sap_edid4 expects one VARCHAR column of IDoc numbers");
	}
	if (input.inputs.size() > 1 && !input.inputs[1].IsNull()) {
		auto b = input.inputs[1].GetValue<int64_t>();
		if (b < 1 || b > 10000) {
			throw BinderException("sap_idoc_sap_records: batch_size must be between 1 and 10000 IDocs, not %lld",
			                      (long long)b);
		}
		bind->batch_size = static_cast<idx_t>(b);
	}
	auto secret = duckdb_compat::FindNamedParameter(input.named_parameters, "secret");
	if (secret && !secret->IsNull()) {
		bind->secret = secret->ToString();
	}
	return_types = {LogicalType::VARCHAR};
	duckdb_compat::AssignBindNames(names, {"wa"});
	return std::move(bind);
}

unique_ptr<LocalTableFunctionState> Edid4InitLocal(ExecutionContext &, TableFunctionInitInput &,
                                                   GlobalTableFunctionState *) {
	return make_uniq<Edid4Local>();
}

// A DuckDB string literal.
std::string Lit(const std::string &s) {
	return "'" + StringUtil::Replace(s, "'", "''") + "'";
}

// One batch: its IDocs' EDID4 rows, appended to l.rows.
void FetchBatch(ClientContext &context, const Edid4Bind &bind, Edid4Local &l, idx_t count) {
	if (count == 0) {
		return;
	}
	if (!l.con) {
		l.con = IdocChildConnection(context);
	}
	auto lines = erpl_idoc::Edid4OptionLines(l.pending, count);
	std::string options;
	for (auto &line : lines) {
		options += (options.empty() ? "" : ", ") + std::string("{'TEXT': ") + Lit(line) + "}";
	}
	auto sql = "SELECT u.WA FROM sap_rfc_invoke('/SAPDS/RFC_READ_TABLE2', {'QUERY_TABLE': 'EDID4', "
	           "'FIELDS': [{'FIELDNAME': 'DOCNUM'}, {'FIELDNAME': 'SEGNUM'}, {'FIELDNAME': 'SEGNAM'}, "
	           "{'FIELDNAME': 'PSGNUM'}, {'FIELDNAME': 'HLEVEL'}, {'FIELDNAME': 'SDATA'}], "
	           "'OPTIONS': [" +
	           options + "]}" + (bind.secret.empty() ? std::string() : ", secret := " + Lit(bind.secret)) +
	           ") x, UNNEST(x.TBLOUT2048) AS t(u)";
	auto result = l.con->Query(sql);
	if (result->HasError()) {
		throw IOException("sap_idoc_sap_records: reading EDID4 failed: %s", result->GetError());
	}
	for (auto &row : duckdb_compat::FetchRows(*result)) {
		if (!row[0].IsNull()) {
			l.rows.push_back(row[0].ToString());
		}
	}
	l.pending.erase(l.pending.begin(), l.pending.begin() + static_cast<std::ptrdiff_t>(count));
}

idx_t Emit(Edid4Local &l, DataChunk &output) {
	auto out = duckdb_compat::FlatData<string_t>(output.data[0]);
	idx_t n = 0;
	while (n < STANDARD_VECTOR_SIZE && !l.rows.empty()) {
		out[n++] = StringVector::AddString(output.data[0], l.rows.front());
		l.rows.pop_front();
	}
	duckdb_compat::SetChildCardinality(output, n);
	return n;
}

OperatorResultType Edid4InOut(ExecutionContext &context, TableFunctionInput &data, DataChunk &input,
                              DataChunk &output) {
	auto &bind = data.bind_data->Cast<Edid4Bind>();
	auto &l = data.local_state->Cast<Edid4Local>();
	if (!l.input_taken) {
		UnifiedVectorFormat f;
		input.data[0].ToUnifiedFormat(input.size(), f);
		auto docs = UnifiedVectorFormat::GetData<string_t>(f);
		for (idx_t i = 0; i < input.size(); i++) {
			auto idx = f.sel->get_index(i);
			if (f.validity.RowIsValid(idx)) {
				l.pending.push_back(docs[idx].GetString());
			}
		}
		l.input_taken = true;
	}
	while (l.rows.size() < STANDARD_VECTOR_SIZE && l.pending.size() >= bind.batch_size) {
		FetchBatch(context.client, bind, l, bind.batch_size);
	}
	Emit(l, output);
	if (!l.rows.empty() || l.pending.size() >= bind.batch_size) {
		return OperatorResultType::HAVE_MORE_OUTPUT;
	}
	l.input_taken = false;
	return OperatorResultType::NEED_MORE_INPUT;
}

OperatorFinalizeResultType Edid4Final(ExecutionContext &context, TableFunctionInput &data, DataChunk &output) {
	auto &bind = data.bind_data->Cast<Edid4Bind>();
	auto &l = data.local_state->Cast<Edid4Local>();
	if (l.rows.empty() && !l.pending.empty()) {
		FetchBatch(context.client, bind, l, l.pending.size());
	}
	Emit(l, output);
	return l.rows.empty() && l.pending.empty() ? OperatorFinalizeResultType::FINISHED
	                                           : OperatorFinalizeResultType::HAVE_MORE_OUTPUT;
}

} // namespace

void RegisterIdocSapRecordsFunction(ExtensionLoader &loader) {
	TableFunction edid4("__erpl_idoc_sap_edid4", {LogicalType::TABLE, LogicalType::BIGINT}, nullptr, Edid4BindFun,
	                    nullptr, Edid4InitLocal);
	edid4.in_out_function = Edid4InOut;
	edid4.in_out_function_final = Edid4Final;
	duckdb_compat::AddNamedParameter(edid4, "secret", LogicalType::VARCHAR);
	RegisterDocTableFunction(loader, std::move(edid4),
	                         "Internal to sap_idoc_sap_records: EDID4 work areas of the given IDoc numbers, read in "
	                         "batches of batch_size IDocs, with the sap_rfc secret named by secret.",
	                         {}, {"docnums", "batch_size"});
}

} // namespace duckdb
