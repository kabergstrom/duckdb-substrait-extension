#include "to_substrait.hpp"

#include "duckdb/catalog/catalog_entry/duck_table_entry.hpp"
#include "duckdb/common/constants.hpp"
#include "duckdb/common/enums/expression_type.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/execution/index/art/art_key.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/table/table_scan.hpp"
#include "duckdb/function/lambda_functions.hpp"
#include "duckdb/parser/constraints/not_null_constraint.hpp"
#include "duckdb/planner/expression/list.hpp"
#include "duckdb/planner/operator/logical_unnest.hpp"
#include "duckdb/planner/operator/logical_any_join.hpp"
#include "duckdb/planner/operator/logical_recursive_cte.hpp"
#include "duckdb/planner/operator/logical_column_data_get.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "core_functions/aggregate/quantile_helpers.hpp"
#include "duckdb/planner/filter/conjunction_filter.hpp"
#include "duckdb/planner/filter/constant_filter.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/filter/in_filter.hpp"
#include "duckdb/planner/filter/dynamic_filter.hpp"
#include "duckdb/planner/filter/struct_filter.hpp"
#include "duckdb/planner/joinside.hpp"
#include "duckdb/planner/operator/list.hpp"
#include "duckdb/planner/operator/logical_set_operation.hpp"
#include "duckdb/planner/table_filter.hpp"
#include "duckdb/storage/statistics/base_statistics.hpp"
#include "google/protobuf/util/json_util.h"
#include "substrait/algebra.pb.h"
#include "substrait/plan.pb.h"

