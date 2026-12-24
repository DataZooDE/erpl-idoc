#define DUCKDB_EXTENSION_MAIN

#include "erpl_idoc_extension.hpp"
#include "idoc_functions.hpp"
#include "idoc_doc.hpp"
#include "idoc_multifile.hpp"
#include "duckdb.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/database.hpp"
#include <duckdb/parser/parsed_data/create_scalar_function_info.hpp>

#include "telemetry_duckdb.hpp"
#include "erpl_idoc_banner.hpp"

#include <cstdlib>

// The release version, as `git describe` gives it at build time (duckdb_extensions() shows the same).
#ifdef EXT_VERSION_ERPL_IDOC
#define ERPL_IDOC_VERSION_STRING EXT_VERSION_ERPL_IDOC
#else
#define ERPL_IDOC_VERSION_STRING "dev"
#endif

namespace duckdb {

// Default (public) PostHog project key, shared with the rest of the erpl family.
static const char *ERPL_TELEMETRY_KEY = "phc_t3wwRLtpyEmLHYaZCSszG0MqVr74J6wnCrj9D41zk2t";

static void OnTelemetryEnabled(ClientContext &, SetScope, Value &parameter) {
	PostHogTelemetry::Instance().SetEnabled(parameter.GetValue<bool>());
}
static void OnTelemetryKey(ClientContext &, SetScope, Value &parameter) {
	PostHogTelemetry::Instance().SetAPIKey(parameter.GetValue<std::string>());
}

// The size settings are checked when they are SET, not in whichever later query reads them.
static void OnSplitSize(ClientContext &, SetScope, Value &parameter) {
	IdocParseSize("erpl_idoc_split_size", parameter.ToString());
}
static void OnCopySortMemory(ClientContext &, SetScope, Value &parameter) {
	IdocParseSize("erpl_idoc_copy_sort_memory", parameter.ToString());
}
static void OnSplitThreads(ClientContext &, SetScope, Value &parameter) {
	if (!parameter.IsNull() && parameter.GetValue<int64_t>() < 0) {
		throw InvalidInputException("erpl_idoc_split_threads: %s is not a number of threads (0 = all of DuckDB's)",
		                            parameter.ToString());
	}
}

// erpl_idoc_query_arguments and erpl_idoc_inherit_states are host policy: one value for the whole
// database, set before the host hands out connections (and then frozen with lock_configuration,
// which DuckDB checks before any SET or RESET reaches this callback).
static void OnGlobalOnly(ClientContext &, SetScope scope, Value &) {
	if (scope == SetScope::SESSION) {
		throw InvalidInputException("this erpl_idoc setting holds for the whole database: use SET GLOBAL (or plain "
		                            "SET), not SET SESSION");
	}
}

static void RegisterConfiguration(DatabaseInstance &instance) {
	auto &config = DBConfig::GetConfig(instance);
	config.AddExtensionOption("erpl_telemetry_enabled",
	                          "Enable anonymous ERPL telemetry (opt-out); see https://erpl.io/telemetry.",
	                          LogicalTypeId::BOOLEAN, Value(true), OnTelemetryEnabled);
	config.AddExtensionOption("erpl_telemetry_key", "PostHog project key for ERPL telemetry.",
	                          LogicalTypeId::VARCHAR, Value(ERPL_TELEMETRY_KEY), OnTelemetryKey);
	config.AddExtensionOption("erpl_idoc_split_size",
	                          "Read an IDoc file of at least twice this size with several threads, in ranges of about "
	                          "this size cut at control records, e.g. '32MiB' ('0' = one thread per file).",
	                          LogicalTypeId::VARCHAR, Value("32MiB"), OnSplitSize);
	config.AddExtensionOption("erpl_idoc_copy_sort_memory",
	                          "Memory a grouped COPY (file_column) sorts in at a time, e.g. '256MiB'; a larger group is "
	                          "sorted in runs on disk and merged.",
	                          LogicalTypeId::VARCHAR, Value("256MiB"), OnCopySortMemory);
	config.AddExtensionOption("erpl_idoc_split_threads",
	                          "At most this many threads read the ranges of a split IDoc file (0 = all of DuckDB's "
	                          "threads); each thread of an order-keeping COPY or CREATE TABLE AS buffers its rows.",
	                          LogicalTypeId::BIGINT, Value::BIGINT(8), OnSplitThreads);
	config.AddExtensionOption("erpl_idoc_query_arguments",
	                          "Allow a dictionary or structure argument to be a query, e.g. '(SELECT * FROM my_dict "
	                          "WHERE ...)' (it must be exactly one SELECT); false refuses it, for a host that passes "
	                          "arguments its users typed.",
	                          LogicalTypeId::BOOLEAN, Value::BOOLEAN(true), OnGlobalOnly, SetScope::GLOBAL);
	config.AddExtensionOption("erpl_idoc_inherit_states",
	                          "Comma-separated ClientContextState keys that the connections erpl_idoc opens for itself "
	                          "(dictionary reads, sap_idoc_sap_records' EDID4 batches) take over from the caller's "
	                          "connection, for a host that judges calls by them; empty = none. A key the caller has no "
	                          "state under is skipped.",
	                          LogicalTypeId::VARCHAR, Value(""), OnGlobalOnly, SetScope::GLOBAL);
}

// Minimal M0 smoke function: proves the extension loads and registers.
// Real IDoc reader/writer/COPY functions are registered in later milestones.
inline void IdocVersionScalarFun(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &name_vector = args.data[0];
	UnaryExecutor::Execute<string_t, string_t>(name_vector, result, args.size(), [&](string_t name) {
		return StringVector::AddString(result, "erpl_idoc " + name.GetString());
	});
}

} // namespace duckdb

