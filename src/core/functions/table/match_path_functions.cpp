#include "duckpgq/core/functions/table/match.hpp"

#include "duckpgq/parser/subpath_element.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"

#include <functional>

namespace duckdb {

// The translation of path_length, vertices or edges of a path, given [path] as the list of the path's rowids: vertex,
// edge, vertex and so on. element_id of a path is that list itself.
static unique_ptr<ParsedExpression> PGQPathFunctionExpression(const string &function_name,
                                                              unique_ptr<ParsedExpression> path) {
	if (function_name == "path_length") {
		vector<unique_ptr<ParsedExpression>> len_children;
		len_children.push_back(std::move(path));
		vector<unique_ptr<ParsedExpression>> div_children;
		div_children.push_back(make_uniq<FunctionExpression>("len", std::move(len_children)));
		div_children.push_back(ConstantExpression::Integer(2));
		return make_uniq<FunctionExpression>("//", std::move(div_children));
	}
	if (function_name == "vertices" || function_name == "edges") {
		vector<unique_ptr<ParsedExpression>> slice_children;
		slice_children.push_back(std::move(path));
		slice_children.push_back(ConstantExpression::Integer(function_name == "vertices" ? 1 : 2));
		slice_children.push_back(ConstantExpression::Integer(-1));
		slice_children.push_back(ConstantExpression::Integer(2));
		return make_uniq<FunctionExpression>("list_slice", std::move(slice_children));
	}
	return path;
}

// The name of the path function that [expression] calls on [path_variable] (path_length, vertices, edges or
// element_id), or the empty string when it is no such call.
static string PGQPathFunctionName(const ParsedExpression &expression, const string &path_variable) {
	if (expression.GetExpressionClass() != ExpressionClass::FUNCTION) {
		return string();
	}
	auto &function = expression.Cast<FunctionExpression>();
	auto function_name = StringUtil::Lower(function.FunctionName().GetIdentifierName());
	if (function_name != "path_length" && function_name != "vertices" && function_name != "edges" &&
	    function_name != "element_id") {
		return string();
	}
	auto &arguments = function.GetArguments();
	if (arguments.size() != 1 || arguments[0].GetExpression().GetExpressionClass() != ExpressionClass::COLUMN_REF) {
		return string();
	}
	auto &column_names = arguments[0].GetExpression().Cast<ColumnRefExpression>().ColumnNames();
	if (column_names.size() != 1 || !StringUtil::CIEquals(column_names[0].GetIdentifierName(), path_variable)) {
		return string();
	}
	return function_name;
}

// Replaces every call of a path function on [path_variable] in [expression], nested calls included; [make_path]
// builds the list of the path's rowids. Returns whether a call was replaced.
static bool PGQReplacePathFunctions(unique_ptr<ParsedExpression> &expression, const string &path_variable,
                                    const std::function<unique_ptr<ParsedExpression>()> &make_path) {
	auto function_name = PGQPathFunctionName(*expression, path_variable);
	if (!function_name.empty()) {
		auto alias = expression->GetAlias();
		expression = PGQPathFunctionExpression(function_name, make_path());
		expression->SetAlias(alias);
		return true;
	}
	bool replaced = false;
	ParsedExpressionIterator::EnumerateChildren(*expression, [&](unique_ptr<ParsedExpression> &child) {
		replaced = PGQReplacePathFunctions(child, path_variable, make_path) || replaced;
	});
	return replaced;
}

void PGQMatchFunction::CheckNamedSubpath(SubPath &subpath, MatchExpression &original_ref,
                                         CreatePropertyGraphInfo &pg_table, unique_ptr<SelectNode> &final_select_node,
                                         vector<unique_ptr<ParsedExpression>> &conditions, PathFindingCSRs &csrs) {
	auto make_path = [&]() {
		return CreatePathFindingFunction(subpath.path_list, pg_table, subpath.path_variable, final_select_node,
		                                 conditions, csrs);
	};
	for (auto &column : original_ref.column_list) {
		// A column without AS keeps the name of the expression as written, path_length(p) or (path_length(p) * 2).
		auto column_name = column->GetAlias().GetIdentifierName().empty() ? column->ToString() : string();
		if (PGQReplacePathFunctions(column, subpath.path_variable, make_path) && !column_name.empty()) {
			column->SetAlias(Identifier(column_name));
		}
	}
}

} // namespace duckdb
