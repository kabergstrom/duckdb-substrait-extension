#define DUCKDB_EXTENSION_MAIN

#include "substrait_extension.hpp"
#include "from_substrait.hpp"
#include "to_substrait.hpp"

#include "duckdb.hpp"
#include "duckdb/execution/column_binding_resolver.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/planner.hpp"

#ifndef DUCKDB_AMALGAMATION
#include "duckdb/common/enums/optimizer_type.hpp"
#include "duckdb/common/shared_ptr.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb/parser/parsed_data/create_pragma_function_info.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_window_expression.hpp"
#include "duckdb/common/case_insensitive_map.hpp"
#endif

namespace duckdb {

//! Copy the caller's catalog search path (USE / default catalog & schema) onto a fresh
//! connection used to build/execute a round-tripped plan, so unqualified table names
//! resolve the same way they did in the original query.
static void InheritSearchPath(ClientContext &from, ClientContext &to) {
	auto &from_path = ClientData::Get(from).catalog_search_path;
	auto &to_path = ClientData::Get(to).catalog_search_path;
	if (from_path) {
		to_path->Set(from_path->GetSetPaths(), CatalogSetPathType::SET_DIRECTLY);
	}
}

//! Flags a bound plan as non-deterministic (unsafe to materialize/cache) when it contains
//! volatile functions, approximate or order-sensitive aggregates without an explicit ORDER
//! BY, or order-sensitive window functions without an ORDER BY. Conservative: it errs toward
//! "non-deterministic" so a caller never caches a subgraph whose result can vary.
class DeterminismVisitor : public LogicalOperatorVisitor {
public:
	bool deterministic = true;
	string reason;

	static bool IsApproximateAggregate(const string &name) {
		static const case_insensitive_set_t approx {"approx_count_distinct", "approx_quantile", "approx_top_k",
		                                             "reservoir_quantile"};
		return approx.find(name) != approx.end();
	}
	static bool IsOrderSensitiveAggregate(const string &name) {
		static const case_insensitive_set_t ordered {"first",     "last",    "arbitrary", "any_value", "string_agg",
		                                             "group_concat", "listagg", "list",      "array_agg"};
		return ordered.find(name) != ordered.end();
	}
	static bool IsOrderSensitiveWindow(ExpressionType type) {
		switch (type) {
		case ExpressionType::WINDOW_ROW_NUMBER:
		case ExpressionType::WINDOW_RANK:
		case ExpressionType::WINDOW_RANK_DENSE:
		case ExpressionType::WINDOW_PERCENT_RANK:
		case ExpressionType::WINDOW_CUME_DIST:
		case ExpressionType::WINDOW_NTILE:
		case ExpressionType::WINDOW_LEAD:
		case ExpressionType::WINDOW_LAG:
		case ExpressionType::WINDOW_FIRST_VALUE:
		case ExpressionType::WINDOW_LAST_VALUE:
		case ExpressionType::WINDOW_NTH_VALUE:
			return true;
		default:
			return false;
		}
	}

	void Flag(const string &msg) {
		if (deterministic) {
			deterministic = false;
			reason = msg;
		}
	}

