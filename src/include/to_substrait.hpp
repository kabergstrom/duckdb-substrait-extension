//===----------------------------------------------------------------------===//
//                         DuckDB
//
// to_substrait.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "custom_extensions/custom_extensions.hpp"
#include "duckdb/common/helper.hpp"
#include "duckdb/common/enums/join_type.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/planner/bound_result_modifier.hpp"
#include "duckdb/planner/expression.hpp"
#include "duckdb/planner/joinside.hpp"
#include "duckdb/planner/logical_operator.hpp"
#include "duckdb/planner/table_filter.hpp"
#include "substrait/algebra.pb.h"
#include "substrait/plan.pb.h"
#include <string>
#include <unordered_map>

namespace duckdb {
class DuckDBToSubstrait {
public:
	explicit DuckDBToSubstrait(ClientContext &context, LogicalOperator &dop, bool strict_p)
	    : context(context), strict(strict_p) {
		TransformPlan(dop);
	};

	~DuckDBToSubstrait() {
		plan.Clear();
	}
	//! Serializes the substrait plan to a string
	string SerializeToString() const;
	string SerializeToJson() const;

private:
	//! Transform DuckDB Plan to Substrait Plan
	void TransformPlan(LogicalOperator &dop);
	//! Registers a function
	uint64_t RegisterFunction(const std::string &name, vector<::substrait::Type> &args_types);
	//! Creates a reference to a table column
	static void CreateFieldRef(substrait::Expression *expr, uint64_t col_idx);
	//! In case of struct types we might we do DFS to get all names
	static vector<string> DepthFirstNames(const LogicalType &type);
	static void DepthFirstNamesRecurse(vector<string> &names, const LogicalType &type);
	static substrait::Expression_Literal ToExpressionLiteral(const substrait::Expression &expr);
	void SetTableSchema(const TableCatalogEntry &table, substrait::NamedStruct *schema);
	static void SetNamedTable(const TableCatalogEntry &table, substrait::WriteRel *writeRel);

	//! Transforms Relation Root
	substrait::RelRoot *TransformRootOp(LogicalOperator &dop);
	//! Transforms Common Table Expressions (at root level)
	LogicalOperator *TransformCTE(LogicalMaterializedCTE &dop);
	//! A materialized CTE encountered mid-plan (inside a union/subquery): emit its body as a
	//! top-level plan relation and return the transformed CTE-consuming body.
	substrait::Rel *TransformMaterializedCTE(LogicalOperator &dop);
	//! CHUNK_GET (a scan over a materialized ColumnDataCollection, e.g. a DESCRIBE result): emit
	//! the rows as a virtual table of literal expression rows.
	substrait::Rel *TransformColumnDataGet(LogicalOperator &dop);