// Deliberately outside namespace duckdb: the banner library is DuckDB-agnostic
// (the same header serves erpl-adt and flapi), and the guard macro refers to
// this object from every guarded source file, all of which declare it at global
// scope via erpl_idoc_banner.hpp.
const datazoo::BannerInfo ERPL_IDOC_BANNER {"erpl_idoc", ERPL_IDOC_VERSION_STRING,
                                            "https://github.com/DataZooDE/erpl-idoc"};

namespace duckdb {

static bool EnvTruthy(const char *name) {
	auto v = std::getenv(name);
	if (!v || !*v) {
		return false;
	}
	string s = StringUtil::Lower(v);
	return s != "0" && s != "false" && s != "no";
}

static void LoadInternal(ExtensionLoader &loader) {
	loader.SetDescription("SAP IDoc flat-file reader and writer for DuckDB — read IDoc files as tables and "
	                      "emit byte-valid IDoc files from SQL. Offline core; live-SAP access via erpl_rfc.");

	// Anonymous, opt-out telemetry; see TELEMETRY.md.
	// Before any event: none is sent while enable_external_access is false.
	FollowExternalAccess(loader.GetDatabaseInstance());
	auto &telemetry = PostHogTelemetry::Instance();
	telemetry.SetAPIKey(ERPL_TELEMETRY_KEY);
	telemetry.SetProduct("erpl_idoc", ERPL_IDOC_VERSION_STRING, "oss");
	// A self-hosted collector, and the loopback recorder of scripts/test_telemetry.sh.
	if (auto host = std::getenv("ERPL_IDOC_TELEMETRY_HOST")) {
		telemetry.SetHost(host);
	}
	// The load event is queued here, before any SET can run, so the opt-outs that reach it are
	// environment variables: DO_NOT_TRACK (the cross-tool convention) and DATAZOO_DISABLE_TELEMETRY.
	if (EnvTruthy("DO_NOT_TRACK") || EnvTruthy("DATAZOO_DISABLE_TELEMETRY")) {
		telemetry.SetEnabled(false);
	} else {
		telemetry.AssociateGroup("deployment", PostHogTelemetry::GetDistinctId());
		telemetry.CaptureExtensionLoad("erpl_idoc", ERPL_IDOC_VERSION_STRING);
	}
	RegisterConfiguration(loader.GetDatabaseInstance());

	RegisterDocScalarFunction(
	    loader, ScalarFunction("sap_idoc_version", {LogicalType::VARCHAR}, LogicalType::VARCHAR, DATAZOO_GUARD(ERPL_IDOC_BANNER, IdocVersionScalarFun)),
	    "Smoke/echo function proving erpl_idoc is loaded; returns 'erpl_idoc <arg>'.",
	    {"SELECT sap_idoc_version('ok')"}, {"tag"});

	RegisterIdocReaderFunctions(loader);
	RegisterIdocTypedReaderFunctions(loader);
	RegisterIdocEncoderFunctions(loader);
	RegisterIdocEncodeSegmentFunction(loader);
	RegisterIdocDecodeFunctions(loader);
	RegisterIdocCopyFunction(loader);
	RegisterIdocMacros(loader);
	RegisterIdocValidateFunctions(loader);
	RegisterIdocSapRecordsFunction(loader);
	RegisterIdocDictFunctions(loader);
	RegisterIdocXmlFunctions(loader);

	datazoo::RegisterBannerOption(loader);
	// Last, so a load that fails earlier never advertises itself. Silent unless
	// stderr is a terminal and the ~/.duckdb stamp is over a day old.
	datazoo::ShowBanner(ERPL_IDOC_BANNER);
}

void ErplIdocExtension::Load(ExtensionLoader &loader) {
	LoadInternal(loader);
}
std::string ErplIdocExtension::Name() {
	return "erpl_idoc";
}

std::string ErplIdocExtension::Version() const {
#ifdef EXT_VERSION_ERPL_IDOC
	return EXT_VERSION_ERPL_IDOC;
#else
	return "";
#endif
}

} // namespace duckdb

extern "C" {

DUCKDB_CPP_EXTENSION_ENTRY(erpl_idoc, loader) {
	duckdb::LoadInternal(loader);
}
}