namespace duckdb {
const std::unordered_map<std::string, std::string> DuckDBToSubstrait::function_names_remap = {
    {"mod", "modulus"},
    {"stddev", "std_dev"},
    {"prefix", "starts_with"},
    {"suffix", "ends_with"},
    {"substr", "substring"},
    {"length", "char_length"},
    {"isnan", "is_nan"},
    {"isfinite", "is_finite"},
    {"isinf", "is_infinite"},
    {"sum_no_overflow", "sum"},
    {"count_star", "count"},
    {"~~", "like"},
    {"*", "multiply"},
    {"-", "subtract"},
    {"+", "add"},
    {"/", "divide"},
    {"first", "any_value"},
    {"!~~", "not_equal"},
    {"&", "bitwise_and"},
    {"|", "bitwise_or"},
    {"xor", "bitwise_xor"},
    {"strlen", "octet_length"}};

const case_insensitive_set_t DuckDBToSubstrait::valid_extract_subfields = {
    "year",    "month",       "day",          "decade", "century", "millenium",
    "quarter", "microsecond", "milliseconds", "second", "minute",  "hour"};

const SubstraitCustomFunctions DuckDBToSubstrait::custom_functions {};

std::string &DuckDBToSubstrait::RemapFunctionName(std::string &function_name) {
	auto it = function_names_remap.find(function_name);
	if (it != function_names_remap.end()) {
		function_name = it->second;
	}
	return function_name;
}

string DuckDBToSubstrait::SerializeToString() const {
	string serialized;
	if (!plan.SerializeToString(&serialized)) {
		throw InternalException("It was not possible to serialize the substrait plan");
	}
	return serialized;
}

string DuckDBToSubstrait::SerializeToJson() const {
	string serialized;
	auto success = google::protobuf::util::MessageToJsonString(plan, &serialized);
	if (!success.ok()) {
		throw SerializationException("It was not possible to serialize the substrait plan to JSON: " +
		                             success.ToString());
	}
	return serialized;
}

void DuckDBToSubstrait::AllocateFunctionArgument(substrait::Expression_ScalarFunction *scalar_fun,
                                                 substrait::Expression *value) {
	auto function_argument = new substrait::FunctionArgument();
	function_argument->set_allocated_value(value);
	scalar_fun->mutable_arguments()->AddAllocated(function_argument);
}

string GetRawValue(hugeint_t value) {
	std::string str;
	str.reserve(16);
	auto byte = reinterpret_cast<const char *>(&value.lower);
	for (idx_t i = 0; i < 8; i++) {
		str.push_back(byte[i]);
	}
	byte = reinterpret_cast<const char *>(&value.upper);
	for (idx_t i = 0; i < 8; i++) {
		str.push_back(byte[i]);
	}

	return str;
}

void DuckDBToSubstrait::TransformDecimal(const Value &dval, substrait::Expression &sexpr) {
	auto &sval = *sexpr.mutable_literal();
	auto *allocated_decimal = new substrait::Expression_Literal_Decimal();
	uint8_t scale, width;
	hugeint_t hugeint_value {};
	Value mock_value;
	// alright time for some dirty switcharoo
	switch (dval.type().InternalType()) {
	case PhysicalType::INT8: {
		auto internal_value = dval.GetValueUnsafe<int8_t>();
		mock_value = Value::TINYINT(internal_value);
		break;
	}

	case PhysicalType::INT16: {
		auto internal_value = dval.GetValueUnsafe<int16_t>();
		mock_value = Value::SMALLINT(internal_value);
		break;
	}
	case PhysicalType::INT32: {
		auto internal_value = dval.GetValueUnsafe<int32_t>();
		mock_value = Value::INTEGER(internal_value);
		break;
	}
	case PhysicalType::INT64: {
		auto internal_value = dval.GetValueUnsafe<int64_t>();
		mock_value = Value::BIGINT(internal_value);
		break;
	}
	case PhysicalType::INT128: {
		auto internal_value = dval.GetValueUnsafe<hugeint_t>();
		mock_value = Value::HUGEINT(internal_value);
		break;
	}
	default:
		throw InternalException("Not accepted internal type for decimal");
	}
	hugeint_value = mock_value.GetValue<hugeint_t>();
	auto raw_value = GetRawValue(hugeint_value);

	dval.type().GetDecimalProperties(width, scale);

	allocated_decimal->set_scale(scale);
	allocated_decimal->set_precision(width);
	auto *decimal_value = new string();
	*decimal_value = raw_value;
	allocated_decimal->set_allocated_value(decimal_value);
	sval.set_allocated_decimal(allocated_decimal);
}

void DuckDBToSubstrait::TransformInteger(const Value &dval, substrait::Expression &sexpr) {
	auto &sval = *sexpr.mutable_literal();
	sval.set_i32(dval.GetValue<int32_t>());
}

void DuckDBToSubstrait::TransformSmallInt(const Value &dval, substrait::Expression &sexpr) {
	auto &sval = *sexpr.mutable_literal();
	sval.set_i16(dval.GetValue<int16_t>());
}

void DuckDBToSubstrait::TransformDouble(const Value &dval, substrait::Expression &sexpr) {
	auto &sval = *sexpr.mutable_literal();
	sval.set_fp64(dval.GetValue<double>());
}

void DuckDBToSubstrait::TransformFloat(const Value &dval, substrait::Expression &sexpr) {
	auto &sval = *sexpr.mutable_literal();
	sval.set_fp32(dval.GetValue<float>());
}

void DuckDBToSubstrait::TransformBigInt(const Value &dval, substrait::Expression &sexpr) {
	auto &sval = *sexpr.mutable_literal();
	sval.set_i64(dval.GetValue<int64_t>());
}

void DuckDBToSubstrait::TransformDate(const Value &dval, substrait::Expression &sexpr) {
	auto &sval = *sexpr.mutable_literal();
	sval.set_date(dval.GetValue<date_t>().days);
}

void DuckDBToSubstrait::TransformTime(const Value &dval, substrait::Expression &sexpr) {
	auto &sval = *sexpr.mutable_literal();
	auto precision_time = sval.mutable_precision_time();
	precision_time->set_precision(6); // microseconds
	precision_time->set_value(dval.GetValue<dtime_t>().micros);
}

void DuckDBToSubstrait::TransformTimestamp(const Value &dval, substrait::Expression &sexpr) {
	// Emit as cast(<string> AS <timestamp type>) rather than a bare string literal, so the
	// value keeps its timestamp type. A bare string breaks downstream binding when the
	// constant is used as a typed argument (e.g. avg(TIMESTAMP) became avg(VARCHAR)).
	auto scast = sexpr.mutable_cast();
	scast->mutable_input()->mutable_literal()->set_string(dval.ToString());
	*scast->mutable_type() = DuckToSubstraitType(dval.type());
}

void DuckDBToSubstrait::TransformInterval(const Value &dval, substrait::Expression &sexpr) {
	// Substrait supports two types of INTERVAL (interval_year and interval_day)
	// whereas DuckDB INTERVAL combines both in one type. Therefore intervals
	// containing both months and days or seconds will lose some data
	// unfortunately. This implementation opts to set the largest interval value.
	auto &sval = *sexpr.mutable_literal();
	auto months = dval.GetValue<interval_t>().months;
	if (months != 0) {
		auto interval_year = make_uniq<substrait::Expression_Literal_IntervalYearToMonth>();
		interval_year->set_months(months);
		sval.set_allocated_interval_year_to_month(interval_year.release());
	} else {
		auto interval_day = make_uniq<substrait::Expression_Literal_IntervalDayToSecond>();
		interval_day->set_days(dval.GetValue<interval_t>().days);
		interval_day->set_subseconds(dval.GetValue<interval_t>().micros);
		interval_day->set_precision(6); // microseconds precision
		sval.set_allocated_interval_day_to_second(interval_day.release());
	}
}

void DuckDBToSubstrait::TransformVarchar(const Value &dval, substrait::Expression &sexpr) {
	auto &sval = *sexpr.mutable_literal();
	string duck_str = dval.GetValue<string>();
	sval.set_string(dval.GetValue<string>());
}

void DuckDBToSubstrait::TransformBoolean(const Value &dval, substrait::Expression &sexpr) {
	auto &sval = *sexpr.mutable_literal();
	sval.set_boolean(dval.GetValue<bool>());
}

void DuckDBToSubstrait::TransformHugeInt(const Value &dval, substrait::Expression &sexpr) {
	auto &sval = *sexpr.mutable_literal();
	auto *allocated_decimal = new substrait::Expression_Literal_Decimal();
	auto hugeint = dval.GetValueUnsafe<hugeint_t>();
	auto raw_value = GetRawValue(hugeint);
	allocated_decimal->set_scale(0);
	allocated_decimal->set_precision(38);

	auto *decimal_value = new string();
	*decimal_value = raw_value;
	allocated_decimal->set_allocated_value(decimal_value);
	sval.set_allocated_decimal(allocated_decimal);
}

void DuckDBToSubstrait::TransformEnum(const Value &dval, substrait::Expression &sexpr) {
	auto &sval = *sexpr.mutable_literal();
	sval.set_string(dval.ToString());
}

void DuckDBToSubstrait::TransformConstant(const Value &dval, substrait::Expression &sexpr) {
	if (dval.IsNull()) {
		// Preserve the NULL's type so a typed NULL (e.g. NULL::BIGINT used as a function
		// argument) does not round-trip to an untyped SQL NULL and break binding.
		*sexpr.mutable_literal()->mutable_null() = DuckToSubstraitType(dval.type());
		return;
	}
	auto &duckdb_type = dval.type();
	switch (duckdb_type.id()) {
	case LogicalTypeId::DECIMAL:
		TransformDecimal(dval, sexpr);
		break;
	case LogicalTypeId::TINYINT:
		sexpr.mutable_literal()->set_i8(dval.GetValue<int8_t>());
		break;
	// Substrait has no unsigned integer literals; upcast to the next wider signed type,
	// matching the unsigned handling in DuckToSubstraitType.
	case LogicalTypeId::UTINYINT:
		sexpr.mutable_literal()->set_i16(dval.GetValue<int16_t>());
		break;
	case LogicalTypeId::USMALLINT:
		sexpr.mutable_literal()->set_i32(dval.GetValue<int32_t>());
		break;
	case LogicalTypeId::UINTEGER:
		sexpr.mutable_literal()->set_i64(dval.GetValue<int64_t>());
		break;
	case LogicalTypeId::UBIGINT: {
		// uint64 does not fit a signed i64; emit as decimal(38,0), matching the
		// UBIGINT -> decimal mapping in DuckToSubstraitType. Build the hugeint by hand
		// because hugeint_t(int64_t) would sign-extend a large unsigned value.
		hugeint_t as_hugeint;
		as_hugeint.lower = dval.GetValue<uint64_t>();
		as_hugeint.upper = 0;
		TransformHugeInt(Value::HUGEINT(as_hugeint), sexpr);
		break;
	}
	case LogicalTypeId::INTEGER:
		TransformInteger(dval, sexpr);
		break;
	case LogicalTypeId::SMALLINT:
		TransformSmallInt(dval, sexpr);
		break;
	case LogicalTypeId::BIGINT:
		TransformBigInt(dval, sexpr);
		break;
	case LogicalTypeId::HUGEINT:
		TransformHugeInt(dval, sexpr);
		break;
	case LogicalTypeId::DATE:
		TransformDate(dval, sexpr);
		break;
	case LogicalTypeId::TIME:
		TransformTime(dval, sexpr);
		break;
	case LogicalTypeId::TIMESTAMP_SEC:
	case LogicalTypeId::TIMESTAMP_MS:
	case LogicalTypeId::TIMESTAMP_NS:
	case LogicalTypeId::TIMESTAMP:
		TransformTimestamp(dval, sexpr);
		break;
	case LogicalTypeId::INTERVAL:
		TransformInterval(dval, sexpr);
		break;
	case LogicalTypeId::TIMESTAMP_TZ:
		// Same typed-cast treatment as plain TIMESTAMP so the value keeps its type.
		TransformTimestamp(dval, sexpr);
		break;
	case LogicalTypeId::TIME_TZ:
		// No dedicated substrait literal; emit the canonical string form.
		sexpr.mutable_literal()->set_string(dval.ToString());
		break;
	case LogicalTypeId::UUID: {
		// No substrait uuid literal; emit cast(<string> AS UUID) (the UUID type itself
		// round-trips) so the value keeps its type.
		auto scast = sexpr.mutable_cast();
		scast->mutable_input()->mutable_literal()->set_string(dval.ToString());
		*scast->mutable_type() = DuckToSubstraitType(dval.type());
		break;
	}
	case LogicalTypeId::VARCHAR:
	case LogicalTypeId::BLOB:
		TransformVarchar(dval, sexpr);
		break;
	case LogicalTypeId::BOOLEAN:
		TransformBoolean(dval, sexpr);
		break;
	case LogicalTypeId::DOUBLE:
		TransformDouble(dval, sexpr);
		break;
	case LogicalTypeId::FLOAT:
		TransformFloat(dval, sexpr);
		break;
	case LogicalTypeId::ENUM:
		TransformEnum(dval, sexpr);
		break;
	case LogicalTypeId::LIST: {
		// Emit a constant list as a nested list expression (list_value); the consumer
		// already reconstructs these. Recurse so element types reuse the same path.
		auto list_expr = sexpr.mutable_nested()->mutable_list();
		for (auto &child : ListValue::GetChildren(dval)) {
			TransformConstant(child, *list_expr->add_values());
		}
		break;
	}
	case LogicalTypeId::ARRAY: {
		auto list_expr = sexpr.mutable_nested()->mutable_list();
		for (auto &child : ArrayValue::GetChildren(dval)) {
			TransformConstant(child, *list_expr->add_values());
		}
		break;
	}
	case LogicalTypeId::STRUCT: {
		if (!StructType::IsUnnamed(duckdb_type)) {
			// A named struct value emitted as a bare nested struct would lose its field names
			// (substrait nested structs are positional), so a nested struct_extract by name or
			// a named-struct function (struct_concat, remap_struct, ...) would fail on the
			// round-tripped value. Wrap it in a cast to the named struct type (which preserves
			// names via the extension-type registry); the consumer positionally casts the
			// unnamed struct value back to the named type.
			auto scast = sexpr.mutable_cast();
			auto struct_expr = scast->mutable_input()->mutable_nested()->mutable_struct_();
			for (auto &child : StructValue::GetChildren(dval)) {
				TransformConstant(child, *struct_expr->add_fields());
			}
			*scast->mutable_type() = DuckToSubstraitType(duckdb_type);
			return;
		}
		auto struct_expr = sexpr.mutable_nested()->mutable_struct_();
		for (auto &child : StructValue::GetChildren(dval)) {
			TransformConstant(child, *struct_expr->add_fields());
		}
		break;
	}
	case LogicalTypeId::MAP: {
		// Match the convention used for map(keys, values) function calls: a single
		// key/value pair whose key is the list of all keys and whose value is the list of
		// all values. The consumer reconstructs map(keylist, valuelist) from that.
		auto pair = sexpr.mutable_nested()->mutable_map()->add_key_values();
		auto key_list = pair->mutable_key()->mutable_nested()->mutable_list();
		auto val_list = pair->mutable_value()->mutable_nested()->mutable_list();
		for (auto &entry : ListValue::GetChildren(dval)) {
			auto &kv = StructValue::GetChildren(entry);
			TransformConstant(kv[0], *key_list->add_values());
			TransformConstant(kv[1], *val_list->add_values());
		}
		break;
	}
	default: {
		// No dedicated substrait literal for this type: emit cast(<string> AS <type>),
		// where the type round-trips as an extension (user-defined) type. The consumer
		// casts the string back to the reconstructed DuckDB type.
		auto scast = sexpr.mutable_cast();
		scast->mutable_input()->mutable_literal()->set_string(dval.ToString());
		*scast->mutable_type() = DuckToSubstraitType(duckdb_type);
		break;
	}
	}
}

void DuckDBToSubstrait::TransformBoundRefExpression(Expression &dexpr, substrait::Expression &sexpr,
                                                    uint64_t col_offset) {
	auto &dref = dexpr.Cast<BoundReferenceExpression>();
	if (in_lambda_body && dref.index < lambda_param_count) {
		// Inside a lambda body, a bound reference whose index is below the parameter count is a
		// lambda parameter; emit it as a marker carrying its parameter index so multi-parameter
		// lambdas (e.g. list_reduce (x, y) -> ...) round-trip.
		auto param_fun = sexpr.mutable_scalar_function();
		param_fun->add_arguments()->mutable_value()->mutable_literal()->set_i32(static_cast<int32_t>(dref.index));
		vector<::substrait::Type> no_args;
		param_fun->set_function_reference(RegisterFunction("__substrait_lambda_param__", no_args));
		*param_fun->mutable_output_type() = DuckToSubstraitType(dref.return_type);
		return;
	}
	if (in_lambda_body && dref.index >= lambda_param_count) {
		// A reference at or above the parameter count is a captured outer column; emit the
		// corresponding outer reference (with the lambda context disabled so it is a plain field
		// reference into the enclosing relation, which the lambda re-captures by position).
		auto capture_idx = dref.index - lambda_param_count;
		auto saved_in_lambda = in_lambda_body;
		in_lambda_body = false;
		TransformExpr(*lambda_captures[capture_idx], sexpr, lambda_capture_offset);
		in_lambda_body = saved_in_lambda;
		return;
	}
	CreateFieldRef(&sexpr, dref.index + col_offset);
}

void DuckDBToSubstrait::TransformCastExpression(Expression &dexpr, substrait::Expression &sexpr, uint64_t col_offset) {
	auto &dcast = dexpr.Cast<BoundCastExpression>();
	auto scast = sexpr.mutable_cast();
	TransformExpr(*dcast.child, *scast->mutable_input(), col_offset);
	*scast->mutable_type() = DuckToSubstraitType(dcast.return_type);
	// Preserve TRY_CAST (failures -> NULL) vs a strict throwing cast.
	scast->set_failure_behavior(
	    dcast.try_cast ? substrait::Expression_Cast_FailureBehavior_FAILURE_BEHAVIOR_RETURN_NULL
	                   : substrait::Expression_Cast_FailureBehavior_FAILURE_BEHAVIOR_THROW_EXCEPTION);
}

bool DuckDBToSubstrait::IsExtractFunction(const string &function_name) {
	return valid_extract_subfields.count(function_name);
}

void DuckDBToSubstrait::TransformFunctionExpression(Expression &dexpr, substrait::Expression &sexpr,
                                                    uint64_t col_offset) {
	auto &dfun = dexpr.Cast<BoundFunctionExpression>();

	auto function_name = dfun.function.name;

	if (function_name == "row" || function_name == "struct_pack") {
		// Emit as a nested (positional) struct. For a named struct the field names would be
		// lost, so wrap the nested struct in a cast to the named struct type (preserved via the
		// extension-type registry); the consumer positionally casts the unnamed struct back to
		// the named type. At the top level the field names are also carried via the depth-first
		// output names, but the cast makes names survive when the struct is nested inside
		// another expression (struct_concat, unnest, comparisons, ...).
		bool named = !StructType::IsUnnamed(dfun.return_type);
		auto nested_target = named ? sexpr.mutable_cast()->mutable_input() : &sexpr;
		auto struct_expression = nested_target->mutable_nested()->mutable_struct_();
		for (auto &child : dfun.children) {
			auto child_expression = struct_expression->add_fields();
			TransformExpr(*child, *child_expression, col_offset);
		}
		if (named) {
			*sexpr.mutable_cast()->mutable_type() = DuckToSubstraitType(dfun.return_type);
		}
		return;
	}
	if (function_name == "list_value" || function_name == "list_pack") {
		auto nested_expression = sexpr.mutable_nested();
		auto list_expression = nested_expression->mutable_list();
		for (auto &child : dfun.children) {
			auto child_value = list_expression->add_values();
			TransformExpr(*child, *child_value);
		}
		return;
	}
	if (function_name == "map") {
		auto nested_expression = sexpr.mutable_nested();
		auto map_expression = nested_expression->mutable_map();
		D_ASSERT(dfun.children.size() == 2);
		auto child_value = map_expression->add_key_values();
		auto key = child_value->mutable_key();
		auto value = child_value->mutable_value();
		TransformExpr(*dfun.children[0], *key);
		TransformExpr(*dfun.children[1], *value);
		return;
	}
	if (function_name == "struct_insert" || function_name == "struct_update") {
		// These take named arguments (a := b): the new/updated field name lives in each value
		// argument's alias, which substrait scalar-function arguments cannot carry. Emit, for
		// every value argument after the struct, a preceding enum argument holding its field
		// name; the consumer re-attaches the name as the argument's alias so the binder can
		// rebuild the named call.
		auto sfun = sexpr.mutable_scalar_function();
		vector<substrait::Type> args_types;
		auto struct_arg = sfun->add_arguments();
		TransformExpr(*dfun.children[0], *struct_arg->mutable_value(), col_offset);
		args_types.emplace_back(DuckToSubstraitType(dfun.children[0]->return_type));
		for (idx_t i = 1; i < dfun.children.size(); i++) {
			auto &child = dfun.children[i];
			auto name_arg = sfun->add_arguments();
			*name_arg->mutable_enum_() = child->GetAlias();
			auto val_arg = sfun->add_arguments();
			TransformExpr(*child, *val_arg->mutable_value(), col_offset);
			args_types.emplace_back(DuckToSubstraitType(child->return_type));
		}
		sfun->set_function_reference(RegisterFunction(function_name, args_types));
		*sfun->mutable_output_type() = DuckToSubstraitType(dfun.return_type);
		return;
	}
	if ((function_name == "array_slice" || function_name == "list_slice") && dfun.children.size() == 4 &&
	    dfun.children[1]->return_type.id() == LogicalTypeId::LIST) {
		// DuckDB lowers list_reverse(list) to an internal array_slice overload whose begin/end
		// bounds are LIST-typed (empty-list) sentinels. That overload is not callable from SQL
		// (the parser only accepts BIGINT slice bounds), so it cannot be reconstructed as-is.
		// Emit the equivalent SQL-callable form array_slice(list, NULL::BIGINT, NULL::BIGINT,
		// step): a NULL begin/end bound means "from start"/"to end", giving a full reverse.
		auto sfun = sexpr.mutable_scalar_function();
		auto list_arg = sfun->add_arguments();
		TransformExpr(*dfun.children[0], *list_arg->mutable_value(), col_offset);
		vector<::substrait::Type> args_types {DuckToSubstraitType(dfun.children[0]->return_type)};
		sfun->set_function_reference(RegisterFunction("list_reverse", args_types));
		*sfun->mutable_output_type() = DuckToSubstraitType(dfun.return_type);
		return;
	}
	// Single-parameter list lambdas (list_transform/list_filter and aliases): the lambda is
	// not a child but lives in the bind data. Emit list_fn(list, __substrait_lambda__(body)),
	// with the lambda parameter encoded as a marker inside the body. Only simple lambdas are
	// supported (single parameter, no index parameter, no captured outer columns); anything
	// else is rejected so the caller treats it as a clean cache boundary.
	bool is_single_param_lambda = function_name == "list_transform" || function_name == "list_filter" ||
	                              function_name == "array_transform" || function_name == "array_filter" ||
	                              function_name == "list_apply";
	bool is_multi_param_lambda = function_name == "list_reduce" || function_name == "array_reduce";
	if ((is_single_param_lambda || is_multi_param_lambda) && dfun.bind_info) {
		auto &bind = dfun.bind_info->Cast<ListLambdaBindData>();
		// Parameter count = the function's base parameters (1 for transform/filter, 2 for reduce)
		// plus the optional index parameter. Captured outer columns appear as extra children, and
		// an explicit initial value sets has_initial; neither is representable here (a capture
		// binds by name, which the positional round-trip can't reconstruct), so those are rejected
		// as a clean boundary. Multi-parameter and index lambdas with no captures DO round-trip.
		idx_t base_params = is_multi_param_lambda ? 2 : 1;
		idx_t num_params = base_params + (bind.has_index ? 1 : 0);
		if (!bind.lambda_expr || bind.has_initial) {
			throw NotImplementedException("Lambdas with an explicit initial value are not supported by "
			                              "to_substrait (function '" +
			                              function_name + "')");
		}
		auto sfun = sexpr.mutable_scalar_function();
		vector<::substrait::Type> args_types;
		auto list_arg = sfun->add_arguments();
		TransformExpr(*dfun.children[0], *list_arg->mutable_value(), col_offset);
		args_types.emplace_back(DuckToSubstraitType(dfun.children[0]->return_type));

		// Children beyond the list argument are captured outer columns; the lambda body refers to
		// them by bound-reference index >= num_params (see TransformBoundRefExpression).
		auto lambda_arg = sfun->add_arguments();
		auto lambda_marker = lambda_arg->mutable_value()->mutable_scalar_function();
		auto saved_in_lambda = in_lambda_body;
		auto saved_param_count = lambda_param_count;
		auto saved_captures = lambda_captures;
		auto saved_capture_offset = lambda_capture_offset;
		in_lambda_body = true;
		lambda_param_count = num_params;
		lambda_captures.clear();
		for (idx_t i = 1; i < dfun.children.size(); i++) {
			lambda_captures.push_back(dfun.children[i].get());
		}
		lambda_capture_offset = col_offset;
		TransformExpr(*bind.lambda_expr, *lambda_marker->add_arguments()->mutable_value());
		in_lambda_body = saved_in_lambda;
		lambda_param_count = saved_param_count;
		lambda_captures = saved_captures;
		lambda_capture_offset = saved_capture_offset;
		// Carry the parameter count so the consumer rebuilds an N-parameter lambda.
		lambda_marker->add_arguments()->mutable_value()->mutable_literal()->set_i32(static_cast<int32_t>(num_params));
		vector<::substrait::Type> marker_types {DuckToSubstraitType(bind.lambda_expr->return_type)};
		lambda_marker->set_function_reference(RegisterFunction("__substrait_lambda__", marker_types));
		*lambda_marker->mutable_output_type() = DuckToSubstraitType(bind.lambda_expr->return_type);
		args_types.emplace_back(DuckToSubstraitType(bind.lambda_expr->return_type));

		sfun->set_function_reference(RegisterFunction(RemapFunctionName(function_name), args_types));
		*sfun->mutable_output_type() = DuckToSubstraitType(dfun.return_type);
		return;
	}
	auto sfun = sexpr.mutable_scalar_function();
	if (IsExtractFunction(function_name)) {
		// Change the name to 'extract', and add an Enum argument containing the subfield
		auto subfield = function_name;
		function_name = "extract";
		auto enum_arg = sfun->add_arguments();
		*enum_arg->mutable_enum_() = subfield;
	}
	vector<substrait::Type> args_types;
	for (auto &darg : dfun.children) {
		auto sarg = sfun->add_arguments();
		TransformExpr(*darg, *sarg->mutable_value(), col_offset);
		args_types.emplace_back(DuckToSubstraitType(darg->return_type));
	}
	sfun->set_function_reference(RegisterFunction(RemapFunctionName(function_name), args_types));

	auto output_type = sfun->mutable_output_type();
	*output_type = DuckToSubstraitType(dfun.return_type);
}

void DuckDBToSubstrait::TransformConstantExpression(Expression &dexpr, substrait::Expression &sexpr) {
	auto &dconst = dexpr.Cast<BoundConstantExpression>();
	TransformConstant(dconst.value, sexpr);
}

void DuckDBToSubstrait::TransformComparisonExpression(Expression &dexpr, substrait::Expression &sexpr) {
	auto &dcomp = dexpr.Cast<BoundComparisonExpression>();

	if (dexpr.type == ExpressionType::COMPARE_DISTINCT_FROM) {
		// Substrait has no IS DISTINCT FROM; emit not(is_not_distinct_from(a, b)).
		auto not_fun = sexpr.mutable_scalar_function();
		auto inner_fun = not_fun->add_arguments()->mutable_value()->mutable_scalar_function();
		vector<::substrait::Type> cmp_arg_types;
		cmp_arg_types.emplace_back(DuckToSubstraitType(dcomp.left->return_type));
		cmp_arg_types.emplace_back(DuckToSubstraitType(dcomp.right->return_type));
		inner_fun->set_function_reference(RegisterFunction("is_not_distinct_from", cmp_arg_types));
		TransformExpr(*dcomp.left, *inner_fun->add_arguments()->mutable_value(), 0);
		TransformExpr(*dcomp.right, *inner_fun->add_arguments()->mutable_value(), 0);
		*inner_fun->mutable_output_type() = DuckToSubstraitType(dcomp.return_type);
		vector<::substrait::Type> not_arg_types;
		not_arg_types.emplace_back(DuckToSubstraitType(LogicalType::BOOLEAN));
		not_fun->set_function_reference(RegisterFunction("not", not_arg_types));
		*not_fun->mutable_output_type() = DuckToSubstraitType(dcomp.return_type);
		return;
	}

	string fname;
	switch (dexpr.type) {
	case ExpressionType::COMPARE_EQUAL:
		fname = "equal";
		break;
	case ExpressionType::COMPARE_LESSTHAN:
		fname = "lt";
		break;
	case ExpressionType::COMPARE_LESSTHANOREQUALTO:
		fname = "lte";
		break;
	case ExpressionType::COMPARE_GREATERTHAN:
		fname = "gt";
		break;
	case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
		fname = "gte";
		break;
	case ExpressionType::COMPARE_NOTEQUAL:
		fname = "not_equal";
		break;
	case ExpressionType::COMPARE_NOT_DISTINCT_FROM:
		fname = "is_not_distinct_from";
		break;
	default:
		throw InternalException(ExpressionTypeToString(dexpr.type));
	}

	auto scalar_fun = sexpr.mutable_scalar_function();
	vector<::substrait::Type> args_types;
	args_types.emplace_back(DuckToSubstraitType(dcomp.left->return_type));
	args_types.emplace_back(DuckToSubstraitType(dcomp.right->return_type));
	scalar_fun->set_function_reference(RegisterFunction(fname, args_types));
	auto sarg = scalar_fun->add_arguments();
	TransformExpr(*dcomp.left, *sarg->mutable_value(), 0);
	sarg = scalar_fun->add_arguments();
	TransformExpr(*dcomp.right, *sarg->mutable_value(), 0);
	*scalar_fun->mutable_output_type() = DuckToSubstraitType(dcomp.return_type);
}

void DuckDBToSubstrait::TransformBetweenExpression(Expression &dexpr, substrait::Expression &sexpr) {
	auto &dcomp = dexpr.Cast<BoundBetweenExpression>();

	if (dexpr.type != ExpressionType::COMPARE_BETWEEN) {
		throw InternalException("Not a between comparison expression");
	}

	if (!dcomp.lower_inclusive || !dcomp.upper_inclusive) {
		// A plain substrait between() is inclusive on both ends. When a bound is
		// exclusive (e.g. 'x >= a AND x < b'), emit and(cmp(x, a), cmp(x, b)) with the
		// appropriate strict/non-strict comparisons instead.
		auto and_fun = sexpr.mutable_scalar_function();
		const char *lower_fn = dcomp.lower_inclusive ? "gte" : "gt";
		const char *upper_fn = dcomp.upper_inclusive ? "lte" : "lt";
		auto emit_cmp = [&](const char *fn, Expression &left, Expression &right, substrait::Expression &out) {
			auto cmp = out.mutable_scalar_function();
			vector<::substrait::Type> cmp_types;
			TransformExpr(left, *cmp->add_arguments()->mutable_value(), 0);
			cmp_types.emplace_back(DuckToSubstraitType(left.return_type));
			TransformExpr(right, *cmp->add_arguments()->mutable_value(), 0);
			cmp_types.emplace_back(DuckToSubstraitType(right.return_type));
			cmp->set_function_reference(RegisterFunction(fn, cmp_types));
			*cmp->mutable_output_type() = DuckToSubstraitType(LogicalType::BOOLEAN);
		};
		emit_cmp(lower_fn, *dcomp.input, *dcomp.lower, *and_fun->add_arguments()->mutable_value());
		emit_cmp(upper_fn, *dcomp.input, *dcomp.upper, *and_fun->add_arguments()->mutable_value());
		vector<::substrait::Type> and_types;
		and_types.emplace_back(DuckToSubstraitType(LogicalType::BOOLEAN));
		and_types.emplace_back(DuckToSubstraitType(LogicalType::BOOLEAN));
		and_fun->set_function_reference(RegisterFunction("and", and_types));
		*and_fun->mutable_output_type() = DuckToSubstraitType(dcomp.return_type);
		return;
	}

	auto scalar_fun = sexpr.mutable_scalar_function();
	vector<::substrait::Type> args_types;
	args_types.emplace_back(DuckToSubstraitType(dcomp.input->return_type));
	args_types.emplace_back(DuckToSubstraitType(dcomp.lower->return_type));
	args_types.emplace_back(DuckToSubstraitType(dcomp.upper->return_type));
	scalar_fun->set_function_reference(RegisterFunction("between", args_types));

	auto sarg = scalar_fun->add_arguments();
	TransformExpr(*dcomp.input, *sarg->mutable_value(), 0);
	sarg = scalar_fun->add_arguments();
	TransformExpr(*dcomp.lower, *sarg->mutable_value(), 0);
	sarg = scalar_fun->add_arguments();
	TransformExpr(*dcomp.upper, *sarg->mutable_value(), 0);
	*scalar_fun->mutable_output_type() = DuckToSubstraitType(dcomp.return_type);
}

void DuckDBToSubstrait::TransformConjunctionExpression(Expression &dexpr, substrait::Expression &sexpr,
                                                       uint64_t col_offset) {
	auto &dconj = dexpr.Cast<BoundConjunctionExpression>();
	string fname;
	switch (dexpr.type) {
	case ExpressionType::CONJUNCTION_AND:
		fname = "and";
		break;
	case ExpressionType::CONJUNCTION_OR:
		fname = "or";
		break;
	default:
		throw InternalException(ExpressionTypeToString(dexpr.type));
	}

	auto scalar_fun = sexpr.mutable_scalar_function();
	vector<::substrait::Type> args_types;
	for (auto &child : dconj.children) {
		auto s_arg = scalar_fun->add_arguments();
		TransformExpr(*child, *s_arg->mutable_value(), col_offset);
		args_types.emplace_back(DuckToSubstraitType(child->return_type));
	}
	scalar_fun->set_function_reference(RegisterFunction(fname, args_types));

	*scalar_fun->mutable_output_type() = DuckToSubstraitType(dconj.return_type);
}

void DuckDBToSubstrait::TransformNotNullExpression(Expression &dexpr, substrait::Expression &sexpr,
                                                   uint64_t col_offset) {
	auto &dop = dexpr.Cast<BoundOperatorExpression>();
	auto scalar_fun = sexpr.mutable_scalar_function();
	vector<::substrait::Type> args_types;
	args_types.emplace_back(DuckToSubstraitType(dop.children[0]->return_type));
	scalar_fun->set_function_reference(RegisterFunction("is_not_null", args_types));
	auto s_arg = scalar_fun->add_arguments();
	TransformExpr(*dop.children[0], *s_arg->mutable_value(), col_offset);
	*scalar_fun->mutable_output_type() = DuckToSubstraitType(dop.return_type);
}

void DuckDBToSubstrait::TransformCaseExpression(Expression &dexpr, substrait::Expression &sexpr) {
	auto &dcase = dexpr.Cast<BoundCaseExpression>();
	auto scase = sexpr.mutable_if_then();
	for (auto &dcheck : dcase.case_checks) {
		auto sif = scase->mutable_ifs()->Add();
		TransformExpr(*dcheck.when_expr, *sif->mutable_if_());
		auto then_expr = new substrait::Expression();
		TransformExpr(*dcheck.then_expr, *then_expr);
		// Push a Cast
		auto then = sif->mutable_then();
		auto scast = new substrait::Expression_Cast();
		*scast->mutable_type() = DuckToSubstraitType(dcase.return_type);
		scast->set_allocated_input(then_expr);
		then->set_allocated_cast(scast);
	}
	auto else_expr = new substrait::Expression();
	TransformExpr(*dcase.else_expr, *else_expr);
	// Push a Cast
	auto mutable_else = scase->mutable_else_();
	auto scast = new substrait::Expression_Cast();
	*scast->mutable_type() = DuckToSubstraitType(dcase.return_type);
	scast->set_allocated_input(else_expr);
	mutable_else->set_allocated_cast(scast);
}

void DuckDBToSubstrait::TransformInExpression(Expression &dexpr, substrait::Expression &sexpr) {
	auto &duck_in_op = dexpr.Cast<BoundOperatorExpression>();
	auto subs_in_op = sexpr.mutable_singular_or_list();

	// Get the expression
	TransformExpr(*duck_in_op.children[0], *subs_in_op->mutable_value());

	// Get the values
	for (idx_t i = 1; i < duck_in_op.children.size(); i++) {
		subs_in_op->add_options();
		TransformExpr(*duck_in_op.children[i], *subs_in_op->mutable_options(static_cast<int32_t>(i) - 1));
	}
}

void DuckDBToSubstrait::TransformIsNullExpression(Expression &dexpr, substrait::Expression &sexpr,
                                                  uint64_t col_offset) {
	auto &dop = dexpr.Cast<BoundOperatorExpression>();
	auto scalar_fun = sexpr.mutable_scalar_function();
	vector<substrait::Type> args_types;
	args_types.emplace_back(DuckToSubstraitType(dop.children[0]->return_type));
	scalar_fun->set_function_reference(RegisterFunction("is_null", args_types));
	auto s_arg = scalar_fun->add_arguments();
	TransformExpr(*dop.children[0], *s_arg->mutable_value(), col_offset);
	*scalar_fun->mutable_output_type() = DuckToSubstraitType(dop.return_type);
}

void DuckDBToSubstrait::TransformNotExpression(Expression &dexpr, substrait::Expression &sexpr, uint64_t col_offset) {
	auto &dop = dexpr.Cast<BoundOperatorExpression>();
	auto scalar_fun = sexpr.mutable_scalar_function();
	vector<::substrait::Type> args_types;
	args_types.emplace_back(DuckToSubstraitType(dop.children[0]->return_type));
	scalar_fun->set_function_reference(RegisterFunction("not", args_types));
	auto s_arg = scalar_fun->add_arguments();
	TransformExpr(*dop.children[0], *s_arg->mutable_value(), col_offset);
	*scalar_fun->mutable_output_type() = DuckToSubstraitType(dop.return_type);
}

void DuckDBToSubstrait::TransformCoalesceExpression(Expression &dexpr, substrait::Expression &sexpr,
                                                     uint64_t col_offset) {
	auto &dop = dexpr.Cast<BoundOperatorExpression>();
	auto scalar_fun = sexpr.mutable_scalar_function();
	vector<::substrait::Type> args_types;
	
	// COALESCE is variadic - add all children as arguments
	for (auto &child : dop.children) {
		auto s_arg = scalar_fun->add_arguments();
		TransformExpr(*child, *s_arg->mutable_value(), col_offset);
		args_types.emplace_back(DuckToSubstraitType(child->return_type));
	}
	
	scalar_fun->set_function_reference(RegisterFunction("coalesce", args_types));
	*scalar_fun->mutable_output_type() = DuckToSubstraitType(dop.return_type);
}

void DuckDBToSubstrait::TransformExpr(Expression &dexpr, substrait::Expression &sexpr, uint64_t col_offset) {
	switch (dexpr.type) {
	case ExpressionType::BOUND_REF:
		TransformBoundRefExpression(dexpr, sexpr, col_offset);
		break;
	case ExpressionType::OPERATOR_CAST:
		TransformCastExpression(dexpr, sexpr, col_offset);
		break;
	case ExpressionType::BOUND_FUNCTION:
		TransformFunctionExpression(dexpr, sexpr, col_offset);
		break;
	case ExpressionType::VALUE_CONSTANT:
		TransformConstantExpression(dexpr, sexpr);
		break;
	case ExpressionType::COMPARE_EQUAL:
	case ExpressionType::COMPARE_LESSTHAN:
	case ExpressionType::COMPARE_LESSTHANOREQUALTO:
	case ExpressionType::COMPARE_GREATERTHAN:
	case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
	case ExpressionType::COMPARE_NOTEQUAL:
	case ExpressionType::COMPARE_NOT_DISTINCT_FROM:
	case ExpressionType::COMPARE_DISTINCT_FROM:
		TransformComparisonExpression(dexpr, sexpr);
		break;
	case ExpressionType::COMPARE_BETWEEN:
		TransformBetweenExpression(dexpr, sexpr);
		break;
	case ExpressionType::CONJUNCTION_AND:
	case ExpressionType::CONJUNCTION_OR:
		TransformConjunctionExpression(dexpr, sexpr, col_offset);
		break;
	case ExpressionType::OPERATOR_IS_NOT_NULL:
		TransformNotNullExpression(dexpr, sexpr, col_offset);
		break;
	case ExpressionType::CASE_EXPR:
		TransformCaseExpression(dexpr, sexpr);
		break;
	case ExpressionType::COMPARE_IN:
		TransformInExpression(dexpr, sexpr);
		break;
	case ExpressionType::COMPARE_NOT_IN: {
		// Substrait has no native NOT IN; emit not(value IN list), which is logically
		// equivalent (including three-valued NULL semantics).
		auto scalar_fun = sexpr.mutable_scalar_function();
		TransformInExpression(dexpr, *scalar_fun->add_arguments()->mutable_value());
		vector<::substrait::Type> not_arg_types;
		not_arg_types.emplace_back(DuckToSubstraitType(LogicalType::BOOLEAN));
		scalar_fun->set_function_reference(RegisterFunction("not", not_arg_types));
		*scalar_fun->mutable_output_type() = DuckToSubstraitType(dexpr.return_type);
		break;
	}
	case ExpressionType::OPERATOR_IS_NULL:
		TransformIsNullExpression(dexpr, sexpr, col_offset);
		break;
	case ExpressionType::OPERATOR_NOT:
		TransformNotExpression(dexpr, sexpr, col_offset);
		break;
	case ExpressionType::OPERATOR_COALESCE:
		TransformCoalesceExpression(dexpr, sexpr, col_offset);
		break;
	default:
		throw NotImplementedException(ExpressionTypeToString(dexpr.type));
	}
}

uint32_t DuckDBToSubstrait::RegisterType(const string &type_name) {
	auto it = types_map.find(type_name);
	if (it != types_map.end()) {
		return it->second;
	}
	auto type_id = last_type_id++;
	auto ext_type = plan.add_extensions()->mutable_extension_type();
	ext_type->set_type_anchor(type_id);
	ext_type->set_name(type_name);
	types_map[type_name] = type_id;
	return type_id;
}

uint64_t DuckDBToSubstrait::RegisterFunction(const string &name, vector<::substrait::Type> &args_types) {
	if (name.empty()) {
		throw InternalException("Missing function name");
	}
	auto function = custom_functions.Get(name, args_types);
	auto substrait_extensions = plan.mutable_extension_urns();
	if (!function.IsNative()) {
		auto extensionURN = function.GetExtensionURN();
		auto it = extension_urn_map.find(extensionURN);
		if (it == extension_urn_map.end()) {
			// We have to add this extension
			extension_urn_map[extensionURN] = last_urn_id;
			auto urn = new substrait::extensions::SimpleExtensionURN();
			urn->set_urn(extensionURN);
			urn->set_extension_urn_anchor(last_urn_id);
			substrait_extensions->AddAllocated(urn);
			last_urn_id++;
		}
	}
	if (functions_map.find(function.function.GetName()) == functions_map.end()) {
		auto function_id = last_function_id++;
		auto sfun = plan.add_extensions()->mutable_extension_function();
		sfun->set_function_anchor(function_id);
		sfun->set_name(function.function.GetName());
		if (!function.IsNative()) {
			// We only define URN if not native
			sfun->set_extension_urn_reference(extension_urn_map[function.GetExtensionURN()]);
		} else {
			// Function was not found in the yaml files
			sfun->set_extension_urn_reference(0);
			if (strict) {
				// Produce warning message
				std::ostringstream error;
				// Casting Error Message
				error << "Could not find function \"" << function.function.GetName() << "\" with argument types: (";
				auto types = SubstraitCustomFunctions::GetTypes(args_types);
				for (idx_t i = 0; i < types.size(); i++) {
					error << "\'" << types[i] << "\'";
					if (i != types.size() - 1) {
						error << ", ";
					}
				}
				error << ")" << std::endl;
				errors += error.str();
			}
		}
		functions_map[function.function.GetName()] = function_id;
	}
	return functions_map[function.function.GetName()];
}

void DuckDBToSubstrait::CreateFieldRef(substrait::Expression *expr, uint64_t col_idx) {
	auto selection = new substrait::Expression_FieldReference();
	selection->mutable_direct_reference()->mutable_struct_field()->set_field(static_cast<int32_t>(col_idx));
	auto root_reference = new substrait::Expression_FieldReference_RootReference();
	selection->set_allocated_root_reference(root_reference);
	D_ASSERT(selection->root_type_case() == substrait::Expression_FieldReference::RootTypeCase::kRootReference);
	expr->set_allocated_selection(selection);
	D_ASSERT(expr->has_selection());
}

vector<string> DuckDBToSubstrait::DepthFirstNames(const LogicalType &type) {
	vector<string> names;
	DepthFirstNamesRecurse(names, type);
	return names;
}

void DuckDBToSubstrait::DepthFirstNamesRecurse(vector<string> &names, const LogicalType &type) {
	if (type.id() == LogicalTypeId::STRUCT) {
		// Recurse this
		idx_t struct_size = StructType::GetChildCount(type);
		for (idx_t i = 0; i < struct_size; i++) {
			names.emplace_back(StructType::GetChildName(type, i));
			DepthFirstNamesRecurse(names, StructType::GetChildType(type, i));
		}
	}
}

substrait::Expression *DuckDBToSubstrait::TransformIsNotNullFilter(uint64_t col_idx, const LogicalType &column_type,
                                                                   const TableFilter &dfilter,
                                                                   const LogicalType &return_type) {
	auto s_expr = new substrait::Expression();
	auto scalar_fun = s_expr->mutable_scalar_function();
	vector<substrait::Type> args_types;

	args_types.emplace_back(DuckToSubstraitType(column_type));

	scalar_fun->set_function_reference(RegisterFunction("is_not_null", args_types));
	auto s_arg = scalar_fun->add_arguments();
	CreateFieldRef(s_arg->mutable_value(), col_idx);
	*scalar_fun->mutable_output_type() = DuckToSubstraitType(return_type);
	return s_expr;
}

substrait::Expression *DuckDBToSubstrait::TransformIsNullFilter(uint64_t col_idx, const LogicalType &column_type,
                                                                const TableFilter &dfilter,
                                                                const LogicalType &return_type) {
	auto s_expr = new substrait::Expression();
	auto scalar_fun = s_expr->mutable_scalar_function();
	vector<substrait::Type> args_types;

	args_types.emplace_back(DuckToSubstraitType(column_type));

	scalar_fun->set_function_reference(RegisterFunction("is_null", args_types));
	auto s_arg = scalar_fun->add_arguments();
	CreateFieldRef(s_arg->mutable_value(), col_idx);
	*scalar_fun->mutable_output_type() = DuckToSubstraitType(return_type);
	return s_expr;
}

substrait::Expression *DuckDBToSubstrait::TransformStructExtractFilter(uint64_t col_idx, const LogicalType &column_type, const TableFilter &dfilter, const LogicalType &return_type) {
	auto &struct_filter = dfilter.Cast<StructFilter>();

	// Create a field reference to the child_idx within the struct
	auto s_field_ref = new substrait::Expression();
	auto selection = new substrait::Expression_FieldReference();
	selection->mutable_direct_reference()->mutable_struct_field()->set_field(static_cast<int32_t>(struct_filter.child_idx));
	auto root_reference = new substrait::Expression_FieldReference_RootReference();
	selection->set_allocated_root_reference(root_reference);
	s_field_ref->set_allocated_selection(selection);

	// Now, apply the child filter to this new field reference
	// The col_idx for the recursive call should be 0 because s_field_ref is now the "root" of the expression for the child filter
	return TransformFilter(0, StructType::GetChildType(column_type, struct_filter.child_idx),
	                       *struct_filter.child_filter, return_type);
}

substrait::Expression *DuckDBToSubstrait::TransformConjunctionAndFilter(uint64_t col_idx, const LogicalType &column_type,
                                                                       const TableFilter &dfilter, const LogicalType &return_type) {
	auto &conjunction_filter = dfilter.Cast<ConjunctionAndFilter>();
	return CreateConjunction(conjunction_filter.child_filters, [&](const unique_ptr<TableFilter> &in) {
		return TransformFilter(col_idx, column_type, *in, return_type);
	});
}

substrait::Expression *DuckDBToSubstrait::TransformConjunctionOrFilter(uint64_t col_idx, const LogicalType &column_type,
                                                                      const TableFilter &dfilter, const LogicalType &return_type) {
	auto &conjunction_filter = dfilter.Cast<ConjunctionOrFilter>();
	return CreateConjunction(conjunction_filter.child_filters, [&](const unique_ptr<TableFilter> &in) {
		return TransformFilter(col_idx, column_type, *in, return_type);
	}, "or");
}

substrait::Expression *DuckDBToSubstrait::TransformConstantComparisonFilter(uint64_t col_idx,
                                                                            const LogicalType &column_type,
                                                                            const TableFilter &dfilter,
                                                                            const LogicalType &return_type) {
	auto s_expr = new substrait::Expression();
	auto s_scalar = s_expr->mutable_scalar_function();
	auto &constant_filter = dfilter.Cast<ConstantFilter>();
	*s_scalar->mutable_output_type() = DuckToSubstraitType(LogicalTypeId::BOOLEAN);
	auto s_arg = s_scalar->add_arguments();
	CreateFieldRef(s_arg->mutable_value(), col_idx);
	s_arg = s_scalar->add_arguments();
	TransformConstant(constant_filter.constant, *s_arg->mutable_value());
	uint64_t function_id;
	vector<::substrait::Type> args_types;
	args_types.emplace_back(DuckToSubstraitType(column_type));

	args_types.emplace_back(DuckToSubstraitType(constant_filter.constant.type()));
	switch (constant_filter.comparison_type) {
	case ExpressionType::COMPARE_EQUAL:
		function_id = RegisterFunction("equal", args_types);
		break;
	case ExpressionType::COMPARE_NOTEQUAL:
		function_id = RegisterFunction("not_equal", args_types);
		break;
	case ExpressionType::COMPARE_LESSTHANOREQUALTO:
		function_id = RegisterFunction("lte", args_types);
		break;
	case ExpressionType::COMPARE_LESSTHAN:
		function_id = RegisterFunction("lt", args_types);
		break;
	case ExpressionType::COMPARE_GREATERTHAN:
		function_id = RegisterFunction("gt", args_types);
		break;
	case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
		function_id = RegisterFunction("gte", args_types);
		break;
	case ExpressionType::COMPARE_NOT_DISTINCT_FROM:
		function_id = RegisterFunction("is_not_distinct_from", args_types);
		break;
	default:
		throw InternalException(ExpressionTypeToString(constant_filter.comparison_type));
	}
	s_scalar->set_function_reference(function_id);
	return s_expr;
}

substrait::Expression *DuckDBToSubstrait::TransformInFilter(uint64_t col_idx, const LogicalType &column_type,
                                                            const TableFilter &dfilter, const LogicalType &return_type) {
	auto s_expr = new substrait::Expression();
	auto &in_filter = dfilter.Cast<InFilter>();
	auto singular_or_list = s_expr->mutable_singular_or_list();

	// Set the input expression (the column being filtered)
	CreateFieldRef(singular_or_list->mutable_value(), col_idx);

	// Add the options (the values in the IN list)
	        for (auto &constant_value : in_filter.values) {
		TransformConstant(constant_value, *singular_or_list->add_options());
	}

	return s_expr;
}

substrait::Expression *DuckDBToSubstrait::TransformDynamicFilter(uint64_t col_idx, const LogicalType &column_type, const TableFilter &dfilter, const LogicalType &return_type) {
	auto &dynamic_filter = dfilter.Cast<DynamicFilter>();
	if (!dynamic_filter.filter_data || !dynamic_filter.filter_data->filter) {
		throw InternalException("Dynamic filter data or inner filter is null");
	}
	// Dynamic filter wraps a ConstantFilter, so we transform the inner filter
	return TransformConstantComparisonFilter(col_idx, column_type, *dynamic_filter.filter_data->filter, return_type);
}

substrait::Expression *DuckDBToSubstrait::TransformExpressionFilter(uint64_t col_idx, const LogicalType &column_type, const TableFilter &dfilter, const LogicalType &return_type) {
	auto s_expr = new substrait::Expression();
	auto &expr_filter = dfilter.Cast<ExpressionFilter>();

	// Create a proper column reference for the ToExpression method
	auto column_ref = make_uniq<BoundReferenceExpression>(column_type, col_idx);
	auto bound_expr = expr_filter.ToExpression(*column_ref);

	// Transform the properly bound expression
	TransformExpr(*bound_expr, *s_expr);
	return s_expr;
}

substrait::Expression *DuckDBToSubstrait::TransformFilter(uint64_t col_idx, const LogicalType &column_type,
                                                          const TableFilter &dfilter, const LogicalType &return_type) {
	switch (dfilter.filter_type) {
	case TableFilterType::CONJUNCTION_AND:
		return TransformConjunctionAndFilter(col_idx, column_type, dfilter, return_type);
	case TableFilterType::CONJUNCTION_OR:
		return TransformConjunctionOrFilter(col_idx, column_type, dfilter, return_type);
	case TableFilterType::CONSTANT_COMPARISON:
		return TransformConstantComparisonFilter(col_idx, column_type, dfilter, return_type);
	case TableFilterType::DYNAMIC_FILTER:
		return TransformDynamicFilter(col_idx, column_type, dfilter, return_type);
	case TableFilterType::EXPRESSION_FILTER:
		return TransformExpressionFilter(col_idx, column_type, dfilter, return_type);
	case TableFilterType::IN_FILTER:
		return TransformInFilter(col_idx, column_type, dfilter, return_type);
	case TableFilterType::IS_NOT_NULL:
		return TransformIsNotNullFilter(col_idx, column_type, dfilter, return_type);
	case TableFilterType::IS_NULL:
		return TransformIsNullFilter(col_idx, column_type, dfilter, return_type);
	case TableFilterType::OPTIONAL_FILTER:
		return nullptr;
        case TableFilterType::STRUCT_EXTRACT:
		return TransformStructExtractFilter(col_idx, column_type, dfilter, return_type);
        default:
		throw NotImplementedException("Unsupported table filter type: %s",
			EnumUtil::ToString(dfilter.filter_type));
	}
}

substrait::Expression *DuckDBToSubstrait::TransformJoinCond(const JoinCondition &dcond, uint64_t left_ncol) {
	auto expr = new substrait::Expression();
	if (dcond.comparison == ExpressionType::COMPARE_DISTINCT_FROM) {
		// Substrait has no IS DISTINCT FROM; emit not(is_not_distinct_from(left, right)).
		auto not_fun = expr->mutable_scalar_function();
		auto inner_fun = not_fun->add_arguments()->mutable_value()->mutable_scalar_function();
		vector<::substrait::Type> cmp_arg_types;
		TransformExpr(*dcond.left, *inner_fun->add_arguments()->mutable_value());
		cmp_arg_types.emplace_back(DuckToSubstraitType(dcond.left->return_type));
		TransformExpr(*dcond.right, *inner_fun->add_arguments()->mutable_value(), left_ncol);
		cmp_arg_types.emplace_back(DuckToSubstraitType(dcond.right->return_type));
		*inner_fun->mutable_output_type() = DuckToSubstraitType(LogicalType::BOOLEAN);
		inner_fun->set_function_reference(RegisterFunction("is_not_distinct_from", cmp_arg_types));
		vector<::substrait::Type> not_arg_types;
		not_arg_types.emplace_back(DuckToSubstraitType(LogicalType::BOOLEAN));
		not_fun->set_function_reference(RegisterFunction("not", not_arg_types));
		*not_fun->mutable_output_type() = DuckToSubstraitType(LogicalType::BOOLEAN);
		return expr;
	}
	string join_comparision;
	switch (dcond.comparison) {
	case ExpressionType::COMPARE_EQUAL:
		join_comparision = "equal";
		break;
	case ExpressionType::COMPARE_NOTEQUAL:
		join_comparision = "not_equal";
		break;
	case ExpressionType::COMPARE_GREATERTHAN:
		join_comparision = "gt";
		break;
	case ExpressionType::COMPARE_NOT_DISTINCT_FROM:
		join_comparision = "is_not_distinct_from";
		break;
	case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
		join_comparision = "gte";
		break;
	case ExpressionType::COMPARE_LESSTHANOREQUALTO:
		join_comparision = "lte";
		break;
	case ExpressionType::COMPARE_LESSTHAN:
		join_comparision = "lt";
		break;
	default:
		throw NotImplementedException("Unsupported join comparison: " + ExpressionTypeToOperator(dcond.comparison));
	}
	vector<::substrait::Type> args_types;
	auto scalar_fun = expr->mutable_scalar_function();
	auto s_arg = scalar_fun->add_arguments();
	TransformExpr(*dcond.left, *s_arg->mutable_value());
	args_types.emplace_back(DuckToSubstraitType(dcond.left->return_type));

	s_arg = scalar_fun->add_arguments();
	TransformExpr(*dcond.right, *s_arg->mutable_value(), left_ncol);
	args_types.emplace_back(DuckToSubstraitType(dcond.right->return_type));

	LogicalType bool_type = LogicalType::BOOLEAN;
	*scalar_fun->mutable_output_type() = DuckToSubstraitType(bool_type);
	scalar_fun->set_function_reference(RegisterFunction(join_comparision, args_types));

	return expr;
}

void DuckDBToSubstrait::TransformOrder(const BoundOrderByNode &dordf, substrait::SortField &sordf) {
	switch (dordf.type) {
	case OrderType::ASCENDING:
		switch (dordf.null_order) {
		case OrderByNullType::NULLS_FIRST:
			sordf.set_direction(
			    substrait::SortField_SortDirection::SortField_SortDirection_SORT_DIRECTION_ASC_NULLS_FIRST);
			break;
		case OrderByNullType::NULLS_LAST:
			sordf.set_direction(
			    substrait::SortField_SortDirection::SortField_SortDirection_SORT_DIRECTION_ASC_NULLS_LAST);

			break;
		default:
			throw InternalException("Unsupported ordering type");
		}
		break;
	case OrderType::DESCENDING:
		switch (dordf.null_order) {
		case OrderByNullType::NULLS_FIRST:
			sordf.set_direction(
			    substrait::SortField_SortDirection::SortField_SortDirection_SORT_DIRECTION_DESC_NULLS_FIRST);
			break;
		case OrderByNullType::NULLS_LAST:
			sordf.set_direction(
			    substrait::SortField_SortDirection::SortField_SortDirection_SORT_DIRECTION_DESC_NULLS_LAST);

			break;
		default:
			throw InternalException("Unsupported ordering type");
		}
		break;
	default:
		throw InternalException("Unsupported ordering type");
	}
	TransformExpr(*dordf.expression, *sordf.mutable_expr());
}

substrait::Rel *DuckDBToSubstrait::TransformFilter(LogicalOperator &dop) {

	auto &dfilter = dop.Cast<LogicalFilter>();

	auto res = TransformOp(*dop.children[0]);

	if (!dfilter.expressions.empty()) {
		auto filter = new substrait::Rel();
		filter->mutable_filter()->set_allocated_input(res);
		filter->mutable_filter()->set_allocated_condition(
		    CreateConjunction(dfilter.expressions, [&](const unique_ptr<Expression> &in) {
			    auto expr = new substrait::Expression();
			    TransformExpr(*in, *expr);
			    return expr;
		    }));
		res = filter;
	}

	if (!dfilter.projection_map.empty()) {
		auto projection = new substrait::Rel();
		auto sproj = projection->mutable_project();
		sproj->set_allocated_input(res);
		auto child_column_count = GetColumnCount(*dop.children[0]);
		auto t_index = 0;
		vector<int32_t> output_mapping;
		for (auto col_idx : dfilter.projection_map) {
			CreateFieldRef(sproj->add_expressions(), col_idx);
			output_mapping.push_back(child_column_count + t_index);
			++t_index;
		}
		auto rel_common = CreateOutputMapping(output_mapping);
		sproj->set_allocated_common(rel_common);
		res = projection;
	}
	return res;
}

substrait::RelCommon *DuckDBToSubstrait::CreateOutputMapping(vector<int32_t> vector) {
	auto rel_common = new substrait::RelCommon();
	auto output_mapping = rel_common->mutable_emit()->mutable_output_mapping();
	for (auto &col_idx : vector) {
		output_mapping->Add(col_idx);
	}
	return rel_common;
}

bool DuckDBToSubstrait::IsPassthroughProjection(LogicalProjection &dproj, idx_t child_column_count,
                                                bool &needs_output_mapping) {
	// Length of the leading identity prefix: expressions [0..k) are exactly #0, #1, ..., #(k-1).
	idx_t k = 0;
	while (k < dproj.expressions.size() && dproj.expressions[k]->type == ExpressionType::BOUND_REF &&
	       dproj.expressions[k].get()->Cast<BoundReferenceExpression>().index == k) {
		k++;
	}
	// A bare emit (no output mapping, just input columns followed by the emitted expressions) is
	// only valid when every input column is passed through identically and everything after the
	// prefix is a freshly-computed (non-reference) expression. A reference after the prefix - a
	// reorder, or a duplicate column such as SELECT s, s - must go through an output mapping, or
	// the extra/duplicate column would be silently dropped.
	bool ref_after_prefix = false;
	for (idx_t i = k; i < dproj.expressions.size(); i++) {
		if (dproj.expressions[i]->type == ExpressionType::BOUND_REF) {
			ref_after_prefix = true;
			break;
		}
	}
	needs_output_mapping = (k != child_column_count) || ref_after_prefix;
	// Pure passthrough (skippable): identity over exactly all input columns and nothing else.
	return k == child_column_count && k == dproj.expressions.size();
}

substrait::Rel *DuckDBToSubstrait::TransformUnnest(LogicalOperator &dop) {
	// Substrait has no UNNEST relation. UNNEST is reconstructable at the parser level
	// (unnest(list) in a projection select list re-creates the cardinality change), so emit
	// a project over the child that passes the child columns through and adds, for each
	// unnest expression, a __substrait_unnest__(list) marker the consumer rebuilds as
	// unnest(list). The output layout matches LogicalUnnest: child columns then unnested
	// expressions.
	auto &dunnest = dop.Cast<LogicalUnnest>();
	auto &child = *dop.children[0];
	idx_t child_count = child.types.size();

	auto rel = new substrait::Rel();
	auto sproj = rel->mutable_project();
	sproj->set_allocated_input(TransformOp(child));

	vector<int32_t> output_mapping;
	for (idx_t i = 0; i < child_count; i++) {
		// Passthrough child column i (emit via the mapping as an input reference).
		output_mapping.push_back(static_cast<int32_t>(i));
	}
	for (idx_t j = 0; j < dunnest.expressions.size(); j++) {
		auto &unnest_expr = dunnest.expressions[j]->Cast<BoundUnnestExpression>();
		auto marker = sproj->add_expressions()->mutable_scalar_function();
		TransformExpr(*unnest_expr.child, *marker->add_arguments()->mutable_value());
		vector<::substrait::Type> arg_types {DuckToSubstraitType(unnest_expr.child->return_type)};
		marker->set_function_reference(RegisterFunction("__substrait_unnest__", arg_types));
		*marker->mutable_output_type() = DuckToSubstraitType(unnest_expr.return_type);
		output_mapping.push_back(static_cast<int32_t>(child_count + j));
	}
	sproj->set_allocated_common(CreateOutputMapping(output_mapping));
	return rel;
}

substrait::Rel *DuckDBToSubstrait::TransformProjection(LogicalOperator &dop) {
	auto res = new substrait::Rel();
	auto &dproj = dop.Cast<LogicalProjection>();

	auto child_column_count = GetColumnCount(*dop.children[0]);
	auto need_output_mapping = true;
	if (IsPassthroughProjection(dproj, child_column_count, need_output_mapping)) {
		// skip the projection
		return TransformOp(*dop.children[0]);
	}

	auto sproj = res->mutable_project();
	sproj->set_allocated_input(TransformOp(*dop.children[0]));

	auto t_index = 0;
	vector<int32_t> output_mapping;
	for (auto &dexpr : dproj.expressions) {
		switch (dexpr->type) {
		case ExpressionType::BOUND_REF: {
			auto &dref = dexpr.get()->Cast<BoundReferenceExpression>();
			output_mapping.push_back(dref.index);
			break;
		}
		default:
			TransformExpr(*dexpr.get(), *sproj->add_expressions());
			output_mapping.push_back(child_column_count + t_index);
			t_index++;
		}
	}
	if (need_output_mapping) {
		if (sproj->expressions_size() == 0) {
			// atleast one expression should be there, add zeroth column as dummy expression
			CreateFieldRef(sproj->add_expressions(), 0);
		}
		auto rel_common = CreateOutputMapping(output_mapping);
		sproj->set_allocated_common(rel_common);
	}
	return res;
}

substrait::Rel *DuckDBToSubstrait::TransformTopN(LogicalOperator &dop) {
	auto &dtopn = dop.Cast<LogicalTopN>();
	auto res = new substrait::Rel();
	auto stopn = res->mutable_fetch();

	auto sord_rel = new substrait::Rel();
	auto sord = sord_rel->mutable_sort();
	sord->set_allocated_input(TransformOp(*dop.children[0]));

	for (auto &dordf : dtopn.orders) {
		TransformOrder(dordf, *sord->add_sorts());
	}

	stopn->set_allocated_input(sord_rel);
	stopn->set_offset(static_cast<int64_t>(dtopn.offset));
	stopn->set_count(static_cast<int64_t>(dtopn.limit));
	return res;
}

substrait::Rel *DuckDBToSubstrait::TransformLimit(LogicalOperator &dop) {
	auto &dlimit = dop.Cast<LogicalLimit>();
	// figure out limit and offset of this node
	int32_t limit_val;
	int32_t offset_val;
	switch (dlimit.limit_val.Type()) {
	case LimitNodeType::CONSTANT_VALUE:
		limit_val = static_cast<int32_t>(dlimit.limit_val.GetConstantValue());
		break;
	case LimitNodeType::UNSET:
		limit_val = -1;
		break;
	default:
		throw InternalException("Unsupported limit value type");
	}
	switch (dlimit.offset_val.Type()) {
	case LimitNodeType::CONSTANT_VALUE:
		offset_val = static_cast<int32_t>(dlimit.offset_val.GetConstantValue());
		break;
	case LimitNodeType::UNSET:
		offset_val = 0;
		break;
	default:
		throw InternalException("Unsupported offset value type");
	}

	auto res = new substrait::Rel();
	auto stopn = res->mutable_fetch();
	stopn->set_allocated_input(TransformOp(*dop.children[0]));

	stopn->set_offset(offset_val);
	stopn->set_count(limit_val);
	return res;
}

substrait::Rel *DuckDBToSubstrait::TransformOrderBy(LogicalOperator &dop) {
	auto res = new substrait::Rel();
	auto &dord = dop.Cast<LogicalOrder>();
	auto sord = res->mutable_sort();

	sord->set_allocated_input(TransformOp(*dop.children[0]));

	for (auto &dordf : dord.orders) {
		TransformOrder(dordf, *sord->add_sorts());
	}

	if (!dord.projection_map.empty()) {
		auto proj_rel = new substrait::Rel();
		auto projection = proj_rel->mutable_project();
		auto child_column_count = GetColumnCount(*dop.children[0]);
		for (auto &col_idx : dord.projection_map) {
			CreateFieldRef(projection->add_expressions(), col_idx);
		}
		vector<int32_t> output_mapping;
		for (idx_t i = 0; i < projection->expressions_size(); i++) {
			output_mapping.push_back(child_column_count + i);
		}
		auto rel_common = CreateOutputMapping(output_mapping);
		projection->set_allocated_common(rel_common);
		projection->set_allocated_input(res);
		return proj_rel;
	}

	return res;
}

void PrintRelAsJson(substrait::Rel *rel) {
	static int i;
	std::string json_output;
	google::protobuf::util::JsonPrintOptions options;
	options.add_whitespace = false;               // Pretty-print with indentation
	options.always_print_primitive_fields = true; // Print even if default values

	auto status = google::protobuf::util::MessageToJsonString(*rel, &json_output, options);
	if (!status.ok()) {
		Printer::Print("pb MessageToJsonString failed");
	}

	Printer::Print(std::to_string(i) + "==>\n" + json_output);
	++i;
}

substrait::Rel *DuckDBToSubstrait::TransformComparisonJoin(LogicalOperator &dop) {
	auto res = new substrait::Rel();
	auto sjoin = res->mutable_join();
	auto &djoin = dop.Cast<LogicalComparisonJoin>();

	// An ASOF join is structurally a comparison join (equality partition keys + an inequality
	// "as of" key) that substrait has no native type for, so emit the normal JoinRel and tag it
	// so the consumer rebuilds it with JoinRefType::ASOF.
	if (dop.type == LogicalOperatorType::LOGICAL_ASOF_JOIN) {
		TagJoinRefType(sjoin->mutable_common(), "asof");
	}

	// RIGHT_SEMI / RIGHT_ANTI are equivalent to LEFT_SEMI / LEFT_ANTI with swapped children.
	bool is_right_semi = djoin.join_type == JoinType::RIGHT_SEMI || djoin.join_type == JoinType::RIGHT_ANTI;
	idx_t left_child_idx = is_right_semi ? 1 : 0;
	idx_t right_child_idx = is_right_semi ? 0 : 1;
	
	sjoin->set_allocated_left(TransformOp(*dop.children[left_child_idx]));
	sjoin->set_allocated_right(TransformOp(*dop.children[right_child_idx]));

	auto left_col_count = dop.children[left_child_idx]->types.size();
	if (dop.children[left_child_idx]->type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
		auto &child_join = dop.children[left_child_idx]->Cast<LogicalComparisonJoin>();
		if (child_join.join_type != JoinType::SEMI && child_join.join_type != JoinType::ANTI && child_join.join_type != JoinType::RIGHT_SEMI) {
			left_col_count = child_join.left_projection_map.size() + child_join.right_projection_map.size();
		} else {
			left_col_count = child_join.left_projection_map.size();
		}
	}
	
	// For RIGHT_SEMI, we need to swap the column references in join conditions
	auto right_col_count = dop.children[right_child_idx]->types.size();
	if (is_right_semi) {
		// For RIGHT_SEMI, swap left and right expressions in conditions
		sjoin->set_allocated_expression(CreateConjunction(
		    djoin.conditions, [&](const JoinCondition &in) {
				// Create expression with swapped left/right
				auto expr = new substrait::Expression();
				string join_comparision;
				switch (in.comparison) {
				case ExpressionType::COMPARE_EQUAL:
					join_comparision = "equal";
					break;
				case ExpressionType::COMPARE_NOTEQUAL:
					join_comparision = "not_equal";
					break;
				case ExpressionType::COMPARE_GREATERTHAN:
					// Swap: left > right becomes right < left
					join_comparision = "lt";
					break;
				case ExpressionType::COMPARE_NOT_DISTINCT_FROM:
					join_comparision = "is_not_distinct_from";
					break;
				case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
					// Swap: left >= right becomes right <= left
					join_comparision = "lte";
					break;
				case ExpressionType::COMPARE_LESSTHANOREQUALTO:
					// Swap: left <= right becomes right >= left
					join_comparision = "gte";
					break;
				case ExpressionType::COMPARE_LESSTHAN:
					// Swap: left < right becomes right > left
					join_comparision = "gt";
					break;
				default:
					throw NotImplementedException("Unsupported join comparison: " + ExpressionTypeToOperator(in.comparison));
				}
				vector<::substrait::Type> args_types;
				auto scalar_fun = expr->mutable_scalar_function();
				
				// Swap: right expression first (no offset)
				auto s_arg = scalar_fun->add_arguments();
				TransformExpr(*in.right, *s_arg->mutable_value());
				args_types.emplace_back(DuckToSubstraitType(in.right->return_type));
				
				// Then left expression (with offset)
				s_arg = scalar_fun->add_arguments();
				TransformExpr(*in.left, *s_arg->mutable_value(), left_col_count);
				args_types.emplace_back(DuckToSubstraitType(in.left->return_type));
				
				LogicalType bool_type = LogicalType::BOOLEAN;
				*scalar_fun->mutable_output_type() = DuckToSubstraitType(bool_type);
				scalar_fun->set_function_reference(RegisterFunction(join_comparision, args_types));
				
				return expr;
			}));
	} else {
		sjoin->set_allocated_expression(CreateConjunction(
		    djoin.conditions, [&](const JoinCondition &in) { return TransformJoinCond(in, left_col_count); }));
	}

	SetJoinType(djoin.join_type, sjoin);
	// somewhat odd semantics on our side
	if (djoin.left_projection_map.empty()) {
		for (uint64_t i = 0; i < dop.children[0]->types.size(); i++) {
			djoin.left_projection_map.push_back(i);
		}
	}
	if (djoin.right_projection_map.empty()) {
		for (uint64_t i = 0; i < dop.children[1]->types.size(); i++) {
			djoin.right_projection_map.push_back(i);
		}
	}
	// TODO this projection seems redundant but from_substrait does not work without it
	auto proj_rel = new substrait::Rel();
	auto projection = proj_rel->mutable_project();
	auto child_column_count = GetColumnCount(*dop.children[left_child_idx]);
	
	// For RIGHT_SEMI (now converted to LEFT_SEMI with swapped children), use right_projection_map
	// For SEMI, use left_projection_map
	auto &projection_map = is_right_semi ? djoin.right_projection_map : djoin.left_projection_map;
	for (auto idx : projection_map) {
		CreateFieldRef(projection->add_expressions(), idx);
	}
	// Semi/anti joins output the left columns only; everything else also carries the right side.
	if (!IsLeftOnlyJoin(djoin.join_type)) {
		child_column_count += GetColumnCount(*dop.children[right_child_idx]);
		for (auto right_idx : djoin.right_projection_map) {
			CreateFieldRef(projection->add_expressions(), right_idx + left_col_count);
		}
	}

	vector<int32_t> output_mapping;
	for (idx_t i = 0; i < projection->expressions_size(); i++) {
		output_mapping.push_back(child_column_count + i);
	}
	auto rel_common = CreateOutputMapping(output_mapping);
	projection->set_allocated_common(rel_common);
	projection->set_allocated_input(res);
	return proj_rel;
}

bool DuckDBToSubstrait::IsLeftOnlyJoin(JoinType join_type) {
	// RIGHT_SEMI/RIGHT_ANTI reach here only after their children were swapped, so they too are
	// left-only.
	return join_type == JoinType::SEMI || join_type == JoinType::RIGHT_SEMI || join_type == JoinType::ANTI ||
	       join_type == JoinType::RIGHT_ANTI;
}

void DuckDBToSubstrait::TagJoinRefType(substrait::RelCommon *common, const string &tag) {
	// substrait has no native ASOF/POSITIONAL join, but DuckDB's relation API does (JoinRefType).
	// Carry the ref type as an enhancement (a semantic extension the consumer MUST honour) in a
	// single-string nested struct, matching the Any-detail convention used for table functions.
	substrait::Expression_Nested_Struct hint;
	hint.add_fields()->mutable_literal()->set_string(tag);
	common->mutable_advanced_extension()->mutable_enhancement()->PackFrom(hint);
}

void DuckDBToSubstrait::SetJoinType(JoinType join_type, substrait::JoinRel *sjoin) {
	switch (join_type) {
	case JoinType::INNER:
		sjoin->set_type(substrait::JoinRel::JoinType::JoinRel_JoinType_JOIN_TYPE_INNER);
		break;
	case JoinType::LEFT:
		sjoin->set_type(substrait::JoinRel::JoinType::JoinRel_JoinType_JOIN_TYPE_LEFT);
		break;
	case JoinType::RIGHT:
		sjoin->set_type(substrait::JoinRel::JoinType::JoinRel_JoinType_JOIN_TYPE_RIGHT);
		break;
	case JoinType::SINGLE:
		sjoin->set_type(substrait::JoinRel::JoinType::JoinRel_JoinType_JOIN_TYPE_LEFT_SINGLE);
		break;
	case JoinType::SEMI:
		sjoin->set_type(substrait::JoinRel::JoinType::JoinRel_JoinType_JOIN_TYPE_LEFT_SEMI);
		break;
	case JoinType::RIGHT_SEMI:
		// Convert RIGHT_SEMI to LEFT_SEMI since we swapped the children
		sjoin->set_type(substrait::JoinRel::JoinType::JoinRel_JoinType_JOIN_TYPE_LEFT_SEMI);
		break;
	case JoinType::ANTI:
		sjoin->set_type(substrait::JoinRel::JoinType::JoinRel_JoinType_JOIN_TYPE_LEFT_ANTI);
		break;
	case JoinType::RIGHT_ANTI:
		// Convert RIGHT_ANTI to LEFT_ANTI since we swapped the children
		sjoin->set_type(substrait::JoinRel::JoinType::JoinRel_JoinType_JOIN_TYPE_LEFT_ANTI);
		break;
	case JoinType::MARK:
		sjoin->set_type(substrait::JoinRel::JoinType::JoinRel_JoinType_JOIN_TYPE_LEFT_MARK);
		break;
	case JoinType::OUTER:
		sjoin->set_type(substrait::JoinRel::JoinType::JoinRel_JoinType_JOIN_TYPE_OUTER);
		break;
	default:
		throw NotImplementedException("Unsupported join type " + JoinTypeToString(join_type));
	}
}

substrait::Rel *DuckDBToSubstrait::TransformAnyJoin(LogicalOperator &dop) {
	auto res = new substrait::Rel();
	auto sjoin = res->mutable_join();
	auto &djoin = dop.Cast<LogicalAnyJoin>();

	sjoin->set_allocated_left(TransformOp(*dop.children[0]));
	sjoin->set_allocated_right(TransformOp(*dop.children[1]));

	auto left_col_count = dop.children[0]->types.size();

	// An ANY join carries a single arbitrary boolean condition (e.g. (a<b) OR (c>d)), already
	// resolved against the combined [left | right] column space, so it round-trips directly as
	// the substrait JoinRel expression - no per-side offsetting needed.
	TransformExpr(*djoin.condition, *sjoin->mutable_expression());

	SetJoinType(djoin.join_type, sjoin);

	// Same redundant passthrough projection as TransformComparisonJoin (the consumer's relation
	// API needs it to settle the join's output columns).
	if (djoin.left_projection_map.empty()) {
		for (uint64_t i = 0; i < dop.children[0]->types.size(); i++) {
			djoin.left_projection_map.push_back(i);
		}
	}
	if (djoin.right_projection_map.empty()) {
		for (uint64_t i = 0; i < dop.children[1]->types.size(); i++) {
			djoin.right_projection_map.push_back(i);
		}
	}
	auto proj_rel = new substrait::Rel();
	auto projection = proj_rel->mutable_project();
	auto child_column_count = GetColumnCount(*dop.children[0]);
	for (auto idx : djoin.left_projection_map) {
		CreateFieldRef(projection->add_expressions(), idx);
	}
	if (!IsLeftOnlyJoin(djoin.join_type)) {
		child_column_count += GetColumnCount(*dop.children[1]);
		for (auto right_idx : djoin.right_projection_map) {
			CreateFieldRef(projection->add_expressions(), right_idx + left_col_count);
		}
	}
	vector<int32_t> output_mapping;
	for (idx_t i = 0; i < projection->expressions_size(); i++) {
		output_mapping.push_back(child_column_count + i);
	}
	projection->set_allocated_common(CreateOutputMapping(output_mapping));
	projection->set_allocated_input(res);
	return proj_rel;
}

substrait::Rel *DuckDBToSubstrait::TransformPositionalJoin(LogicalOperator &dop) {
	// A positional join pairs rows by ordinal position with no condition. substrait has no
	// positional join, so emit a cross product tagged with the ref type; the consumer rebuilds a
	// JoinRefType::POSITIONAL join.
	auto rel = new substrait::Rel();
	auto sub_cross_prod = rel->mutable_cross();
	sub_cross_prod->set_allocated_left(TransformOp(*dop.children[0]));
	sub_cross_prod->set_allocated_right(TransformOp(*dop.children[1]));
	TagJoinRefType(sub_cross_prod->mutable_common(), "positional");
	return rel;
}

substrait::Rel *DuckDBToSubstrait::TransformDelimJoin(LogicalOperator &dop) {
	auto &djoin = dop.Cast<LogicalComparisonJoin>();
	// A delim join decorrelates a subquery: the de-duplicated side (the LHS, or the RHS when
	// delim_flipped) is the delim source, whose duplicate_eliminated_columns are fed - as their
	// distinct values - into the DELIM_GET magnets in the other side. We re-materialise each
	// magnet as DISTINCT(project(those columns, source)) (see TransformDelimGet), turning the
	// whole thing into a plain comparison join over standard relational algebra the consumer can
	// rebuild. Push the source so the DELIM_GET(s) hit while transforming the children know what
	// to emit. (The resolver resolves duplicate_eliminated_columns against this same side.)
	auto source_idx = djoin.delim_flipped ? 1 : 0;
	delim_source_stack.push_back(DelimContext {dop.children[source_idx].get(), &djoin.duplicate_eliminated_columns});
	auto result = TransformComparisonJoin(dop);
	delim_source_stack.pop_back();
	return result;
}

substrait::Rel *DuckDBToSubstrait::TransformDelimGet(LogicalOperator &dop) {
	if (delim_source_stack.empty()) {
		throw NotImplementedException("DELIM_GET encountered outside of a DELIM_JOIN");
	}
	auto &ctx = delim_source_stack.back();
	auto &source = *ctx.source;
	auto &dup_cols = *ctx.dup_elim_cols;

	// project(duplicate_eliminated_columns) over a fresh emission of the delim source. The
	// dup-elim columns are positional references into the source's output, so they transform with
	// no offset; the emit mapping keeps only those projected expressions.
	auto proj_rel = new substrait::Rel();
	auto projection = proj_rel->mutable_project();
	projection->set_allocated_input(TransformOp(source));
	auto src_ncols = source.types.size();
	vector<int32_t> proj_mapping;
	for (idx_t i = 0; i < dup_cols.size(); i++) {
		TransformExpr(*dup_cols[i], *projection->add_expressions());
		proj_mapping.push_back(static_cast<int32_t>(src_ncols + i));
	}
	projection->set_allocated_common(CreateOutputMapping(proj_mapping));

	// group-by-all aggregate (no measures) = the distinct delim values the magnet produced.
	auto agg_rel = new substrait::Rel();
	auto saggr = agg_rel->mutable_aggregate();
	saggr->set_allocated_input(proj_rel);
	auto sgrp = saggr->add_groupings();
	for (idx_t i = 0; i < dup_cols.size(); i++) {
		CreateFieldRef(saggr->add_grouping_expressions(), i);
		sgrp->add_expression_references(static_cast<uint32_t>(i));
	}
	return agg_rel;
}

substrait::Rel *DuckDBToSubstrait::TransformAggregateGroup(LogicalOperator &dop) {
	auto res = new substrait::Rel();
	auto &daggr = dop.Cast<LogicalAggregate>();
	auto saggr = res->mutable_aggregate();
	saggr->set_allocated_input(TransformOp(*dop.children[0]));
	
	// In v0.89.0, grouping expressions are stored at the AggregateRel level
	// and groupings reference them by index
	for (auto &dgrp : daggr.groups) {
		// Add the expression to the AggregateRel's grouping_expressions array
		// This supports both simple column references (BOUND_REF) and complex expressions
		auto grouping_expr = saggr->add_grouping_expressions();
		TransformExpr(*dgrp, *grouping_expr);
	}
	
	// Handle multiple grouping sets (for ROLLUP, CUBE, GROUPING SETS)
	if (daggr.grouping_sets.empty()) {
		// No explicit grouping sets - create a single grouping set with all groups
		auto sgrp = saggr->add_groupings();
		for (idx_t i = 0; i < daggr.groups.size(); i++) {
			sgrp->add_expression_references(i);
		}
	} else {
		// Multiple grouping sets - convert each one
		for (auto &grouping_set : daggr.grouping_sets) {
			auto sgrp = saggr->add_groupings();
			for (auto &group_idx : grouping_set) {
				sgrp->add_expression_references(group_idx);
			}
		}
	}
	for (auto &dmeas : daggr.expressions) {
		auto smeasure = saggr->add_measures();
		auto smeas = smeasure->mutable_measure();
		if (dmeas->type != ExpressionType::BOUND_AGGREGATE) {
			// TODO push projection or push substrait, too
			throw NotImplementedException("No non-aggregate expressions in measures yet");
		}
		auto &daexpr = dmeas->Cast<BoundAggregateExpression>();

		// Some aggregates carry result-affecting configuration in their bind data rather
		// than as arguments (e.g. bitstring_agg's min/max range). Those parameters are not
		// representable, so emitting the aggregate would silently change results on a
		// round-trip (a materialization/caching hazard). Reject them as a clean boundary.
		// quantile_disc/quantile_cont fold their quantile into the header-visible QuantileBindData
		// (recovered below), but bitstring_agg, approx_quantile and reservoir_quantile keep theirs
		// in bind-data structs defined in .cpp files we cannot reach - so emitting them would drop
		// the parameter and silently change the result. Reject those as a clean boundary rather
		// than produce a wrong/unbindable plan.
		if (daexpr.function.name == "bitstring_agg" || daexpr.function.name == "approx_quantile" ||
		    daexpr.function.name == "reservoir_quantile") {
			throw NotImplementedException("Aggregate '" + daexpr.function.name +
			                              "' carries non-representable parameters in its bind data and is not "
			                              "supported by to_substrait");
		}

		*smeas->mutable_output_type() = DuckToSubstraitType(daexpr.return_type);
		vector<::substrait::Type> args_types;
		for (auto &darg : daexpr.children) {
			auto s_arg = smeas->add_arguments();
			args_types.emplace_back(DuckToSubstraitType(darg->return_type));
			TransformExpr(*darg, *s_arg->mutable_value());
		}
		// Quantile aggregates fold their quantile argument (e.g. the 0.5 in approx_quantile(x,
		// 0.5)) into bind data during binding, leaving only the value column as a child. Recover
		// it so the round-tripped call rebinds to the same quantile instead of silently changing
		// the result. The result type tells us whether the original was a scalar quantile or a
		// list of quantiles.
		// Only quantile_disc/quantile_cont expose the quantile as a public argument; median/mad
		// (and other QuantileBindData users) hard-code their quantile (0.5), so re-emitting it would
		// produce an unbindable two-argument call. For those, dropping it is lossless - the consumer
		// rebinds to the same fixed quantile.
		if (daexpr.bind_info &&
		    (daexpr.function.name == "quantile_disc" || daexpr.function.name == "quantile_cont")) {
			if (auto *qbind = dynamic_cast<QuantileBindData *>(daexpr.bind_info.get())) {
				if (daexpr.return_type.id() == LogicalTypeId::LIST) {
					Value quantile_list = Value::LIST(LogicalType::DOUBLE, {});
					vector<Value> qs;
					for (auto &q : qbind->quantiles) {
						qs.push_back(q.val);
					}
					quantile_list = Value::LIST(LogicalType::DOUBLE, std::move(qs));
					auto s_arg = smeas->add_arguments();
					TransformConstant(quantile_list, *s_arg->mutable_value());
					args_types.emplace_back(DuckToSubstraitType(quantile_list.type()));
				} else if (!qbind->quantiles.empty()) {
					auto s_arg = smeas->add_arguments();
					TransformConstant(qbind->quantiles[0].val, *s_arg->mutable_value());
					args_types.emplace_back(DuckToSubstraitType(qbind->quantiles[0].val.type()));
				}
				// A descending WITHIN GROUP order (percentile_disc(q) WITHIN GROUP (ORDER BY x
				// DESC)) lives in QuantileBindData.desc, not in order_bys. Re-emit it as a DESC
				// sort on the value column so the consumer rebinds the same orientation; without
				// it the round-trip computes the ascending quantile (e.g. 25 instead of 75).
				if (qbind->desc && !daexpr.children.empty()) {
					auto sortf = smeas->add_sorts();
					TransformExpr(*daexpr.children[0], *sortf->mutable_expr());
					sortf->set_direction(
					    substrait::SortField_SortDirection::SortField_SortDirection_SORT_DIRECTION_DESC_NULLS_LAST);
				}
			}
		}
		smeas->set_function_reference(RegisterFunction(RemapFunctionName(daexpr.function.name), args_types));
		if (daexpr.aggr_type == AggregateType::DISTINCT) {
			smeas->set_invocation(substrait::AggregateFunction_AggregationInvocation_AGGREGATION_INVOCATION_DISTINCT);
		}
		// Preserve an aggregate FILTER (WHERE ...) clause; the Measure carries its own
		// filter expression, distinct from the aggregate function itself.
		if (daexpr.filter) {
			TransformExpr(*daexpr.filter, *smeasure->mutable_filter());
		}
		// Preserve an aggregate ORDER BY (e.g. string_agg(x ORDER BY y)); without it the
		// aggregate sees rows in an arbitrary order and produces a different result.
		if (daexpr.order_bys) {
			for (auto &order_node : daexpr.order_bys->orders) {
				TransformOrder(order_node, *smeas->add_sorts());
			}
		}
	}
	
	// Transform GROUPING() function calls
	// Each grouping function is represented as an aggregate function measure
	// that takes field references to the grouping columns it references
	for (auto &grouping_func : daggr.grouping_functions) {
		auto smeas = saggr->add_measures()->mutable_measure();
		
		// Build argument types - each argument is a reference to a grouping column
		vector<::substrait::Type> args_types;
		for (auto &group_idx : grouping_func) {
			// Each argument is a field reference to a grouping expression
			if (group_idx >= daggr.groups.size()) {
				throw InternalException("Grouping index out of bounds");
			}
			auto s_arg = smeas->add_arguments();
			auto field_ref = s_arg->mutable_value();
			CreateFieldRef(field_ref, group_idx);
			
			// Get the type of the grouping column
			args_types.emplace_back(DuckToSubstraitType(daggr.groups[group_idx]->return_type));
		}
		
		// Register the "grouping" function as an aggregate function
		smeas->set_function_reference(RegisterFunction("grouping", args_types));
		
		// GROUPING() returns BIGINT in DuckDB
		*smeas->mutable_output_type() = DuckToSubstraitType(LogicalType::BIGINT);
	}
	
	return res;
}

substrait::Rel *DuckDBToSubstrait::TransformWindow(LogicalOperator &dop) {
	auto &dwindow = dop.Cast<LogicalWindow>();
	
	// Group window expressions by their partition and order specifications
	// Key: hash of partition expressions + order expressions
	// Value: vector of indices into dwindow.expressions
	struct WindowSpec {
		vector<unique_ptr<Expression>> partitions;
		vector<BoundOrderByNode> orders;
		vector<idx_t> expression_indices;
		
		// Helper to create a signature for comparison
		string GetSignature() const {
			string sig = "P:";
			for (auto &part : partitions) {
				sig += part->ToString() + ";";
			}
			sig += "O:";
			for (auto &order : orders) {
				sig += order.expression->ToString() + ":" +
				       (order.type == OrderType::ASCENDING ? "ASC" : "DESC") + ";";
			}
			return sig;
		}
	};
	
	vector<WindowSpec> window_specs;
	
	// Group expressions by their window specifications
	for (idx_t i = 0; i < dwindow.expressions.size(); i++) {
		auto &dexpr = dwindow.expressions[i];
		if (dexpr->GetExpressionClass() != ExpressionClass::BOUND_WINDOW) {
			throw NotImplementedException("Only window expressions are supported in window operator");
		}
		
		auto &dwin_expr = dexpr->Cast<BoundWindowExpression>();
		
		// Create a spec for this expression
		WindowSpec current_spec;
		for (auto &part : dwin_expr.partitions) {
			current_spec.partitions.push_back(part->Copy());
		}
		for (auto &order : dwin_expr.orders) {
			current_spec.orders.push_back(order.Copy());
		}
		
		// Find if we already have this spec
		bool found = false;
		for (auto &spec : window_specs) {
			if (spec.GetSignature() == current_spec.GetSignature()) {
				spec.expression_indices.push_back(i);
				found = true;
				break;
			}
		}
		
		if (!found) {
			current_spec.expression_indices.push_back(i);
			window_specs.push_back(std::move(current_spec));
		}
	}
	
	// Now create chained window relations, one for each unique spec
	substrait::Rel *current_input = TransformOp(*dop.children[0]);
	
	for (auto &spec : window_specs) {
		auto res = make_uniq<substrait::Rel>();
		auto swindow = res->mutable_window();
		
		// Set the input (either the original input or the previous window relation)
		swindow->set_allocated_input(current_input);
		
		// Set partition expressions at relation level
		for (auto &dpart : spec.partitions) {
			TransformExpr(*dpart, *swindow->add_partition_expressions());
		}
		
		// Set sort specifications at relation level
		for (auto &dorder : spec.orders) {
			TransformOrder(dorder, *swindow->add_sorts());
		}
		
		// substrait's WindowFunction has no GROUPS frame mode, no frame EXCLUDE clause, and no
		// FILTER. Carry them per window function (a [code, filter] pair per function) so the
		// consumer can reconstruct them; otherwise GROUPS silently degrades to ROWS, and EXCLUDE
		// and FILTER are dropped - all producing wrong results (cache poison).
		substrait::Expression_Nested_Struct frame_hint;
		frame_hint.add_fields()->mutable_literal()->set_string("window_frame");
		bool emit_frame_hint = false;
		// Process each window function expression in this group
		for (auto expr_idx : spec.expression_indices) {
			auto &dexpr = dwindow.expressions[expr_idx];
			auto &dwin_expr = dexpr->Cast<BoundWindowExpression>();
		auto swin_func = swindow->add_window_functions();
		
		// Set output type
		*swin_func->mutable_output_type() = DuckToSubstraitType(dwin_expr.return_type);
		
		// Determine function name and add arguments
		string function_name;
		vector<::substrait::Type> args_types;
		
		if (dwin_expr.type == ExpressionType::WINDOW_AGGREGATE) {
			// This is an aggregate function used as a window function
			if (!dwin_expr.aggregate) {
				throw InternalException("Window aggregate expression missing aggregate function");
			}
			function_name = dwin_expr.aggregate->name;
			
			// Handle DISTINCT aggregates
			if (dwin_expr.distinct) {
				swin_func->set_invocation(substrait::AggregateFunction_AggregationInvocation_AGGREGATION_INVOCATION_DISTINCT);
			}
		} else {
			// This is a window-specific function (ROW_NUMBER, RANK, DENSE_RANK, etc.)
			switch (dwin_expr.type) {
			case ExpressionType::WINDOW_ROW_NUMBER:
				function_name = "row_number";
				break;
			case ExpressionType::WINDOW_RANK:
				function_name = "rank";
				break;
			case ExpressionType::WINDOW_RANK_DENSE:
				function_name = "dense_rank";
				break;
			case ExpressionType::WINDOW_PERCENT_RANK:
				function_name = "percent_rank";
				break;
			case ExpressionType::WINDOW_CUME_DIST:
				function_name = "cume_dist";
				break;
			case ExpressionType::WINDOW_NTILE:
				function_name = "ntile";
				break;
			case ExpressionType::WINDOW_LAG:
				function_name = "lag";
				break;
			case ExpressionType::WINDOW_LEAD:
				function_name = "lead";
				break;
			case ExpressionType::WINDOW_FIRST_VALUE:
				function_name = "first_value";
				break;
			case ExpressionType::WINDOW_LAST_VALUE:
				function_name = "last_value";
				break;
			case ExpressionType::WINDOW_NTH_VALUE:
				function_name = "nth_value";
				break;
			case ExpressionType::WINDOW_FILL:
				function_name = "fill";
				break;
			default:
				throw NotImplementedException("Unsupported window function type: " + ExpressionTypeToString(dwin_expr.type));
			}
		}
		
		// Add function arguments
		for (auto &darg : dwin_expr.children) {
			auto s_arg = swin_func->add_arguments();
			args_types.emplace_back(DuckToSubstraitType(darg->return_type));
			TransformExpr(*darg, *s_arg->mutable_value());
		}
		
		// Add offset and default for LAG/LEAD
		if (dwin_expr.offset_expr) {
			auto s_arg = swin_func->add_arguments();
			args_types.emplace_back(DuckToSubstraitType(dwin_expr.offset_expr->return_type));
			TransformExpr(*dwin_expr.offset_expr, *s_arg->mutable_value());
		}
		if (dwin_expr.default_expr) {
			auto s_arg = swin_func->add_arguments();
			args_types.emplace_back(DuckToSubstraitType(dwin_expr.default_expr->return_type));
			TransformExpr(*dwin_expr.default_expr, *s_arg->mutable_value());
		}
		
		swin_func->set_function_reference(RegisterFunction(RemapFunctionName(function_name), args_types));
		
		// Set window frame bounds
		// Determine frame type (ROWS, RANGE, or GROUPS)
		substrait::Expression_WindowFunction_BoundsType bounds_type;
		
		switch (dwin_expr.start) {
		case WindowBoundary::CURRENT_ROW_ROWS:
		case WindowBoundary::EXPR_PRECEDING_ROWS:
		case WindowBoundary::EXPR_FOLLOWING_ROWS:
			bounds_type = substrait::Expression_WindowFunction_BoundsType_BOUNDS_TYPE_ROWS;
			break;
		case WindowBoundary::CURRENT_ROW_GROUPS:
		case WindowBoundary::EXPR_PRECEDING_GROUPS:
		case WindowBoundary::EXPR_FOLLOWING_GROUPS:
			// GROUPS is not supported in this version of Substrait, treat as ROWS
			bounds_type = substrait::Expression_WindowFunction_BoundsType_BOUNDS_TYPE_ROWS;
			break;
		case WindowBoundary::CURRENT_ROW_RANGE:
		case WindowBoundary::EXPR_PRECEDING_RANGE:
		case WindowBoundary::EXPR_FOLLOWING_RANGE:
			bounds_type = substrait::Expression_WindowFunction_BoundsType_BOUNDS_TYPE_RANGE;
			break;
		default:
			// Check end boundary
			switch (dwin_expr.end) {
			case WindowBoundary::CURRENT_ROW_ROWS:
			case WindowBoundary::EXPR_PRECEDING_ROWS:
			case WindowBoundary::EXPR_FOLLOWING_ROWS:
				bounds_type = substrait::Expression_WindowFunction_BoundsType_BOUNDS_TYPE_ROWS;
				break;
			case WindowBoundary::CURRENT_ROW_GROUPS:
			case WindowBoundary::EXPR_PRECEDING_GROUPS:
			case WindowBoundary::EXPR_FOLLOWING_GROUPS:
				// GROUPS is not supported in this version of Substrait, treat as ROWS
				bounds_type = substrait::Expression_WindowFunction_BoundsType_BOUNDS_TYPE_ROWS;
				break;
			default:
				// Default to RANGE
				bounds_type = substrait::Expression_WindowFunction_BoundsType_BOUNDS_TYPE_RANGE;
				break;
			}
			break;
		}
		
		swin_func->set_bounds_type(bounds_type);
		
		// Fold a window-bound offset expression to a constant int64 offset.
		// ROWS/GROUPS bounds carry the offset directly (possibly cast-wrapped), so a scalar
		// fold recovers it. RANGE bounds are rewritten at bind time to `order_expr +/- offset`
		// (children[1] is the offset), so the order column itself is not foldable; we fold the
		// offset operand instead. The original (pre-rewrite) constant is what the consumer needs,
		// since it reconstructs a parser-level RANGE bound that the binder re-expands.
		std::function<bool(const Expression &, int64_t &)> FoldWindowOffset =
		    [this, &FoldWindowOffset](const Expression &expr, int64_t &result) -> bool {
			Value v;
			// Only fold expressions with no column refs (IsFoldable); evaluating a column
			// reference against an empty chunk would crash rather than fail cleanly.
			if (expr.IsFoldable() && ExpressionExecutor::TryEvaluateScalar(context, expr, v) && !v.IsNull()) {
				// Substrait window offsets are int64. Only integral offsets are representable;
				// INTERVAL/DECIMAL/FLOAT RANGE offsets would lose precision, so reject them
				// cleanly rather than silently truncating (which would poison the round-trip).
				if (!v.type().IsIntegral()) {
					return false;
				}
				Value casted;
				if (v.DefaultTryCastAs(LogicalType(LogicalType::BIGINT), casted, nullptr) && !casted.IsNull()) {
					result = casted.GetValue<int64_t>();
					return true;
				}
				return false;
			}
			// RANGE rewrite: a binary function whose offset operand folds to a constant.
			if (expr.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
				auto &func = expr.Cast<BoundFunctionExpression>();
				if (func.children.size() == 2) {
					return FoldWindowOffset(*func.children[1], result);
				}
			}
			return false;
		};
		// Like FoldWindowOffset but keeps the offset's native Value (any type). RANGE offsets can
		// be non-integral (e.g. INTERVAL on a date order column); those can't fit substrait's int64
		// Bound.offset, so they are carried out-of-band in the frame hint instead.
		std::function<bool(const Expression &, Value &)> FoldWindowOffsetValue =
		    [this, &FoldWindowOffsetValue](const Expression &expr, Value &result) -> bool {
			if (expr.IsFoldable()) {
				Value v;
				if (ExpressionExecutor::TryEvaluateScalar(context, expr, v) && !v.IsNull()) {
					result = v;
					return true;
				}
				return false;
			}
			if (expr.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
				auto &func = expr.Cast<BoundFunctionExpression>();
				if (func.children.size() == 2) {
					return FoldWindowOffsetValue(*func.children[1], result);
				}
			}
			return false;
		};
		// Helper function to transform window boundaries. RANGE preceding/following only set the
		// bound shape here (offset 0); their real offset value is emitted to the frame hint below.
		auto TransformWindowBoundary = [&FoldWindowOffset](WindowBoundary boundary_type,
		                                   const unique_ptr<Expression>& boundary_expr,
		                                   substrait::Expression_WindowFunction_Bound* bound,
		                                   bool is_start_bound) {
			switch (boundary_type) {
			case WindowBoundary::UNBOUNDED_PRECEDING:
			case WindowBoundary::UNBOUNDED_FOLLOWING:
				bound->mutable_unbounded();
				break;
			case WindowBoundary::CURRENT_ROW_ROWS:
			case WindowBoundary::CURRENT_ROW_RANGE:
			case WindowBoundary::CURRENT_ROW_GROUPS:
				bound->mutable_current_row();
				break;
			case WindowBoundary::EXPR_PRECEDING_RANGE:
				bound->mutable_preceding()->set_offset(0);
				break;
			case WindowBoundary::EXPR_PRECEDING_ROWS:
			case WindowBoundary::EXPR_PRECEDING_GROUPS:
				if (boundary_expr) {
					int64_t offset;
					if (FoldWindowOffset(*boundary_expr, offset)) {
						bound->mutable_preceding()->set_offset(offset);
					} else {
						throw NotImplementedException("Only constant offsets are supported for window bounds");
					}
				} else {
					throw InternalException("Window boundary expression missing for PRECEDING");
				}
				break;
			case WindowBoundary::EXPR_FOLLOWING_RANGE:
				bound->mutable_following()->set_offset(0);
				break;
			case WindowBoundary::EXPR_FOLLOWING_ROWS:
			case WindowBoundary::EXPR_FOLLOWING_GROUPS:
				if (boundary_expr) {
					int64_t offset;
					if (FoldWindowOffset(*boundary_expr, offset)) {
						bound->mutable_following()->set_offset(offset);
					} else {
						throw NotImplementedException("Only constant offsets are supported for window bounds");
					}
				} else {
					throw InternalException("Window boundary expression missing for FOLLOWING");
				}
				break;
			default:
				// Default to UNBOUNDED PRECEDING for start, CURRENT ROW for end
				if (is_start_bound) {
					bound->mutable_unbounded();
				} else {
					bound->mutable_current_row();
				}
				break;
			}
		};
		
		// Transform start bound
		auto lower_bound = swin_func->mutable_lower_bound();
		TransformWindowBoundary(dwin_expr.start, dwin_expr.start_expr, lower_bound, true);
		
		// Transform end bound
		auto upper_bound = swin_func->mutable_upper_bound();
		TransformWindowBoundary(dwin_expr.end, dwin_expr.end_expr, upper_bound, false);

		// Record GROUPS-ness + EXCLUDE + IGNORE NULLS for this function (bit 0 = GROUPS frame,
		// bits 1-2 = WindowExcludeMode, bit 3 = IGNORE NULLS). substrait's bounds_type only has
		// ROWS/RANGE and no exclude / null-handling, so a GROUPS frame is emitted as ROWS above
		// and all three are corrected on the consumer side.
		auto is_groups = [](WindowBoundary b) {
			return b == WindowBoundary::CURRENT_ROW_GROUPS || b == WindowBoundary::EXPR_PRECEDING_GROUPS ||
			       b == WindowBoundary::EXPR_FOLLOWING_GROUPS;
		};
		int32_t code = (is_groups(dwin_expr.start) || is_groups(dwin_expr.end)) ? 1 : 0;
		code |= (static_cast<int32_t>(dwin_expr.exclude_clause) & 0x3) << 1;
		code |= (dwin_expr.ignore_nulls ? 1 : 0) << 3;
		frame_hint.add_fields()->mutable_literal()->set_i32(code);
		auto filter_field = frame_hint.add_fields();
		if (dwin_expr.filter_expr) {
			TransformExpr(*dwin_expr.filter_expr, *filter_field);
		} else {
			filter_field->mutable_literal()->mutable_null()->mutable_bool_();
		}
		// RANGE bound offsets (possibly non-integral, e.g. INTERVAL) carried out-of-band: a literal
		// for a *_RANGE preceding/following bound, a null literal otherwise. The consumer rebuilds
		// the RANGE bound's start_expr/end_expr from these instead of the int64 Bound.offset.
		auto emit_range_offset = [&](WindowBoundary b, const unique_ptr<Expression> &off_expr) {
			auto field = frame_hint.add_fields();
			bool is_range = (b == WindowBoundary::EXPR_PRECEDING_RANGE || b == WindowBoundary::EXPR_FOLLOWING_RANGE);
			Value v;
			if (is_range && off_expr && FoldWindowOffsetValue(*off_expr, v)) {
				TransformConstant(v, *field);
				emit_frame_hint = true;
			} else if (is_range) {
				throw NotImplementedException("Only constant offsets are supported for window bounds");
			} else {
				field->mutable_literal()->mutable_null()->mutable_bool_();
			}
		};
		emit_range_offset(dwin_expr.start, dwin_expr.start_expr);
		emit_range_offset(dwin_expr.end, dwin_expr.end_expr);
		emit_frame_hint |= (code != 0 || dwin_expr.filter_expr != nullptr);
		}

		if (emit_frame_hint) {
			swindow->mutable_common()->mutable_advanced_extension()->mutable_enhancement()->PackFrom(frame_hint);
		}

		// Update current_input to chain the next window relation
		current_input = res.release();
	}
	
	// Return the last window relation in the chain
	return current_input;
}

int32_t GetTimestampPrecision(LogicalTypeId type) {
	switch (type) {
	case LogicalTypeId::TIMESTAMP_SEC:
		return 0;
	case LogicalTypeId::TIMESTAMP_MS:
		return 3;
	case LogicalTypeId::TIMESTAMP:
		return 6;
	case LogicalTypeId::TIMESTAMP_NS:
		return 9;
	default:
		throw InternalException("Only timestamp values can have a timestamp precision");
	}
}

substrait::Type DuckDBToSubstrait::DuckToSubstraitType(const LogicalType &type, BaseStatistics *column_statistics,
                                                       bool not_null, bool preserve_named_struct) {
	substrait::Type s_type;
	substrait::Type_Nullability type_nullability;
	if (not_null) {
		type_nullability = substrait::Type_Nullability::Type_Nullability_NULLABILITY_REQUIRED;
	} else {
		type_nullability = substrait::Type_Nullability::Type_Nullability_NULLABILITY_NULLABLE;
	}
	switch (type.id()) {
	case LogicalTypeId::BOOLEAN: {
		auto bool_type = new substrait::Type_Boolean;
		bool_type->set_nullability(type_nullability);
		s_type.set_allocated_bool_(bool_type);
		return s_type;
	}
	case LogicalTypeId::SQLNULL: {
		// The untyped SQL NULL has no substrait equivalent; it only ever holds NULL, and
		// DuckDB itself widens it to INTEGER. Map it to a (nullable) i32.
		auto integral_type = new substrait::Type_I32;
		integral_type->set_nullability(substrait::Type_Nullability::Type_Nullability_NULLABILITY_NULLABLE);
		s_type.set_allocated_i32(integral_type);
		return s_type;
	}

	case LogicalTypeId::TINYINT: {
		auto integral_type = new substrait::Type_I8;
		integral_type->set_nullability(type_nullability);
		s_type.set_allocated_i8(integral_type);
		return s_type;
	}
		// Substrait ppl think unsigned types are not common, so we have to upcast
		// these beauties Which completely borks the optimization they are created
		// for
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::SMALLINT: {
		auto integral_type = new substrait::Type_I16;
		integral_type->set_nullability(type_nullability);
		s_type.set_allocated_i16(integral_type);
		return s_type;
	}
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::INTEGER: {
		auto integral_type = new substrait::Type_I32;
		integral_type->set_nullability(type_nullability);
		s_type.set_allocated_i32(integral_type);
		return s_type;
	}
	case LogicalTypeId::UINTEGER:
	case LogicalTypeId::BIGINT: {
		auto integral_type = new substrait::Type_I64;
		integral_type->set_nullability(type_nullability);
		s_type.set_allocated_i64(integral_type);
		return s_type;
	}
	case LogicalTypeId::UBIGINT:
	case LogicalTypeId::HUGEINT: {
		// FIXME: Support for hugeint types?
		auto s_decimal = new substrait::Type_Decimal();
		s_decimal->set_scale(0);
		s_decimal->set_precision(38);
		s_decimal->set_nullability(type_nullability);
		s_type.set_allocated_decimal(s_decimal);
		return s_type;
	}
	case LogicalTypeId::DATE: {
		auto date_type = new substrait::Type_Date;
		date_type->set_nullability(type_nullability);
		s_type.set_allocated_date(date_type);
		return s_type;
	}
	case LogicalTypeId::TIME_TZ:
	case LogicalTypeId::TIME: {
		auto time_type = new substrait::Type_PrecisionTimestamp;
		time_type->set_precision(6); // microseconds
		time_type->set_nullability(type_nullability);
		s_type.set_allocated_precision_timestamp(time_type);
		return s_type;
	}
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_MS:
	case LogicalTypeId::TIMESTAMP_NS:
	case LogicalTypeId::TIMESTAMP_SEC: {
		auto timestamp_type = new substrait::Type_PrecisionTimestamp;
		timestamp_type->set_precision(GetTimestampPrecision(type.id()));
		timestamp_type->set_nullability(type_nullability);
		s_type.set_allocated_precision_timestamp(timestamp_type);
		return s_type;
	}
	case LogicalTypeId::TIMESTAMP_TZ: {
		auto timestamp_type = new substrait::Type_PrecisionTimestampTZ;
		// Timestamp tz is always 'us'
		timestamp_type->set_precision(6);
		timestamp_type->set_nullability(type_nullability);
		s_type.set_allocated_precision_timestamp_tz(timestamp_type);
		return s_type;
	}
	case LogicalTypeId::INTERVAL: {
		auto interval_type = new substrait::Type_IntervalDay();
		interval_type->set_nullability(type_nullability);
		s_type.set_allocated_interval_day(interval_type);
		return s_type;
	}
	case LogicalTypeId::FLOAT: {
		auto float_type = new substrait::Type_FP32;
		float_type->set_nullability(type_nullability);
		s_type.set_allocated_fp32(float_type);
		return s_type;
	}
	case LogicalTypeId::DOUBLE: {
		auto double_type = new substrait::Type_FP64;
		double_type->set_nullability(type_nullability);
		s_type.set_allocated_fp64(double_type);
		return s_type;
	}
	case LogicalTypeId::DECIMAL: {
		auto decimal_type = new substrait::Type_Decimal;
		decimal_type->set_nullability(type_nullability);
		decimal_type->set_precision(DecimalType::GetWidth(type));
		decimal_type->set_scale(DecimalType::GetScale(type));
		s_type.set_allocated_decimal(decimal_type);
		return s_type;
	}
	case LogicalTypeId::VARCHAR: {
		auto string_type = new substrait::Type_String;
		string_type->set_nullability(type_nullability);
		s_type.set_allocated_string(string_type);
		return s_type;
	}
	case LogicalTypeId::BLOB: {
		auto binary_type = new substrait::Type_Binary;
		binary_type->set_nullability(type_nullability);
		s_type.set_allocated_binary(binary_type);
		return s_type;
	}
	case LogicalTypeId::UUID: {
		auto uuid_type = new substrait::Type_UUID;
		uuid_type->set_nullability(type_nullability);
		s_type.set_allocated_uuid(uuid_type);
		return s_type;
	}
	case LogicalTypeId::ENUM: {
		// Carry the enum definition (ENUM('a','b',...)) as an extension type so the consumer can
		// rebuild it via the SQL parser; without a registered type_reference the consumer hits
		// "Unknown user-defined type reference".
		auto enum_type = new substrait::Type_UserDefined;
		enum_type->set_nullability(type_nullability);
		enum_type->set_type_reference(RegisterType(type.ToString()));
		s_type.set_allocated_user_defined(enum_type);
		return s_type;
	}
	case LogicalTypeId::STRUCT: {
		if (preserve_named_struct && !StructType::IsUnnamed(type)) {
			// Substrait's Type.Struct is positional and carries no field names, so a named
			// struct used as a cast target or expression output type would round-trip to an
			// unnamed STRUCT(f0, f1, ...) and break name-based casts / struct_extract. Emit
			// named structs as an extension (user-defined) type carrying the full DuckDB type
			// string (with names), which the consumer reconstructs via the SQL type parser.
			// Table read schemas pass preserve_named_struct=false: there the field names travel
			// out-of-band in the NamedStruct's flattened names, so the positional form is kept.
			auto user_defined = new substrait::Type_UserDefined;
			user_defined->set_nullability(type_nullability);
			user_defined->set_type_reference(RegisterType(type.ToString()));
			s_type.set_allocated_user_defined(user_defined);
			return s_type;
		}
		auto struct_type = new substrait::Type_Struct;
		struct_type->set_nullability(type_nullability);
		// ok lets get the children of our struct
		auto children = StructType::GetChildTypes(type);
		for (auto &child : children) {
			auto new_type = struct_type->add_types();
			*new_type = DuckToSubstraitType(child.second, column_statistics, not_null, preserve_named_struct);
		}
		s_type.set_allocated_struct_(struct_type);
		return s_type;
	}
	case LogicalTypeId::MAP: {
		auto map_type = new substrait::Type_Map;
		map_type->set_nullability(type_nullability);

		auto key_type = MapType::KeyType(type);
		auto value_type = MapType::ValueType(type);

		auto key = new substrait::Type();
		*key = DuckToSubstraitType(key_type, column_statistics, not_null);
		map_type->set_allocated_key(key);

		auto value = new substrait::Type();
		*value = DuckToSubstraitType(value_type, column_statistics, not_null);
		map_type->set_allocated_value(value);

		s_type.set_allocated_map(map_type);
		return s_type;
	}
	case LogicalTypeId::LIST: {
		auto list_type = new substrait::Type_List;
		list_type->set_nullability(type_nullability);

		auto child_type = ListType::GetChildType(type);

		auto element_type = new substrait::Type();
		*element_type = DuckToSubstraitType(child_type, column_statistics, not_null);
		list_type->set_allocated_type(element_type);

		s_type.set_allocated_list(list_type);
		return s_type;
	}
	case LogicalTypeId::ARRAY: {
		// Substrait has no fixed-size array type; represent it as a list of the element
		// type (matching how ARRAY constant values are emitted as nested lists).
		auto list_type = new substrait::Type_List;
		list_type->set_nullability(type_nullability);

		auto element_type = new substrait::Type();
		*element_type = DuckToSubstraitType(ArrayType::GetChildType(type), column_statistics, not_null);
		list_type->set_allocated_type(element_type);

		s_type.set_allocated_list(list_type);
		return s_type;
	}
	default: {
		// Types with no native substrait representation (BIT, UNION, UHUGEINT, BIGNUM,
		// VARIANT, ...): emit an extension (user-defined) type carrying the DuckDB type
		// string, which the consumer reconstructs via ParseLogicalType.
		auto user_defined = new substrait::Type_UserDefined;
		user_defined->set_nullability(type_nullability);
		user_defined->set_type_reference(RegisterType(type.ToString()));
		s_type.set_allocated_user_defined(user_defined);
		return s_type;
	}
	}
}

set<idx_t> GetNotNullConstraintCol(const TableCatalogEntry &tbl) {
	set<idx_t> not_null;
	for (auto &constraint : tbl.GetConstraints()) {
		if (constraint->type == ConstraintType::NOT_NULL) {
			auto &not_null_constrait = constraint->Cast<NotNullConstraint>();
			not_null.insert(not_null_constrait.index.index);
		}
	}
	return not_null;
}

void DuckDBToSubstrait::TransformTableScanToSubstrait(LogicalGet &dget, substrait::ReadRel *sget,
                                                      BindInfo &bind_info) {
	// The concrete bind_data type depends on the scan function. The built-in DuckDB table
	// scan uses TableScanBindData, but other scan providers (e.g. DuckLake) report
	// ScanType::TABLE while using their own bind_data. Resolve the table through the
	// BindInfo, which always carries the TableCatalogEntry for table scans, instead of
	// blindly casting bind_data.
	if (!bind_info.table) {
		throw NotImplementedException("This Table Scan Type is not yet supported by the to_substrait function "
		                              "because it does not expose an associated table");
	}
	auto &table = *bind_info.table;
	// Emit a fully-qualified name (catalog, schema, table) so the plan can round-trip
	// scans of tables that live outside the default catalog/schema (e.g. attached
	// catalogs such as DuckLake). The consumer accepts 1-, 2-, or 3-element names.
	auto named_table = sget->mutable_named_table();
	named_table->add_names(table.schema.catalog.GetName());
	named_table->add_names(table.schema.name);
	named_table->add_names(table.name);
	auto base_schema = new substrait::NamedStruct();
	auto type_info = new substrait::Type_Struct();
	type_info->set_nullability(substrait::Type_Nullability_NULLABILITY_REQUIRED);
	auto not_null_constraint = GetNotNullConstraintCol(table);
	for (idx_t i = 0; i < dget.names.size(); i++) {
		auto cur_type = dget.returned_types[i];
		base_schema->add_names(dget.names[i]);
		auto depth_names = DepthFirstNames(cur_type);
		for (auto &name : depth_names) {
			base_schema->add_names(name);
		}
		unique_ptr<BaseStatistics> column_statistics;
		if (dget.function.statistics) {
			column_statistics = dget.function.statistics(context, dget.bind_data.get(), i);
		}
		bool not_null = not_null_constraint.find(i) != not_null_constraint.end();
		auto new_type = type_info->add_types();
		// Keep the read schema's struct columns in substrait's positional NamedStruct form;
		// their field names are carried out-of-band in base_schema->names (DepthFirstNames).
		*new_type = DuckToSubstraitType(cur_type, column_statistics.get(), not_null, /*preserve_named_struct=*/false);
	}
	base_schema->set_allocated_struct_(type_info);
	sget->set_allocated_base_schema(base_schema);
}

void DuckDBToSubstrait::TransformParquetScanToSubstrait(LogicalGet &dget, substrait::ReadRel *sget, BindInfo &bind_info,
                                                        const FunctionData &bind_data) {
	auto files_path = bind_info.GetOptionList<string>("file_path");
	for (auto &file_path : files_path) {
		auto parquet_item = sget->mutable_local_files()->add_items();
		// FIXME: should this be uri or file ogw
		auto *path = new string();
		*path = file_path;
		parquet_item->set_allocated_uri_file(path);
		parquet_item->mutable_parquet();
	}

	auto base_schema = new substrait::NamedStruct();
	auto type_info = new substrait::Type_Struct();
	type_info->set_nullability(substrait::Type_Nullability_NULLABILITY_REQUIRED);
	for (idx_t i = 0; i < dget.names.size(); i++) {
		auto cur_type = dget.returned_types[i];
		base_schema->add_names(dget.names[i]);
		auto depth_names = DepthFirstNames(cur_type);
		for (auto &name : depth_names) {
			base_schema->add_names(name);
		}
		auto column_statistics = dget.function.statistics(context, &bind_data, i);
		auto new_type = type_info->add_types();
		*new_type = DuckToSubstraitType(cur_type, column_statistics.get(), false, /*preserve_named_struct=*/false);
	}
	base_schema->set_allocated_struct_(type_info);
	sget->set_allocated_base_schema(base_schema);
}

substrait::Rel *DuckDBToSubstrait::TransformColumnDataGet(LogicalOperator &dop) {
	// CHUNK_GET scans a materialized result (e.g. the column metadata DESCRIBE computes at bind
	// time). The rows are constants, so emit them as a virtual table of literal expression rows
	// that the consumer rebuilds into a ValueRelation.
	auto &cdg = dop.Cast<LogicalColumnDataGet>();
	auto rel = new substrait::Rel();
	auto virtual_table = rel->mutable_read()->mutable_virtual_table();
	auto col_count = cdg.chunk_types.size();
	auto rows = cdg.collection->GetRows();
	for (idx_t r = 0; r < rows.size(); r++) {
		auto row = virtual_table->add_expressions();
		for (idx_t c = 0; c < col_count; c++) {
			TransformConstant(rows.GetValue(c, r), *row->add_fields());
		}
	}
	return rel;
}

substrait::Rel *DuckDBToSubstrait::TransformDummyScan() {
	// I just have to turn the dummy scan to emit one garbage row, the projection will take care of the rest
	auto get_rel = new substrait::Rel();
	auto sget = get_rel->mutable_read();
	auto virtual_table = sget->mutable_virtual_table();

	// Add a dummy value to emit one row
	auto dummy_struct = virtual_table->add_values();
	dummy_struct->add_fields()->set_i32(42);
	return get_rel;
}

substrait::Rel *DuckDBToSubstrait::TransformEmptyResult(LogicalOperator &dop) {
	// Create an empty virtual table to represent an empty result
	// An empty virtual table (no rows) naturally represents an empty result
	auto get_rel = new substrait::Rel();
	auto sget = get_rel->mutable_read();
	sget->mutable_virtual_table();
	// Don't add any expressions - this creates an empty virtual table with no rows
	
	// Add base_schema to preserve the schema information
	auto &empty_result = dop.Cast<LogicalEmptyResult>();
	auto base_schema = new substrait::NamedStruct();
	auto type_info = new substrait::Type_Struct();
	type_info->set_nullability(substrait::Type_Nullability_NULLABILITY_REQUIRED);
	
	for (idx_t i = 0; i < empty_result.return_types.size(); i++) {
		auto cur_type = empty_result.return_types[i];
		// Use generic column names since LogicalEmptyResult doesn't have column names
		base_schema->add_names("col" + std::to_string(i));
		auto depth_names = DepthFirstNames(cur_type);
		for (auto &name : depth_names) {
			base_schema->add_names(name);
		}
		auto new_type = type_info->add_types();
		*new_type = DuckToSubstraitType(cur_type, nullptr, false, /*preserve_named_struct=*/false);
	}
	base_schema->set_allocated_struct_(type_info);
	sget->set_allocated_base_schema(base_schema);

	return get_rel;
}

void DuckDBToSubstrait::EmitGetProjection(LogicalGet &dget, substrait::ReadRel *sget, bool allow_rowid) {
	// A LogicalGet records the columns it actually outputs (projection pushdown). Parents
	// reference columns by position in that pushed-down output, so the consumer must restrict
	// and reorder the rebuilt scan's full native schema to match. Encode the kept native column
	// indices as a StructSelect mask.
	// A rowid column has no native field index. On a base table it is emitted as the sentinel -1
	// so the consumer can rebuild it as a `rowid` reference (substrait has no rowid concept); for
	// other scans (views, CSV, parquet, table functions) rowid is not a resolvable column, so it
	// is dropped as before (it only ever appears there as COUNT(*)'s internal scan column, which
	// counts rows fine without it).
	const int32_t ROWID_FIELD = -1;
	// Collect the output field for each scanned column in order (skipping unrepresentable rowids).
	vector<int32_t> fields;
	auto add_col = [&](const ColumnIndex &cid) {
		if (cid.IsRowIdColumn()) {
			if (allow_rowid) {
				fields.push_back(ROWID_FIELD);
			}
		} else {
			fields.push_back(static_cast<int32_t>(cid.GetPrimaryIndex()));
		}
	};
	auto &column_ids = dget.GetColumnIds();
	if (!dget.projection_ids.empty()) {
		for (auto col_idx : dget.projection_ids) {
			add_col(column_ids[col_idx]);
		}
	} else {
		for (auto &cid : column_ids) {
			add_col(cid);
		}
	}
	if (!fields.empty()) {
		auto projection = new substrait::Expression_MaskExpression();
		projection->set_maintain_singular_struct(true);
		auto select = new substrait::Expression_MaskExpression_StructSelect();
		for (auto field : fields) {
			select->add_struct_items()->set_field(field);
		}
		projection->set_allocated_select(select);
		sget->set_allocated_projection(projection);
	}
}

// Sentinel field marking the start of named (keyword) arguments in an extension-table encoding.
// Everything before it is a positional argument; after it, fields alternate (name, value).
static const char *kExtTableNamedParamsSentinel = "__substrait_named_params__";

void DuckDBToSubstrait::EmitExtensionTableScan(LogicalGet &dget, substrait::ReadRel *sget) {
	auto base_schema = new substrait::NamedStruct();
	auto type_info = new substrait::Type_Struct();
	type_info->set_nullability(substrait::Type_Nullability_NULLABILITY_REQUIRED);
	for (idx_t i = 0; i < dget.names.size(); i++) {
		base_schema->add_names(dget.names[i]);
		auto depth_names = DepthFirstNames(dget.returned_types[i]);
		for (auto &name : depth_names) {
			base_schema->add_names(name);
		}
		*type_info->add_types() = DuckToSubstraitType(dget.returned_types[i], nullptr, false, false);
	}
	base_schema->set_allocated_struct_(type_info);
	sget->set_allocated_base_schema(base_schema);

	substrait::Expression_Nested_Struct call;
	call.add_fields()->mutable_literal()->set_string(dget.function.name);
	for (auto &param : dget.parameters) {
		TransformConstant(param, *call.add_fields());
	}
	// Carry keyword arguments (e.g. read_csv's header=, delim=, columns=) so the rebuilt call
	// binds the same way; without them an EXTERNAL reader could re-detect a different schema.
	if (!dget.named_parameters.empty()) {
		call.add_fields()->mutable_literal()->set_string(kExtTableNamedParamsSentinel);
		for (auto &kv : dget.named_parameters) {
			call.add_fields()->mutable_literal()->set_string(kv.first);
			TransformConstant(kv.second, *call.add_fields());
		}
	}
	sget->mutable_extension_table()->mutable_detail()->PackFrom(call);
	// The function is rebuilt with its full native schema; emit the projection-pushdown mask
	// so the consumer restricts/reorders its columns to the set this Get actually output,
	// keeping positional references from parent Filter/Project relations valid.
	EmitGetProjection(dget, sget);
}

substrait::Rel *DuckDBToSubstrait::TransformGet(LogicalOperator &dop) {
	auto get_rel = new substrait::Rel();
	auto &dget = dop.Cast<LogicalGet>();

	if (!dget.function.get_bind_info) {
		// Table functions such as range()/generate_series() have no get_bind_info and no
		// native substrait representation. Encode them as an extension table.
		EmitExtensionTableScan(dget, get_rel->mutable_read());
		return get_rel;
	}
	auto bind_info = dget.function.get_bind_info(dget.bind_data.get());
	auto sget = get_rel->mutable_read();

	// EXTERNAL scans (read_csv/read_json/read_blob/...) are rebuilt by re-invoking the function,
	// which re-derives its own column layout. A pushed-down table filter is keyed by the GET's
	// projected column order, which won't line up with that fresh layout, so rather than risk a
	// silently-wrong result we only take this path when no filter was pushed down.
	if (bind_info.type != ScanType::TABLE && bind_info.type != ScanType::PARQUET) {
		if (!dget.table_filters.filters.empty()) {
			throw NotImplementedException("This Scan Type is not yet implement for the to_substrait function");
		}
		EmitExtensionTableScan(dget, sget);
		return get_rel;
	}

	if (!dget.table_filters.filters.empty()) {
		// Pushdown filter
		auto filter = CreateConjunction(dget.table_filters.filters,
		                                [&](const std::pair<const idx_t, unique_ptr<TableFilter>> &in) {
			                                auto col_idx = in.first;
			                                auto return_type = dget.returned_types[col_idx];
			                                auto &inside_filter = *in.second;
			                                return TransformFilter(col_idx, return_type, inside_filter, return_type);
		                                });
		sget->set_allocated_filter(filter);
	}

	// Add Table Schema
	switch (bind_info.type) {
	case ScanType::TABLE:
		// rowid resolves only on base tables, so the rowid sentinel is allowed here.
		EmitGetProjection(dget, sget, /*allow_rowid=*/true);
		TransformTableScanToSubstrait(dget, sget, bind_info);
		break;
	case ScanType::PARQUET:
		EmitGetProjection(dget, sget);
		TransformParquetScanToSubstrait(dget, sget, bind_info, *dget.bind_data);
		break;
	default:
		throw NotImplementedException("This Scan Type is not yet implement for the to_substrait function");
	}

	return get_rel;
}

substrait::Rel *DuckDBToSubstrait::TransformExpressionGet(LogicalOperator &dop) {
	auto get_rel = new substrait::Rel();
	auto &dget = dop.Cast<LogicalExpressionGet>();

	auto sget = get_rel->mutable_read();
	auto virtual_table = sget->mutable_virtual_table();

	for (auto &row : dget.expressions) {
		auto row_item = virtual_table->add_expressions();
		for (auto &expr : row) {
			auto s_expr = new substrait::Expression();
			TransformExpr(*expr, *s_expr);
			*row_item->add_fields() = *s_expr;
			delete s_expr;
		}
	}
	return get_rel;
}

substrait::Rel *DuckDBToSubstrait::TransformCrossProduct(LogicalOperator &dop) {
	auto rel = new substrait::Rel();
	auto sub_cross_prod = rel->mutable_cross();
	auto &djoin = dop.Cast<LogicalCrossProduct>();
	sub_cross_prod->set_allocated_left(TransformOp(*dop.children[0]));
	sub_cross_prod->set_allocated_right(TransformOp(*dop.children[1]));
	auto bindings = djoin.GetColumnBindings();
	return rel;
}

substrait::Rel *DuckDBToSubstrait::TransformUnion(LogicalOperator &dop) {
	auto rel = new substrait::Rel();

	auto set_op = rel->mutable_set();
	auto &dunion = dop.Cast<LogicalSetOperation>();
	D_ASSERT(dunion.type == LogicalOperatorType::LOGICAL_UNION);

	// Preserve UNION vs UNION ALL: emitting UNION ALL for a distinct UNION would drop
	// the dedup, and emitting UNION (distinct) for a UNION ALL adds a needless blocking
	// dedup on consume.
	set_op->set_op(dunion.setop_all ? substrait::SetRel_SetOp::SetRel_SetOp_SET_OP_UNION_ALL
	                                 : substrait::SetRel_SetOp::SetRel_SetOp_SET_OP_UNION_DISTINCT);
	auto inputs = set_op->mutable_inputs();

	inputs->AddAllocated(TransformOp(*dop.children[0]));
	inputs->AddAllocated(TransformOp(*dop.children[1]));
	auto bindings = dunion.GetColumnBindings();
	return rel;
}

substrait::Rel *DuckDBToSubstrait::CreateSetOperation(LogicalOperator &child_op,
                                                       substrait::SetRel_SetOp set_op_type) {
	auto rel = make_uniq<substrait::Rel>();
	auto set_op = rel->mutable_set();
	set_op->set_op(set_op_type);
	auto &set_operation = child_op.Cast<LogicalSetOperation>();
	auto inputs = set_op->mutable_inputs();
	inputs->AddAllocated(TransformOp(*set_operation.children[0]));
	inputs->AddAllocated(TransformOp(*set_operation.children[1]));
	return rel.release();
}

substrait::Rel *DuckDBToSubstrait::TransformDistinct(LogicalOperator &dop) {
	D_ASSERT(dop.children.size() == 1);
	auto &child_op = dop.children[0];

	// Check if this is a DISTINCT used with set operations (EXCEPT/INTERSECT)
	// or a standalone DISTINCT operation
	switch (child_op->type) {
	case LogicalOperatorType::LOGICAL_EXCEPT:
		// DISTINCT with EXCEPT - use SetRel
		return CreateSetOperation(*child_op, substrait::SetRel_SetOp::SetRel_SetOp_SET_OP_MINUS_PRIMARY);
	case LogicalOperatorType::LOGICAL_INTERSECT:
		// DISTINCT with INTERSECT - use SetRel
		return CreateSetOperation(*child_op, substrait::SetRel_SetOp::SetRel_SetOp_SET_OP_INTERSECTION_PRIMARY);
	default: {
		// DISTINCT ON (targets) keeps one row per target group, chosen by an ORDER BY.
		// It cannot be represented as the group-by-all-columns aggregate used for a plain
		// DISTINCT without silently changing results, so reject it explicitly rather than
		// emit a plan that dedups on the wrong key.
		auto &ddistinct = dop.Cast<LogicalDistinct>();
		if (ddistinct.distinct_type == DistinctType::DISTINCT_ON) {
			// DISTINCT ON (targets) [ORDER BY ob] keeps one row per target group, chosen
			// by the ORDER BY. Substrait has no such operator, so rewrite it as:
			//   project(measures) over aggregate(group by targets,
			//                                     first(col_i ORDER BY ob) for each column)
			// first(col ORDER BY ob) per group yields the chosen row's value for col, and
			// the project drops the leading grouping-key columns to restore the original
			// output schema.
			auto &child = *child_op;
			idx_t n_cols = child.types.size();
			idx_t n_targets = ddistinct.distinct_targets.size();

			auto agg_rel = new substrait::Rel();
			auto saggr = agg_rel->mutable_aggregate();
			saggr->set_allocated_input(TransformOp(child));

			for (auto &target : ddistinct.distinct_targets) {
				TransformExpr(*target, *saggr->add_grouping_expressions());
			}
			auto sgrp = saggr->add_groupings();
			for (idx_t i = 0; i < n_targets; i++) {
				sgrp->add_expression_references(static_cast<uint32_t>(i));
			}

			for (idx_t i = 0; i < n_cols; i++) {
				auto smeas = saggr->add_measures()->mutable_measure();
				*smeas->mutable_output_type() = DuckToSubstraitType(child.types[i]);
				vector<::substrait::Type> arg_types;
				arg_types.emplace_back(DuckToSubstraitType(child.types[i]));
				CreateFieldRef(smeas->add_arguments()->mutable_value(), i);
				smeas->set_function_reference(RegisterFunction("first", arg_types));
				if (ddistinct.order_by) {
					for (auto &ob : ddistinct.order_by->orders) {
						TransformOrder(ob, *smeas->add_sorts());
					}
				}
			}

			// Project only the measure columns (skip the n_targets grouping-key columns).
			auto proj_rel = new substrait::Rel();
			auto sproj = proj_rel->mutable_project();
			sproj->set_allocated_input(agg_rel);
			idx_t agg_col_count = n_targets + n_cols;
			vector<int32_t> output_mapping;
			for (idx_t i = 0; i < n_cols; i++) {
				CreateFieldRef(sproj->add_expressions(), n_targets + i);
				output_mapping.push_back(static_cast<int32_t>(agg_col_count + i));
			}
			sproj->set_allocated_common(CreateOutputMapping(output_mapping));
			return proj_rel;
		}
		// Standalone DISTINCT operation - use AggregateRel with grouping but no measures
		// This handles cases like: SELECT DISTINCT col1, col2 FROM table
		auto rel = make_uniq<substrait::Rel>();
		auto saggr = rel->mutable_aggregate();
		
		// Set the input relation
		saggr->set_allocated_input(TransformOp(*child_op));
		
		// Get the column bindings from the DISTINCT operator
		auto bindings = dop.GetColumnBindings();
		
		// Add all columns as grouping expressions
		// In a standalone DISTINCT, all output columns become grouping keys
		for (idx_t i = 0; i < bindings.size(); i++) {
			auto grouping_expr = saggr->add_grouping_expressions();
			auto field_ref = grouping_expr->mutable_selection()->mutable_direct_reference()->mutable_struct_field();
			field_ref->set_field(i);
		}
		
		// Create a single grouping set with all columns
		auto sgrp = saggr->add_groupings();
		for (idx_t i = 0; i < bindings.size(); i++) {
			sgrp->add_expression_references(i);
		}
		
		// No measures needed for DISTINCT - it's just grouping
		return rel.release();
	}
	}
}

substrait::Rel *DuckDBToSubstrait::TransformExcept(LogicalOperator &dop) {
	auto rel = new substrait::Rel();
	auto set_op = rel->mutable_set();
	set_op->set_op(substrait::SetRel_SetOp::SetRel_SetOp_SET_OP_MINUS_PRIMARY);
	auto &set_operation = dop.Cast<LogicalSetOperation>();
	auto inputs = set_op->mutable_inputs();
	inputs->AddAllocated(TransformOp(*set_operation.children[0]));
	inputs->AddAllocated(TransformOp(*set_operation.children[1]));
	auto bindings = dop.GetColumnBindings();
	return rel;
}

substrait::Rel *DuckDBToSubstrait::TransformIntersect(LogicalOperator &dop) {
	auto rel = new substrait::Rel();
	auto set_op = rel->mutable_set();
	set_op->set_op(substrait::SetRel_SetOp::SetRel_SetOp_SET_OP_INTERSECTION_PRIMARY);
	auto &set_operation = dop.Cast<LogicalSetOperation>();
	auto inputs = set_op->mutable_inputs();
	inputs->AddAllocated(TransformOp(*set_operation.children[0]));
	inputs->AddAllocated(TransformOp(*set_operation.children[1]));
	auto bindings = dop.GetColumnBindings();
	return rel;
}

substrait::Rel *DuckDBToSubstrait::TransformCreateTable(LogicalOperator &dop) {
	auto rel = new substrait::Rel();
	auto &create_table = dop.Cast<LogicalCreateTable>();
	auto &create_info = create_table.info.get()->Base();
	if (create_table.children.size() != 1) {
		if (create_table.children.size() == 0) {
			throw NotImplementedException("Create table without children not implemented");
		}
		throw InternalException("Create table with more than one child is not supported");
	}

	auto schema = new substrait::NamedStruct();
	auto type_info = new substrait::Type_Struct();
	for (auto &name : create_info.columns.GetColumnNames()) {
		schema->add_names(name);
	}
	for (auto &col_type : create_info.columns.GetColumnTypes()) {
		auto s_type = DuckToSubstraitType(col_type, nullptr, false);
		*type_info->add_types() = s_type;
	}
	schema->set_allocated_struct_(type_info);

	// This is CreateTableAsSelect
	substrait::Rel *input = TransformOp(*create_table.children[0]);
	auto write = rel->mutable_write();
	write->set_allocated_table_schema(schema);
	write->set_allocated_input(input);
	write->set_op(substrait::WriteRel::WriteOp::WriteRel_WriteOp_WRITE_OP_CTAS);
	auto named_table = write->mutable_named_table();
	named_table->add_names(create_info.schema);
	named_table->add_names(create_info.table);

	return rel;
}

void DuckDBToSubstrait::SetTableSchema(const TableCatalogEntry &table, substrait::NamedStruct *schema) {
	for (auto &name : table.GetColumns().GetColumnNames()) {
		schema->add_names(name);
	}
	auto type_info = new substrait::Type_Struct();
	type_info->set_nullability(substrait::Type_Nullability_NULLABILITY_REQUIRED);
	for (auto &col_type : table.GetColumns().GetColumnTypes()) {
		auto s_type = DuckToSubstraitType(col_type, nullptr, false);
		*type_info->add_types() = s_type;
	}
	schema->set_allocated_struct_(type_info);
}

void DuckDBToSubstrait::SetNamedTable(const TableCatalogEntry &table, substrait::WriteRel *writeRel) {
	auto named_table = writeRel->mutable_named_table();
	named_table->add_names(table.schema.name);
	named_table->add_names(table.name);
}

substrait::Rel *DuckDBToSubstrait::TransformInsertTable(LogicalOperator &dop) {
	auto rel = new substrait::Rel();
	auto &insert_table = dop.Cast<LogicalInsert>();
	if (insert_table.children.size() != 1) {
		throw InternalException("insert table expected one child, found " + to_string(insert_table.children.size()));
	}

	auto writeRel = rel->mutable_write();
	writeRel->set_op(substrait::WriteRel::WriteOp::WriteRel_WriteOp_WRITE_OP_INSERT);
	writeRel->set_output(substrait::WriteRel::OUTPUT_MODE_NO_OUTPUT);

	SetNamedTable(insert_table.table, writeRel);
	auto schema = new substrait::NamedStruct();
	SetTableSchema(insert_table.table, schema);
	writeRel->set_allocated_table_schema(schema);

	substrait::Rel *input = TransformOp(*insert_table.children[0]);
	writeRel->set_allocated_input(input);
	return rel;
}

substrait::Rel *DuckDBToSubstrait::TransformDeleteTable(LogicalOperator &dop) {
	auto rel = new substrait::Rel();
	auto &logical_delete = dop.Cast<LogicalDelete>();
	auto &table = logical_delete.table;
	if (logical_delete.children.size() != 1) {
		throw InternalException("Delete table expected one child, found " + to_string(logical_delete.children.size()));
	}

	auto writeRel = rel->mutable_write();
	writeRel->set_op(substrait::WriteRel::WriteOp::WriteRel_WriteOp_WRITE_OP_DELETE);
	writeRel->set_output(substrait::WriteRel::OUTPUT_MODE_NO_OUTPUT);

	auto named_table = writeRel->mutable_named_table();
	named_table->add_names(table.schema.catalog.GetName());
	named_table->add_names(table.schema.name);
	named_table->add_names(table.name);

	SetNamedTable(logical_delete.table, writeRel);
	auto schema = new substrait::NamedStruct();
	SetTableSchema(logical_delete.table, schema);
	writeRel->set_allocated_table_schema(schema);

	substrait::Rel *input = TransformOp(*logical_delete.children[0]);
	writeRel->set_allocated_input(input);
	return rel;
}

substrait::Rel *DuckDBToSubstrait::TransformCTERef(LogicalOperator &dop) {
	auto rel = new substrait::Rel();
	auto &cte_ref = dop.Cast<LogicalCTERef>();
	auto rec_it = recursive_cte_names.find(cte_ref.cte_index);
	if (rec_it != recursive_cte_names.end()) {
		// Recursive self-reference: emit a read of the CTE name, tagged so the consumer rebuilds
		// it as a reference to the recurring table within the RecursiveCTENode's scope. The
		// schema (names + types) is carried so the consumer can resolve columns without binding.
		auto sget = rel->mutable_read();
		sget->mutable_named_table()->add_names(rec_it->second);
		auto base_schema = new substrait::NamedStruct();
		auto type_info = new substrait::Type_Struct();
		type_info->set_nullability(substrait::Type_Nullability_NULLABILITY_REQUIRED);
		for (idx_t i = 0; i < cte_ref.chunk_types.size(); i++) {
			base_schema->add_names(i < cte_ref.bound_columns.size() ? cte_ref.bound_columns[i]
			                                                        : "col" + std::to_string(i));
			*type_info->add_types() = DuckToSubstraitType(cte_ref.chunk_types[i], nullptr, false, false);
		}
		base_schema->set_allocated_struct_(type_info);
		sget->set_allocated_base_schema(base_schema);
		TagJoinRefType(sget->mutable_common(), "recursive_ref");
		return rel;
	}
	auto it = find(cte_indices.begin(), cte_indices.end(), cte_ref.cte_index);
	if (it == cte_indices.end()) {
		throw InternalException("CTE reference index not found: " + to_string(cte_ref.cte_index));
	}
	auto index = it - cte_indices.begin();
	auto ref_rel = rel->mutable_reference();
	ref_rel->set_subtree_ordinal(index);
	return rel;
}

vector<LogicalType>::size_type DuckDBToSubstrait::GetColumnCount(LogicalOperator &dop) {
	return dop.types.size();
}

substrait::Rel *DuckDBToSubstrait::TransformOp(LogicalOperator &dop) {
	switch (dop.type) {
	case LogicalOperatorType::LOGICAL_FILTER:
		return TransformFilter(dop);
	case LogicalOperatorType::LOGICAL_TOP_N:
		return TransformTopN(dop);
	case LogicalOperatorType::LOGICAL_LIMIT:
		return TransformLimit(dop);
	case LogicalOperatorType::LOGICAL_ORDER_BY:
		return TransformOrderBy(dop);
	case LogicalOperatorType::LOGICAL_PROJECTION:
		return TransformProjection(dop);
	case LogicalOperatorType::LOGICAL_UNNEST:
		return TransformUnnest(dop);
	case LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
		return TransformComparisonJoin(dop);
	case LogicalOperatorType::LOGICAL_ANY_JOIN:
		return TransformAnyJoin(dop);
	case LogicalOperatorType::LOGICAL_ASOF_JOIN:
		return TransformComparisonJoin(dop);
	case LogicalOperatorType::LOGICAL_POSITIONAL_JOIN:
		return TransformPositionalJoin(dop);
	case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY:
		return TransformAggregateGroup(dop);
	case LogicalOperatorType::LOGICAL_WINDOW:
		return TransformWindow(dop);
	case LogicalOperatorType::LOGICAL_GET:
		return TransformGet(dop);
	case LogicalOperatorType::LOGICAL_EXPRESSION_GET:
		return TransformExpressionGet(dop);
	case LogicalOperatorType::LOGICAL_CROSS_PRODUCT:
		return TransformCrossProduct(dop);
	case LogicalOperatorType::LOGICAL_UNION:
		return TransformUnion(dop);
	case LogicalOperatorType::LOGICAL_DISTINCT:
		return TransformDistinct(dop);
	case LogicalOperatorType::LOGICAL_EXCEPT:
		return TransformExcept(dop);
	case LogicalOperatorType::LOGICAL_INTERSECT:
		return TransformIntersect(dop);
	case LogicalOperatorType::LOGICAL_DUMMY_SCAN:
		return TransformDummyScan();
	case LogicalOperatorType::LOGICAL_EMPTY_RESULT:
		return TransformEmptyResult(dop);
	case LogicalOperatorType::LOGICAL_CREATE_TABLE:
		return TransformCreateTable(dop);
	case LogicalOperatorType::LOGICAL_INSERT:
		return TransformInsertTable(dop);
	case LogicalOperatorType::LOGICAL_DELETE:
		return TransformDeleteTable(dop);
	case LogicalOperatorType::LOGICAL_CTE_REF:
		return TransformCTERef(dop);
	case LogicalOperatorType::LOGICAL_MATERIALIZED_CTE:
		return TransformMaterializedCTE(dop);
	case LogicalOperatorType::LOGICAL_RECURSIVE_CTE:
		return TransformRecursiveCTE(dop);
	case LogicalOperatorType::LOGICAL_CHUNK_GET:
		return TransformColumnDataGet(dop);
	case LogicalOperatorType::LOGICAL_DELIM_JOIN:
		return TransformDelimJoin(dop);
	case LogicalOperatorType::LOGICAL_DELIM_GET:
		return TransformDelimGet(dop);
	default:
		throw NotImplementedException(LogicalOperatorToString(dop.type));
	}
}

static bool IsSetOperation(const LogicalOperator &op) {
	return op.type == LogicalOperatorType::LOGICAL_UNION || op.type == LogicalOperatorType::LOGICAL_EXCEPT ||
	       op.type == LogicalOperatorType::LOGICAL_INTERSECT;
}

static bool IsRowModificationOperator(const LogicalOperator &op) {
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_INSERT:
	case LogicalOperatorType::LOGICAL_DELETE:
	case LogicalOperatorType::LOGICAL_UPDATE:
		return true;
	default:
		return false;
	}
}