	//! Methods to Transform Logical Operators to Substrait Relations
	substrait::Rel *TransformOp(LogicalOperator &dop);
	substrait::Rel *TransformFilter(LogicalOperator &dop);
	substrait::Rel *TransformProjection(LogicalOperator &dop);
	substrait::Rel *TransformUnnest(LogicalOperator &dop);
	substrait::Rel *TransformTopN(LogicalOperator &dop);
	substrait::Rel *TransformLimit(LogicalOperator &dop);
	substrait::Rel *TransformOrderBy(LogicalOperator &dop);
	substrait::Rel *TransformComparisonJoin(LogicalOperator &dop);
	substrait::Rel *TransformAnyJoin(LogicalOperator &dop);
	substrait::Rel *TransformPositionalJoin(LogicalOperator &dop);
	//! DELIM_JOIN: emit as an ordinary join, re-materialising each DELIM_GET magnet as
	//! DISTINCT(project(duplicate_eliminated_columns, delim source)) — "de-magnet" rewrite.
	substrait::Rel *TransformDelimJoin(LogicalOperator &dop);
	substrait::Rel *TransformDelimGet(LogicalOperator &dop);
	//! The delim source + its duplicate-eliminated columns for the DELIM_GET(s) currently in scope.
	struct DelimContext {
		LogicalOperator *source;
		vector<unique_ptr<Expression>> *dup_elim_cols;
	};
	vector<DelimContext> delim_source_stack;
	//! Tags a join/cross rel's common.advanced_extension with the DuckDB JoinRefType (asof,
	//! positional) so the consumer can rebuild a ref type that substrait has no native type for.
	void TagJoinRefType(substrait::RelCommon *common, const string &tag);
	//! Maps a DuckDB JoinType onto the substrait JoinRel join type enum.
	void SetJoinType(JoinType join_type, substrait::JoinRel *sjoin);
	//! True for join types whose output is the left columns only (semi/anti).
	static bool IsLeftOnlyJoin(JoinType join_type);
	substrait::Rel *TransformAggregateGroup(LogicalOperator &dop);
	substrait::Rel *TransformWindow(LogicalOperator &dop);
	substrait::Rel *TransformExpressionGet(LogicalOperator &dop);
	substrait::Rel *TransformGet(LogicalOperator &dop);
	//! Emit the column projection-pushdown mask a LogicalGet recorded, so the consumer can
	//! restrict/reorder a rebuilt scan's columns to match the indices its parents reference.
	void EmitGetProjection(LogicalGet &dget, substrait::ReadRel *sget, bool allow_rowid = false);
	//! Encode a table function (its name, positional args, and named args) and its output schema
	//! as an extension table the consumer can rebuild by re-invoking the function. Used for table
	//! functions with no native substrait mapping (range/generate_series) and EXTERNAL scans
	//! (read_csv/read_json/...). The function re-derives its own schema on rebuild.
	void EmitExtensionTableScan(LogicalGet &dget, substrait::ReadRel *sget);
	substrait::Rel *TransformCrossProduct(LogicalOperator &dop);
	substrait::Rel *TransformUnion(LogicalOperator &dop);
	substrait::Rel *TransformDistinct(LogicalOperator &dop);
	substrait::Rel *CreateSetOperation(LogicalOperator &child_op, substrait::SetRel_SetOp set_op_type);
	substrait::Rel *TransformExcept(LogicalOperator &dop);
	substrait::Rel *TransformIntersect(LogicalOperator &dop);
	substrait::Rel *TransformCreateTable(LogicalOperator &dop);
	substrait::Rel *TransformInsertTable(LogicalOperator &dop);
	substrait::Rel *TransformDeleteTable(LogicalOperator &dop);
	substrait::Rel *TransformCTERef(LogicalOperator &dop);
	//! WITH RECURSIVE: emit base UNION[ALL] recursive as a SetRel tagged with the CTE name, and
	//! emit the recursive self-reference (a CTE_REF) as a tagged read of the CTE name.
	substrait::Rel *TransformRecursiveCTE(LogicalOperator &dop);
	//! table_index -> name for recursive CTEs in scope, so a CTE_REF can be recognised as the
	//! recursive self-reference.
	unordered_map<idx_t, string> recursive_cte_names;
	static vector<LogicalType>::size_type GetColumnCount(LogicalOperator &dop);
	static substrait::Rel *TransformDummyScan();
	substrait::Rel *TransformEmptyResult(LogicalOperator &dop);
	static substrait::RelCommon *CreateOutputMapping(vector<int32_t> vector);
	static bool IsPassthroughProjection(LogicalProjection &dproj, idx_t child_column_count, bool &needs_output_mapping);
	//! Methods to transform different LogicalGet Types (e.g., Table, Parquet)
	//! To Substrait;
	void TransformTableScanToSubstrait(LogicalGet &dget, substrait::ReadRel *sget, BindInfo &bind_info);
	void TransformParquetScanToSubstrait(LogicalGet &dget, substrait::ReadRel *sget, BindInfo &bind_info,
	                                     const FunctionData &bind_data);

