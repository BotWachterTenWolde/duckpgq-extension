#include "duckpgq/core/functions/table/match.hpp"
#include "duckpgq/core/functions/table/match_element_rewrite.hpp"

#include "duckpgq/parser/subpath_element.hpp"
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

// Replaces every call of a path function on [path_variables] in [expression], nested calls included; [make_path]
// builds the list of the path's rowids. Returns whether a call was replaced.
static bool PGQReplacePathFunctions(unique_ptr<ParsedExpression> &expression,
                                    const case_insensitive_set_t &path_variables,
                                    const std::function<unique_ptr<ParsedExpression>()> &make_path) {
	auto call = PGQGetPathFunctionCall(*expression, path_variables);
	if (!call.function_name.empty()) {
		auto alias = expression->GetAlias();
		expression = PGQPathFunctionExpression(call.function_name, make_path());
		expression->SetAlias(alias);
		return true;
	}
	bool replaced = false;
	ParsedExpressionIterator::EnumerateChildren(*expression, [&](unique_ptr<ParsedExpression> &child) {
		replaced = PGQReplacePathFunctions(child, path_variables, make_path) || replaced;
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
	const case_insensitive_set_t path_variables {subpath.path_variable};
	for (auto &column : original_ref.column_list) {
		// A column without AS keeps the name of the expression as written, path_length(p) or (path_length(p) * 2).
		auto column_name = column->GetAlias().GetIdentifierName().empty() ? column->ToString() : string();
		if (PGQReplacePathFunctions(column, path_variables, make_path) && !column_name.empty()) {
			column->SetAlias(Identifier(column_name));
		}
	}
}

} // namespace duckdb