substrait::RelRoot *DuckDBToSubstrait::TransformRootOp(LogicalOperator &dop) {
	auto root_rel = new substrait::RelRoot();
	if (IsRowModificationOperator(dop)) {
		root_rel->set_allocated_input(TransformOp(dop));
		return root_rel;
	}
	LogicalOperator *current_op = &dop;
	bool weird_scenario = current_op->type == LogicalOperatorType::LOGICAL_PROJECTION &&
	                      current_op->children[0]->type == LogicalOperatorType::LOGICAL_TOP_N;
	if (weird_scenario) {
		// This is a weird scenario where a projection is put on top of a top-k but
		// the actual aliases are on the projection below the top-k still.
		current_op = current_op->children[0].get();
	}
	// If the root operator is not a projection, we must go down until we find the
	// first projection to get the aliases
	while (current_op->type != LogicalOperatorType::LOGICAL_PROJECTION) {
		if (IsSetOperation(*current_op)) {
			// Take the projection from the first child of the set operation
			D_ASSERT(current_op->children.size() == 2);
			current_op = current_op->children[1].get();
			continue;
		}
		if (current_op->children.size() != 1) {
			// No single child to descend into: e.g. CREATE TABLE, or an EMPTY_RESULT
			// produced for a constant-false WHERE/HAVING. There is then no projection to
			// take output column names from, so stop and emit none below (the consumer
			// derives names, and round-trip verification forces the name lists equal).
			break;
		}
		current_op = current_op->children[0].get();
	}
	root_rel->set_allocated_input(TransformOp(dop));
	if (current_op->type == LogicalOperatorType::LOGICAL_PROJECTION) {
		auto &dproj = current_op->Cast<LogicalProjection>();
		if (!weird_scenario) {
			for (auto &expression : dproj.expressions) {
				root_rel->add_names(expression->GetName());
				auto depth_names = DepthFirstNames(expression->return_type);
				for (auto &name : depth_names) {
					root_rel->add_names(name);
				}
			}
		} else {
			for (auto &expression : dop.expressions) {
				auto &b_expr = expression->Cast<BoundReferenceExpression>();
				root_rel->add_names(dproj.expressions[b_expr.index]->GetName());
				auto depth_names = DepthFirstNames(expression->return_type);
				for (auto &name : depth_names) {
					root_rel->add_names(name);
				}
			}
		}
	} else {
		// No projection was found (e.g. an EMPTY_RESULT produced for a constant-false
		// WHERE/HAVING). Emit one generic name per output column so the root has the
		// correct column count; verification forces the actual name strings equal.
		for (idx_t i = 0; i < dop.types.size(); i++) {
			root_rel->add_names("col" + std::to_string(i));
			auto depth_names = DepthFirstNames(dop.types[i]);
			for (auto &name : depth_names) {
				root_rel->add_names(name);
			}
		}
	}

	return root_rel;
}

