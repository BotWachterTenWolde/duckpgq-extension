#include "duckpgq/core/functions/table/match.hpp"

#include "duckpgq/parser/subpath_element.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"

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

void PGQMatchFunction::CheckNamedSubpath(SubPath &subpath, MatchExpression &original_ref,
                                         CreatePropertyGraphInfo &pg_table, unique_ptr<SelectNode> &final_select_node,
                                         vector<unique_ptr<ParsedExpression>> &conditions, PathFindingCSRs &csrs) {
	for (auto &column : original_ref.column_list) {
		auto parsed_ref = dynamic_cast<FunctionExpression *>(column.get());
		if (parsed_ref == nullptr || parsed_ref->GetArgumentsMutable().empty()) {
			continue;
		}
		auto column_ref =
		    dynamic_cast<ColumnRefExpression *>(parsed_ref->GetArgumentsMutable()[0].GetExpressionMutable().get());
		if (column_ref == nullptr || column_ref->ColumnNames()[0] != subpath.path_variable) {
			continue;
		}
		const string function_name = parsed_ref->FunctionName().GetIdentifierName();
		if (function_name != "element_id" && function_name != "path_length" && function_name != "vertices" &&
		    function_name != "edges") {
			continue;
		}
		string column_alias = parsed_ref->GetAlias().GetIdentifierName();
		if (column_alias.empty()) {
			column_alias = function_name + "(" + subpath.path_variable + ")";
		}
		auto path = CreatePathFindingFunction(subpath.path_list, pg_table, subpath.path_variable, final_select_node,
		                                      conditions, csrs);
		column = PGQPathFunctionExpression(function_name, std::move(path));
		column->SetAlias(Identifier(column_alias));
	}
}

} // namespace duckdb