	//! Methods to transform DuckDBConstants to Substrait Expressions
	void TransformConstant(const Value &dval, substrait::Expression &sexpr);
	void TransformInteger(const Value &dval, substrait::Expression &sexpr);
	void TransformDouble(const Value &dval, substrait::Expression &sexpr);
	void TransformBigInt(const Value &dval, substrait::Expression &sexpr);
	void TransformDate(const Value &dval, substrait::Expression &sexpr);
	void TransformVarchar(const Value &dval, substrait::Expression &sexpr);
	void TransformBoolean(const Value &dval, substrait::Expression &sexpr);
	void TransformDecimal(const Value &dval, substrait::Expression &sexpr);
	void TransformHugeInt(const Value &dval, substrait::Expression &sexpr);
	void TransformSmallInt(const Value &dval, substrait::Expression &sexpr);
	void TransformFloat(const Value &dval, substrait::Expression &sexpr);
	void TransformTime(const Value &dval, substrait::Expression &sexpr);
	void TransformInterval(const Value &dval, substrait::Expression &sexpr);
	void TransformTimestamp(const Value &dval, substrait::Expression &sexpr);
	void TransformEnum(const Value &dval, substrait::Expression &sexpr);

	//! Methods to transform a DuckDB Expression to a Substrait Expression
	void TransformExpr(Expression &dexpr, substrait::Expression &sexpr, uint64_t col_offset = 0);
	void TransformBoundRefExpression(Expression &dexpr, substrait::Expression &sexpr, uint64_t col_offset);
	void TransformCastExpression(Expression &dexpr, substrait::Expression &sexpr, uint64_t col_offset);
	void TransformFunctionExpression(Expression &dexpr, substrait::Expression &sexpr, uint64_t col_offset);
	void TransformConstantExpression(Expression &dexpr, substrait::Expression &sexpr);
	void TransformComparisonExpression(Expression &dexpr, substrait::Expression &sexpr);
	void TransformBetweenExpression(Expression &dexpr, substrait::Expression &sexpr);
	void TransformConjunctionExpression(Expression &dexpr, substrait::Expression &sexpr, uint64_t col_offset);
	void TransformNotNullExpression(Expression &dexpr, substrait::Expression &sexpr, uint64_t col_offset);
	void TransformIsNullExpression(Expression &dexpr, substrait::Expression &sexpr, uint64_t col_offset);
	void TransformNotExpression(Expression &dexpr, substrait::Expression &sexpr, uint64_t col_offset);
	void TransformCoalesceExpression(Expression &dexpr, substrait::Expression &sexpr, uint64_t col_offset);
	void TransformCaseExpression(Expression &dexpr, substrait::Expression &sexpr);
	void TransformInExpression(Expression &dexpr, substrait::Expression &sexpr);
	//! Transforms a DuckDB Logical Type into a Substrait Type
	substrait::Type DuckToSubstraitType(const LogicalType &type, BaseStatistics *column_statistics = nullptr,
	                                           bool not_null = false, bool preserve_named_struct = true);

	//! Methods to transform DuckDB Filters to Substrait Expression
	substrait::Expression *TransformFilter(uint64_t col_idx, const LogicalType &column_type, const TableFilter &dfilter,
	                                       const LogicalType &return_type);
	substrait::Expression *TransformIsNotNullFilter(uint64_t col_idx, const LogicalType &column_type,
	                                                const TableFilter &dfilter, const LogicalType &return_type);
	substrait::Expression *TransformIsNullFilter(uint64_t col_idx, const LogicalType &column_type,
	                                             const TableFilter &dfilter, const LogicalType &return_type);
	substrait::Expression *TransformConjunctionAndFilter(uint64_t col_idx, const LogicalType &column_type,
	                                                     const TableFilter &dfilter, const LogicalType &return_type);
	substrait::Expression *TransformConjunctionOrFilter(uint64_t col_idx, const LogicalType &column_type,
	                                                    const TableFilter &dfilter, const LogicalType &return_type);
		substrait::Expression *TransformConstantComparisonFilter(uint64_t col_idx, const LogicalType &column_type,
	                                                         const TableFilter &dfilter, const LogicalType &return_type);
		substrait::Expression *TransformStructExtractFilter(uint64_t col_idx, const LogicalType &column_type, const TableFilter &dfilter, const LogicalType &return_type);
		substrait::Expression *TransformExpressionFilter(uint64_t col_idx, const LogicalType &column_type, const TableFilter &dfilter, const LogicalType &return_type);
		substrait::Expression *TransformInFilter(uint64_t col_idx, const LogicalType &column_type, const TableFilter &dfilter, const LogicalType &return_type);
	substrait::Expression *TransformDynamicFilter(uint64_t col_idx, const LogicalType &column_type, const TableFilter &dfilter, const LogicalType &return_type);