substrait::Rel *DuckDBToSubstrait::TransformRecursiveCTE(LogicalOperator &dop) {
	auto &rcte = dop.Cast<LogicalRecursiveCTE>();
	// Make the CTE name resolvable while transforming the recursive term, so its self-reference
	// (a CTE_REF to this table_index) is emitted as a tagged read of the CTE name.
	recursive_cte_names[rcte.table_index] = rcte.ctename;

	auto rel = new substrait::Rel();
	auto set_op = rel->mutable_set();
	set_op->set_op(rcte.union_all ? substrait::SetRel_SetOp::SetRel_SetOp_SET_OP_UNION_ALL
	                              : substrait::SetRel_SetOp::SetRel_SetOp_SET_OP_UNION_DISTINCT);
	auto inputs = set_op->mutable_inputs();
	inputs->AddAllocated(TransformOp(*rcte.children[0])); // base (anchor) term
	inputs->AddAllocated(TransformOp(*rcte.children[1])); // recursive term

	// Tag the set as a recursive CTE and carry the name + column count so the consumer can rebuild
	// a RecursiveCTENode (substrait has no native recursive relation). Column references in the
	// optimized plan are positional, so generic per-position aliases suffice.
	substrait::Expression_Nested_Struct hint;
	hint.add_fields()->mutable_literal()->set_string("recursive_cte");
	hint.add_fields()->mutable_literal()->set_string(rcte.ctename);
	hint.add_fields()->mutable_literal()->set_i32(static_cast<int32_t>(rcte.column_count));
	set_op->mutable_common()->mutable_advanced_extension()->mutable_enhancement()->PackFrom(hint);
	recursive_cte_names.erase(rcte.table_index);
	return rel;
}