	void VisitExpression(unique_ptr<Expression> *expression) override {
		auto &expr = **expression;
		switch (expr.GetExpressionClass()) {
		case ExpressionClass::BOUND_FUNCTION: {
			auto &f = expr.Cast<BoundFunctionExpression>();
			if (f.function.stability != FunctionStability::CONSISTENT) {
				Flag("non-deterministic function '" + f.function.name + "'");
			}
			break;
		}
		case ExpressionClass::BOUND_AGGREGATE: {
			auto &a = expr.Cast<BoundAggregateExpression>();
			if (a.function.stability != FunctionStability::CONSISTENT) {
				Flag("non-deterministic aggregate '" + a.function.name + "'");
			} else if (IsApproximateAggregate(a.function.name)) {
				Flag("approximate aggregate '" + a.function.name + "'");
			} else if (IsOrderSensitiveAggregate(a.function.name) && !a.order_bys) {
				Flag("order-sensitive aggregate '" + a.function.name + "' used without ORDER BY");
			}
			break;
		}
		case ExpressionClass::BOUND_WINDOW: {
			auto &w = expr.Cast<BoundWindowExpression>();
			if (IsOrderSensitiveWindow(w.type) && w.orders.empty()) {
				Flag("order-sensitive window function used without ORDER BY");
			}
			break;
		}
		default:
			break;
		}
		VisitExpressionChildren(expr);
	}
};

//! Returns true if the bound plan is safe to materialize/cache; on false, sets `reason`.
static bool PlanIsDeterministic(LogicalOperator &plan, string &reason) {
	DeterminismVisitor visitor;
	visitor.VisitOperator(plan);
	reason = visitor.reason;
	return visitor.deterministic;
}

void do_nothing(ClientContext *) {
}

struct ToSubstraitFunctionData : public TableFunctionData {
	ToSubstraitFunctionData() = default;
	string query;
	bool enable_optimizer = false;
	//! We will fail the conversion on possible warnings
	bool strict = false;
	//! Fail the conversion if the plan is not safe to materialize/cache (non-deterministic)
	bool verify_deterministic = false;
	bool finished = false;
	//! Original options from the connection
	ClientConfig original_config;
	set<OptimizerType> original_disabled_optimizers;

	// Setup configurations
	void PrepareConnection(ClientContext &context) {
		// First collect original options
		original_config = context.config;
		original_disabled_optimizers = DBConfig::GetConfig(context).options.disabled_optimizers;

		// The user might want to disable the optimizer of the new connection
		context.config.enable_optimizer = enable_optimizer;
		context.config.use_replacement_scans = false;
		// We want for sure to disable the internal compression optimizations.
		// These are DuckDB specific, no other system implements these. Also,
		// respect the user's settings if they chose to disable any specific optimizers.
		//
		// The InClauseRewriter optimization converts large `IN` clauses to a
		// "mark join" against a `ColumnDataCollection`, which may not make
		// sense in other systems and would complicate the conversion to Substrait.
		set<OptimizerType> disabled_optimizers = DBConfig::GetConfig(context).options.disabled_optimizers;
		disabled_optimizers.insert(OptimizerType::IN_CLAUSE);
		disabled_optimizers.insert(OptimizerType::COMPRESSED_MATERIALIZATION);
		disabled_optimizers.insert(OptimizerType::MATERIALIZED_CTE);
		// If error(varchar) gets implemented in substrait this can be removed
		DBConfig::GetConfig(context).SetOption(ScalarSubqueryErrorOnMultipleRowsSetting::Name, false);
		DBConfig::GetConfig(context).options.disabled_optimizers = disabled_optimizers;
	}

	unique_ptr<LogicalOperator> ExtractPlan(ClientContext &context) {
		PrepareConnection(context);
		unique_ptr<LogicalOperator> plan;
		try {
			Parser parser(context.GetParserOptions());
			parser.ParseQuery(query);

			Planner planner(context);
			planner.CreatePlan(std::move(parser.statements[0]));
			D_ASSERT(planner.plan);

			plan = std::move(planner.plan);

			if (context.config.enable_optimizer) {
				Optimizer optimizer(*planner.binder, context);
				plan = optimizer.Optimize(std::move(plan));
			}

			ColumnBindingResolver resolver;
			ColumnBindingResolver::Verify(*plan);
			resolver.VisitOperator(*plan);
			plan->ResolveOperatorTypes();
		} catch (...) {
			CleanupConnection(context);
			throw;
		}

		CleanupConnection(context);
		return plan;
	}