	//! Transforms DuckDB Join Conditions to Substrait Expression
	substrait::Expression *TransformJoinCond(const JoinCondition &dcond, uint64_t left_ncol);
	//! Transforms DuckDB Sort Order to Substrait Sort Order
	void TransformOrder(const BoundOrderByNode &dordf, substrait::SortField &sordf);

	static void AllocateFunctionArgument(substrait::Expression_ScalarFunction *scalar_fun,
	                                     substrait::Expression *value);
	static std::string &RemapFunctionName(std::string &function_name);
	static bool IsExtractFunction(const string &function_name);

	//! Creates a Conjunction
	template <typename T, typename FUNC>
	substrait::Expression *CreateConjunction(T &source, const FUNC f, const string &name = "and") {
		substrait::Expression *res = nullptr;
		for (auto &ele : source) {
			auto child_expression = f(ele);
			// Skip null expressions (filters that cannot be pushed down)
			if (!child_expression) {
				continue;
			}
			if (!res) {
				res = child_expression;
			} else {

				auto temp_expr = new substrait::Expression();
				auto scalar_fun = temp_expr->mutable_scalar_function();
				LogicalType boolean_type(LogicalTypeId::BOOLEAN);

				vector<::substrait::Type> args_types {DuckToSubstraitType(boolean_type),
				                                      DuckToSubstraitType(boolean_type)};

				scalar_fun->set_function_reference(RegisterFunction(name, args_types));
				*scalar_fun->mutable_output_type() = DuckToSubstraitType(boolean_type);
				AllocateFunctionArgument(scalar_fun, res);
				AllocateFunctionArgument(scalar_fun, child_expression);
				res = temp_expr;
			}
		}
		return res;
	}

	//! Register a DuckDB type with no native substrait representation as an extension
	//! (user-defined) type keyed by its string form; returns its type anchor.
	uint32_t RegisterType(const string &type_name);

	//! True while transforming a (simple) lambda body, so the bound reference to the single
	//! lambda parameter is emitted as a marker instead of a plain column reference.
	bool in_lambda_body = false;
	//! Number of parameters of the lambda whose body is currently being transformed (so a bound
	//! reference can be tagged with its parameter index for multi-parameter lambdas).
	idx_t lambda_param_count = 0;
	//! Captured outer columns of the current lambda (children beyond the list argument). A bound
	//! reference in the body at index >= lambda_param_count is the (index - lambda_param_count)-th
	//! capture; it is emitted as the corresponding outer-column reference.
	vector<Expression *> lambda_captures;
	//! Column offset to use when emitting a capture's outer-column reference.
	uint64_t lambda_capture_offset = 0;

	//! Variables used to register functions
	unordered_map<string, uint64_t> functions_map;
	unordered_map<string, uint64_t> extension_urn_map;
	unordered_map<string, uint32_t> types_map;
	uint32_t last_type_id = 1;

	//! Remapped DuckDB functions names to Substrait compatible function names
	static const unordered_map<std::string, std::string> function_names_remap;
	static const case_insensitive_set_t valid_extract_subfields;
	//! Variable that holds information about yaml function extensions
	static const SubstraitCustomFunctions custom_functions;
	uint64_t last_function_id = 1;
	uint64_t last_urn_id = 1;
	//! The substrait Plan
	substrait::Plan plan;
	ClientContext &context;
	//! Map the CTE index to the Substrait reference
	vector<uint32_t> cte_indices;
	//! If we are generating a query plan on strict mode we will error if
	//! things don't go perfectly shiny
	bool strict;
	string errors;
};
} // namespace duckdb