substrait::Rel *DuckDBToSubstrait::TransformMaterializedCTE(LogicalOperator &dop) {
	auto &lmc = dop.Cast<LogicalMaterializedCTE>();
	// Emit the CTE body as a top-level plan relation (referenced later by CTE_REF via its
	// ordinal in cte_indices), then transform the body that consumes it. Works at any depth, so
	// CTEs nested inside a union/subquery round-trip too.
	cte_indices.push_back(lmc.table_index);
	plan.add_relations()->set_allocated_rel(TransformOp(*lmc.children[0]));
	return TransformOp(*lmc.children[1]);
}

LogicalOperator *DuckDBToSubstrait::TransformCTE(LogicalMaterializedCTE &dop) {
	D_ASSERT(dop.children.size() == 2);
	cte_indices.push_back(dop.table_index);
	auto cte = dop.children[0].get();
	auto root = dop.children[1].get();
	plan.add_relations()->set_allocated_rel(TransformOp(*cte));
	if (root->type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE) {
		return TransformCTE(root->Cast<LogicalMaterializedCTE>());
	}
	return root;
}

void DuckDBToSubstrait::TransformPlan(LogicalOperator &dop) {
	if (dop.type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE) {
		// DuckDB now handles CTEs differently...
		// https://duckdb.org/2024/09/09/announcing-duckdb-110#automatic-cte-materialization
		auto &lmc = dop.Cast<LogicalMaterializedCTE>();
		auto root = TransformCTE(lmc);
		plan.add_relations()->set_allocated_root(TransformRootOp(*root));
	} else {
		plan.add_relations()->set_allocated_root(TransformRootOp(dop));
	}
	if (strict && !errors.empty()) {
		throw InvalidInputException("Strict Mode is set to true, and the following warnings/errors happened. \n" +
		                            errors);
	}
	auto version = plan.mutable_version();
	version->set_major_number(0);
	version->set_minor_number(78);
	version->set_patch_number(0);
	auto *producer_name = new string();
	*producer_name = "DuckDB";
	version->set_allocated_producer(producer_name);
}
} // namespace duckdb
