#include "duckpgq/core/functions/table/match_endpoint_conditions.hpp"

#include "duckpgq/core/functions/table/match.hpp"
#include "duckpgq/core/functions/table/match_element_labels.hpp"
#include "duckpgq/core/functions/table/match_path_finding.hpp"
#include "duckpgq/core/utils/duckpgq_utils.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/conjunction_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"

namespace duckdb {

namespace {

//! Decides which conditions mean the same in a shortest-path CTE, where of the element variables only the endpoints of
//! the searched edge are in scope, as in the translated MATCH.
class EndpointConditionMatcher {
public:
	EndpointConditionMatcher(ClientContext &context_p,
	                         const case_insensitive_map_t<shared_ptr<PropertyGraphTable>> &element_tables,
	                         const string &prev_binding, const string &edge_binding, const string &next_binding)
	    : context(context_p) {
		for (auto &element : element_tables) {
			auto &binding = element.first;
			if (StringUtil::CIEquals(binding, prev_binding) || StringUtil::CIEquals(binding, next_binding)) {
				endpoints.insert(element);
			} else if (StringUtil::CIEquals(binding, edge_binding)) {
				searched_edge.insert(binding);
			} else {
				others.insert(element);
			}
		}
	}

	//! Whether condition restricts an endpoint and can be evaluated in the CTE
	bool Matches(ParsedExpression &condition) {
		references_endpoint = false;
		return IsMovable(condition, false) && references_endpoint;
	}

private:
	bool IsMovable(ParsedExpression &expression, bool in_subquery) {
		switch (expression.GetExpressionClass()) {
		case ExpressionClass::COLUMN_REF:
			return IsMovableReference(expression.Cast<ColumnRefExpression>(), in_subquery);
		case ExpressionClass::SUBQUERY:
			if (!IsMovableSubquery(expression.Cast<SubqueryExpression>())) {
				return false;
			}
			break;
		case ExpressionClass::WINDOW:
			if (!in_subquery) {
				return false;
			}
			break;
		default:
			break;
		}
		bool movable = true;
		ParsedExpressionIterator::EnumerateChildren(
		    expression, [&](ParsedExpression &child) { movable = movable && IsMovable(child, in_subquery); });
		return movable;
	}

	bool IsMovableReference(const ColumnRefExpression &reference, bool in_subquery) {
		auto &names = reference.ColumnNames();
		const auto &first_name = names[0].GetIdentifierName();
		if (endpoints.count(first_name)) {
			// DuckDB joins a correlated subquery above the cross product of the endpoints and keeps all pairs in
			// memory, which is worse than to search them all.
			references_endpoint = true;
			return !in_subquery;
		}
		if (others.count(first_name) || searched_edge.count(first_name)) {
			return false;
		}
		if (names.size() > 1) {
			// A table of the subquery, or an outer table of a lateral GRAPH_TABLE. The shortest-path CTEs themselves
			// are joined to the MATCH and not visible in one another.
			return !StringUtil::StartsWith(StringUtil::Lower(first_name), PGQ_SHORTEST_PATH_CTE);
		}
		// An unqualified name means the same when the CTE has every element table with such a column, or two of them,
		// so that it is ambiguous in both places unless a subquery has a column of that name.
		const auto endpoint_count = CountTablesWithColumn(endpoints, names[0]);
		if (endpoint_count < 2 && CountTablesWithColumn(others, names[0]) > 0) {
			return false;
		}
		if (in_subquery) {
			return true;
		}
		references_endpoint = references_endpoint || endpoint_count > 0;
		return endpoint_count > 0;
	}

	bool IsMovableSubquery(SubqueryExpression &subquery) {
		bool movable = true;
		ParsedExpressionIterator::EnumerateQueryNodeChildren(
		    *subquery.SubqueryMutable()->node,
		    [&](unique_ptr<ParsedExpression> &child) { movable = movable && IsMovable(*child, true); },
		    [&](TableRef &table_ref) { movable = movable && !IsGraphTable(table_ref); });
		return movable;
	}

	//! Whether table_ref is a GRAPH_TABLE, whose pattern can reference variables of this MATCH that are not seen here
	static bool IsGraphTable(const TableRef &table_ref) {
		if (table_ref.type != TableReferenceType::TABLE_FUNCTION) {
			return false;
		}
		auto &function = table_ref.Cast<TableFunctionRef>().function;
		return function->GetExpressionClass() == ExpressionClass::FUNCTION &&
		       function->Cast<FunctionExpression>().FunctionName() == GraphTableRef::FUNCTION_NAME;
	}

	//! The number of element variables of tables whose table has the column name, exported as a property or not
	idx_t CountTablesWithColumn(const case_insensitive_map_t<shared_ptr<PropertyGraphTable>> &tables,
	                            const Identifier &name) const {
		idx_t count = 0;
		for (auto &element : tables) {
			auto table = TryGetPropertyGraphTableEntry(context, *element.second);
			if (table && table->ColumnExists(name)) {
				count++;
			}
		}
		return count;
	}

private:
	ClientContext &context;
	//! The vertex variables around the searched edge
	case_insensitive_map_t<shared_ptr<PropertyGraphTable>> endpoints;
	//! The variable of the searched edge, which binds no row of its table in the CTE nor in the translated MATCH
	case_insensitive_set_t searched_edge;
	//! The element variables that are not in scope in the CTE
	case_insensitive_map_t<shared_ptr<PropertyGraphTable>> others;
	//! Whether the condition that is being checked references an endpoint
	bool references_endpoint = false;
};

//! Splits expression at its top-level ANDs.
void SplitConjunction(unique_ptr<ParsedExpression> expression, vector<unique_ptr<ParsedExpression>> &conjuncts) {
	if (expression->GetExpressionType() != ExpressionType::CONJUNCTION_AND) {
		conjuncts.push_back(std::move(expression));
		return;
	}
	for (auto &child : expression->Cast<ConjunctionExpression>().GetChildrenMutable()) {
		SplitConjunction(std::move(child), conjuncts);
	}
}

} // namespace

void PGQTakeEndpointConditions(ClientContext &context, MatchExpression &ref, const CreatePropertyGraphInfo &pg_table,
                               const string &prev_binding, const string &edge_binding, const string &next_binding,
                               vector<unique_ptr<ParsedExpression>> &conditions) {
	if (!ref.where_clause) {
		return;
	}
	bool all_labels_known;
	auto element_tables = PGQElementTables(ref.path_patterns, pg_table, all_labels_known);
	if (!all_labels_known) {
		return;
	}
	EndpointConditionMatcher matcher(context, element_tables, prev_binding, edge_binding, next_binding);
	vector<unique_ptr<ParsedExpression>> conjuncts;
	SplitConjunction(std::move(ref.where_clause), conjuncts);
	vector<unique_ptr<ParsedExpression>> remaining;
	for (auto &conjunct : conjuncts) {
		auto &target = matcher.Matches(*conjunct) ? conditions : remaining;
		target.push_back(std::move(conjunct));
	}
	ref.where_clause = PGQMatchFunction::CreateWhereClause(remaining);
}

} // namespace duckdb