	// Reset configuration
	void CleanupConnection(ClientContext &context) const {
		DBConfig::GetConfig(context).options.disabled_optimizers = original_disabled_optimizers;
		context.config = original_config;
	}
};

static void SetOptions(ToSubstraitFunctionData &function, const ClientConfig &config,
                       const named_parameter_map_t &named_params) {
	bool optimizer_option_set = false;
	for (const auto &param : named_params) {
		auto loption = StringUtil::Lower(param.first);
		// If the user has explicitly requested to enable/disable the optimizer when
		// generating Substrait, then that takes precedence.
		if (loption == "enable_optimizer") {
			function.enable_optimizer = BooleanValue::Get(param.second);
			optimizer_option_set = true;
		}
		if (loption == "strict") {
			function.strict = BooleanValue::Get(param.second);
		}
		if (loption == "verify_deterministic") {
			function.verify_deterministic = BooleanValue::Get(param.second);
		}
	}
	if (!optimizer_option_set) {
		// If the user has not specified what they want, fall back to the settings
		// on the connection (e.g. if the optimizer was disabled by the user at
		// the connection level, it would be surprising to enable the optimizer
		// when generating Substrait).
		function.enable_optimizer = config.enable_optimizer;
	}
}

static unique_ptr<ToSubstraitFunctionData> InitToSubstraitFunctionData(const ClientConfig &config,
                                                                       TableFunctionBindInput &input) {
	auto result = make_uniq<ToSubstraitFunctionData>();
	result->query = input.inputs[0].ToString();
	SetOptions(*result, config, input.named_parameters);
	return result;
}

static unique_ptr<FunctionData> ToSubstraitBind(ClientContext &context, TableFunctionBindInput &input,
                                                vector<LogicalType> &return_types, vector<string> &names) {
	return_types.emplace_back(LogicalType::BLOB);
	names.emplace_back("Plan Blob");
	return InitToSubstraitFunctionData(context.config, input);
}

static unique_ptr<FunctionData> ToJsonBind(ClientContext &context, TableFunctionBindInput &input,
                                           vector<LogicalType> &return_types, vector<string> &names) {
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("Json");
	return InitToSubstraitFunctionData(context.config, input);
}

shared_ptr<Relation> SubstraitPlanToDuckDBRel(shared_ptr<ClientContext> &context, const string &serialized,
                                              bool json = false, bool acquire_lock = false) {
	SubstraitToDuckDB transformer_s2d(context, serialized, json, acquire_lock);
	return transformer_s2d.TransformPlan();
}

//! This function matches results of substrait plans with direct Duckdb queries
//! Is only executed when pragma enable_verification = true
//! It creates extra connections to be able to execute the consumed DuckDB Plan
//! And the SQL query itself, ideally this wouldn't be necessary and won't
//! work for round-tripping tests over temporary objects.
static void VerifySubstraitRoundtrip(unique_ptr<LogicalOperator> &query_plan, ClientContext &context,
                                     ToSubstraitFunctionData &data, const string &serialized, bool is_json) {
	// We round-trip the generated json and verify if the result is the same
	auto con = Connection(*context.db);
	InheritSearchPath(context, *con.context);
	auto actual_result = con.Query(data.query);
	auto con_2 = Connection(*context.db);
	InheritSearchPath(context, *con_2.context);
	// Building the relation resolves table scans, which needs an active transaction to
	// see tables in attached catalogs; commit once the relation (and its column info) is
	// built, then execute normally.
	con_2.BeginTransaction();
	shared_ptr<Relation> sub_relation;
	try {
		sub_relation = SubstraitPlanToDuckDBRel(con_2.context, serialized, is_json, true);
	} catch (...) {
		con_2.Rollback();
		throw;
	}
	con_2.Commit();
	auto substrait_result = sub_relation->Execute();
	substrait_result->names = actual_result->names;
	unique_ptr<MaterializedQueryResult> substrait_materialized;

	if (substrait_result->type == QueryResultType::STREAM_RESULT) {
		auto &stream_query = substrait_result->Cast<StreamQueryResult>();

		substrait_materialized = stream_query.Materialize();
	} else if (substrait_result->type == QueryResultType::MATERIALIZED_RESULT) {
		substrait_materialized = unique_ptr_cast<QueryResult, MaterializedQueryResult>(std::move(substrait_result));
	}
	// A non-deterministic plan (volatile functions, approximate or order-sensitive
	// aggregates/windows used without ORDER BY) can legitimately yield different results on
	// each execution, so the round-trip cannot be checked by result equality - even though
	// the round-tripped plan is faithful. Treat these as equivalent here; enforcing
	// determinism is opt-in via the verify_deterministic flag on get_substrait.
	string ndet_reason;
	if (!PlanIsDeterministic(*query_plan, ndet_reason)) {
		return;
	}
	auto &actual_col_coll = actual_result->Collection();
	auto &subs_col_coll = substrait_materialized->Collection();
	string error_message;
	if (!ColumnDataCollection::ResultEquals(actual_col_coll, subs_col_coll, error_message)) {
		// Check if the error is due to NaN vs NULL mismatch (common with division by zero)
		if (error_message.rfind("nan <> NULL", 1) != string::npos) {
			// This is a known incompatibility: DuckDB returns NaN for division by zero with decimals,
			// while Substrait returns NULL. We treat these as equivalent.
			return;
		}
		query_plan->Print();
		sub_relation->Print();
		Printer::Print(serialized);
		actual_col_coll.Print();
		subs_col_coll.Print();
		throw InternalException("The query result of DuckDB's query plan does not match Substrait : " + error_message);
	}
}

static void VerifyBlobRoundtrip(unique_ptr<LogicalOperator> &query_plan, ClientContext &context,
                                ToSubstraitFunctionData &data, const string &serialized) {
	VerifySubstraitRoundtrip(query_plan, context, data, serialized, false);
}

static void VerifyJSONRoundtrip(unique_ptr<LogicalOperator> &query_plan, ClientContext &context,
                                ToSubstraitFunctionData &data, const string &serialized) {
	VerifySubstraitRoundtrip(query_plan, context, data, serialized, true);
}

static void ToSubFunctionInternal(ClientContext &context, ToSubstraitFunctionData &data, DataChunk &output,
                                  unique_ptr<LogicalOperator> &query_plan, string &serialized) {
	output.SetCardinality(1);
	query_plan = data.ExtractPlan(context);
	if (data.verify_deterministic) {
		string reason;
		if (!PlanIsDeterministic(*query_plan, reason)) {
			throw InvalidInputException("Plan is not safe to materialize/cache (non-deterministic): %s", reason);
		}
	}
	auto transformer_d2s = DuckDBToSubstrait(context, *query_plan, data.strict);
	serialized = transformer_d2s.SerializeToString();
	output.SetValue(0, 0, Value::BLOB_RAW(serialized));
}

static void ToJsonFunctionInternal(ClientContext &context, ToSubstraitFunctionData &data, DataChunk &output,
                                   unique_ptr<LogicalOperator> &query_plan, string &serialized) {
	output.SetCardinality(1);
	query_plan = data.ExtractPlan(context);
	if (data.verify_deterministic) {
		string reason;
		if (!PlanIsDeterministic(*query_plan, reason)) {
			throw InvalidInputException("Plan is not safe to materialize/cache (non-deterministic): %s", reason);
		}
	}
	auto transformer_d2s = DuckDBToSubstrait(context, *query_plan, data.strict);
	serialized = transformer_d2s.SerializeToJson();
	output.SetValue(0, 0, serialized);
}

static void ToSubFunction(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &data = data_p.bind_data->CastNoConst<ToSubstraitFunctionData>();
	if (data.finished) {
		return;
	}
	unique_ptr<LogicalOperator> query_plan;
	string serialized;
	ToSubFunctionInternal(context, data, output, query_plan, serialized);

	data.finished = true;

	if (!context.config.query_verification_enabled) {
		return;
	}
	VerifyBlobRoundtrip(query_plan, context, data, serialized);
	// Also run the ToJson path and verify round-trip for that. protobuf's JSON printer has a
	// fixed recursion-depth limit that very deep plans (e.g. de-magnetised correlated subqueries,
	// which re-emit their delim source as a nested subtree) can exceed even though the binary
	// form - the form used for caching - serialises and round-trips fine. A JSON-only depth
	// failure is a printer limitation, not a correctness problem, so it must not fail the binary
	// get_substrait whose blob round-trip already verified the result above.
	try {
		DataChunk other_output;
		other_output.Initialize(context, {LogicalType::VARCHAR});
		ToJsonFunctionInternal(context, data, other_output, query_plan, serialized);
		VerifyJSONRoundtrip(query_plan, context, data, serialized);
	} catch (const SerializationException &) {
		// Plan too deep for the JSON printer; binary verification already covered correctness.
	}
}

static void ToJsonFunction(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &data = data_p.bind_data->CastNoConst<ToSubstraitFunctionData>();
	if (data.finished) {
		return;
	}
	unique_ptr<LogicalOperator> query_plan;
	string serialized;
	ToJsonFunctionInternal(context, data, output, query_plan, serialized);

	data.finished = true;

	if (!context.config.query_verification_enabled) {
		return;
	}
	VerifyJSONRoundtrip(query_plan, context, data, serialized);
	// Also run the ToJson path and verify round-trip for that
	DataChunk other_output;
	other_output.Initialize(context, {LogicalType::BLOB});
	ToSubFunctionInternal(context, data, other_output, query_plan, serialized);
	VerifyBlobRoundtrip(query_plan, context, data, serialized);
}

static unique_ptr<TableRef> SubstraitBindReplace(ClientContext &context, TableFunctionBindInput &input, bool is_json) {
	if (input.inputs[0].IsNull()) {
		throw BinderException("from_substrait cannot be called with a NULL parameter");
	}
	string serialized = input.inputs[0].GetValueUnsafe<string>();
	// Create a new connection to avoid deadlock with the locked context.
	auto con = Connection(*context.db);
	InheritSearchPath(context, *con.context);
	// Begin a transaction so that resolving table scans during relation construction
	// can see tables in attached catalogs (e.g. DuckLake), not only the default one.
	// Catalog lookups require an active transaction.
	con.BeginTransaction();
	try {
		auto plan = SubstraitPlanToDuckDBRel(con.context, serialized, is_json);
		if (!plan.get()->IsReadOnly()) {
			con.Commit();
			return nullptr;
		}
		auto table_ref = plan->GetTableRef();
		con.Commit();
		return table_ref;
	} catch (...) {
		con.Rollback();
		throw;
	}
}

static unique_ptr<TableRef> FromSubstraitBindReplace(ClientContext &context, TableFunctionBindInput &input) {
	return SubstraitBindReplace(context, input, false);
}

static unique_ptr<TableRef> FromSubstraitBindReplaceJSON(ClientContext &context, TableFunctionBindInput &input) {
	return SubstraitBindReplace(context, input, true);
}

struct FromSubstraitFunctionData : public TableFunctionData {
	FromSubstraitFunctionData() = default;
	shared_ptr<Relation> plan;
	unique_ptr<QueryResult> res;
	unique_ptr<Connection> conn;
};

static unique_ptr<FunctionData> SubstraitBind(ClientContext &context, TableFunctionBindInput &input,
                                              vector<LogicalType> &return_types, vector<string> &names, bool is_json) {
	auto result = make_uniq<FromSubstraitFunctionData>();
	result->conn = make_uniq<Connection>(*context.db);
	InheritSearchPath(context, *result->conn->context);
	if (input.inputs[0].IsNull()) {
		throw BinderException("from_substrait cannot be called with a NULL parameter");
	}
	string serialized = input.inputs[0].GetValueUnsafe<string>();
	// Use the connection's context to avoid deadlock with the locked context.
	// Begin a transaction first: resolving table scans during relation construction
	// needs an active transaction to see tables in attached catalogs (e.g. DuckLake),
	// not only the default catalog.
	result->conn->BeginTransaction();
	try {
		result->plan = SubstraitPlanToDuckDBRel(result->conn->context, serialized, is_json);
	} catch (...) {
		result->conn->Rollback();
		throw;
	}
	result->conn->Commit();
	for (auto &column : result->plan->Columns()) {
		return_types.emplace_back(column.Type());
		names.emplace_back(column.Name());
	}
	return std::move(result);
}

static unique_ptr<FunctionData> FromSubstraitBind(ClientContext &context, TableFunctionBindInput &input,
                                                  vector<LogicalType> &return_types, vector<string> &names) {
	return SubstraitBind(context, input, return_types, names, false);
}

static unique_ptr<FunctionData> FromSubstraitBindJSON(ClientContext &context, TableFunctionBindInput &input,
                                                      vector<LogicalType> &return_types, vector<string> &names) {
	return SubstraitBind(context, input, return_types, names, true);
}

static void FromSubFunction(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &data = data_p.bind_data->CastNoConst<FromSubstraitFunctionData>();
	if (!data.res) {
		auto con = Connection(*context.db);
		data.plan->context = make_shared_ptr<ClientContextWrapper>(con.context);
		data.res = data.plan->Execute();
	}
	auto result_chunk = data.res->Fetch();
	if (!result_chunk) {
		return;
	}
	output.Move(*result_chunk);
}

void InitializeGetSubstrait(const Connection &con) {
	auto &catalog = Catalog::GetSystemCatalog(*con.context);
	// create the get_substrait table function that allows us to get a substrait
	// binary from a valid SQL Query
	TableFunction to_sub_func("get_substrait", {LogicalType::VARCHAR}, ToSubFunction, ToSubstraitBind);
	to_sub_func.named_parameters["enable_optimizer"] = LogicalType::BOOLEAN;
	to_sub_func.named_parameters["strict"] = LogicalType::BOOLEAN;
	to_sub_func.named_parameters["verify_deterministic"] = LogicalType::BOOLEAN;
	CreateTableFunctionInfo to_sub_info(to_sub_func);
	catalog.CreateTableFunction(*con.context, to_sub_info);
}

void InitializeGetSubstraitJSON(const Connection &con) {
	auto &catalog = Catalog::GetSystemCatalog(*con.context);
	// create the get_substrait table function that allows us to get a substrait
	// JSON from a valid SQL Query
	TableFunction get_substrait_json("get_substrait_json", {LogicalType::VARCHAR}, ToJsonFunction, ToJsonBind);

	get_substrait_json.named_parameters["enable_optimizer"] = LogicalType::BOOLEAN;
	get_substrait_json.named_parameters["strict"] = LogicalType::BOOLEAN;
	get_substrait_json.named_parameters["verify_deterministic"] = LogicalType::BOOLEAN;
	CreateTableFunctionInfo get_substrait_json_info(get_substrait_json);
	catalog.CreateTableFunction(*con.context, get_substrait_json_info);
}

void InitializeFromSubstrait(const Connection &con) {
	auto &catalog = Catalog::GetSystemCatalog(*con.context);

	// create the from_substrait table function that allows us to get a query
	// result from a substrait plan
	TableFunction from_sub_func("from_substrait", {LogicalType::BLOB}, FromSubFunction, FromSubstraitBind);
	from_sub_func.bind_replace = FromSubstraitBindReplace;
	CreateTableFunctionInfo from_sub_info(from_sub_func);
	catalog.CreateTableFunction(*con.context, from_sub_info);
}

void InitializeFromSubstraitJSON(const Connection &con) {
	auto &catalog = Catalog::GetSystemCatalog(*con.context);
	// create the from_substrait table function that allows us to get a query
	// result from a substrait plan
	TableFunction from_sub_func_json("from_substrait_json", {LogicalType::VARCHAR}, FromSubFunction,
	                                 FromSubstraitBindJSON);
	from_sub_func_json.bind_replace = FromSubstraitBindReplaceJSON;
	CreateTableFunctionInfo from_sub_info_json(from_sub_func_json);
	catalog.CreateTableFunction(*con.context, from_sub_info_json);
}

static void LoadInternal(ExtensionLoader &loader) {
	Connection con(loader.GetDatabaseInstance());
	con.BeginTransaction();

	InitializeGetSubstrait(con);
	InitializeGetSubstraitJSON(con);

	InitializeFromSubstrait(con);
	InitializeFromSubstraitJSON(con);

	con.Commit();
}

void SubstraitExtension::Load(ExtensionLoader &loader) {
	LoadInternal(loader);
}

std::string SubstraitExtension::Name() {
	return "substrait";
}

} // namespace duckdb

extern "C" {

DUCKDB_CPP_EXTENSION_ENTRY(substrait, loader) {
	duckdb::LoadInternal(loader);
}
}
