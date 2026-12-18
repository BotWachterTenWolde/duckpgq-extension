#include "duckpgq/core/functions/table/match_element_predicates.hpp"

#include "duckpgq/core/functions/table/match_element_labels.hpp"
#include "duckpgq/core/utils/duckpgq_sql.hpp"
#include "duckpgq/parser/element_predicate.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"

namespace duckdb {

namespace {

enum class PGQElementKind : uint8_t { ANY, VERTEX, EDGE };

// The element variable named by [argument] of the predicate [predicate], which must be a variable of [kind] bound to
// one element.
const PropertyGraphTable &PGQPredicateOperand(const ParsedExpression &argument, PGQElementKind kind,
                                              const string &predicate, const PGQElementScope &scope, string &variable) {
	if (argument.GetExpressionClass() != ExpressionClass::COLUMN_REF ||
	    argument.Cast<ColumnRefExpression>().ColumnNames().size() != 1) {
		throw BinderException("%s: the operand %s is not an element variable", predicate, argument.ToString());
	}
	variable = argument.Cast<ColumnRefExpression>().GetColumnName().GetIdentifierName();
	auto table = scope.element_tables.find(variable);
	auto binding = scope.element_bindings.find(variable);
	if (table == scope.element_tables.end() || binding == scope.element_bindings.end()) {
		throw BinderException("%s: %s is not an element variable of the MATCH", predicate, variable);
	}
	if (!binding->second.singleton && !StringUtil::CIEquals(variable, scope.local_edge)) {
		throw BinderException("%s: %s is the variable of a quantified edge, which is bound to a list of edges; the "
		                      "predicate needs a variable bound to one element",
		                      predicate, variable);
	}
	auto is_vertex = table->second->is_vertex_table;
	if (kind == PGQElementKind::VERTEX && !is_vertex) {
		throw BinderException("%s: %s is an edge variable, a vertex variable is required", predicate, variable);
	}
	if (kind == PGQElementKind::EDGE && is_vertex) {
		throw BinderException("%s: %s is a vertex variable, an edge variable is required", predicate, variable);
	}
	return *table->second;
}

// [value] for elements that are bound, NULL when one of [variables] is not bound to an element (the unmatched side
// of `?`), as for any other predicate on a null value.
string PGQTruthValueOfBound(const vector<string> &variables, bool value) {
	vector<string> unbound;
	for (auto &variable : variables) {
		unbound.push_back(DuckPGQSQL::Column(string("rowid"), variable) + " IS NULL");
	}
	return "CASE WHEN " + StringUtil::Join(unbound, " OR ") + " THEN NULL ELSE " + (value ? "true" : "false") + " END";
}

void PGQCheckArgumentCount(const FunctionExpression &function, idx_t count, const string &predicate) {
	if (function.GetArguments().size() != count) {
		throw BinderException("%s takes %d arguments, got %d", predicate, count, function.GetArguments().size());
	}
}

const ParsedExpression &PGQArgument(const FunctionExpression &function, idx_t index) {
	return function.GetArguments()[index].GetExpression();
}

// 8.2: DuckPGQ has no undirected edge tables, so every edge is directed.
string PGQIsDirectedSQL(const FunctionExpression &function, const PGQElementScope &scope) {
	PGQCheckArgumentCount(function, 1, "IS DIRECTED");
	string edge;
	PGQPredicateOperand(PGQArgument(function, 0), PGQElementKind::EDGE, "IS DIRECTED", scope, edge);
	return PGQTruthValueOfBound({edge}, true);
}

// 8.3: the main label of a table holds for each of its rows, a sublabel for the rows with its discriminator bit.
string PGQIsLabeledSQL(const FunctionExpression &function, const PGQElementScope &scope) {
	auto &arguments = function.GetArguments();
	if (arguments.size() < 2) {
		throw BinderException("IS LABELED takes an element variable and at least one label");
	}
	vector<string> labels;
	for (idx_t i = 1; i < arguments.size(); i++) {
		labels.push_back(StringValue::Get(PGQArgument(function, i).Cast<ConstantExpression>().GetLiteral().ToValue()));
	}
	auto predicate = "IS LABELED " + StringUtil::Join(labels, "|");
	string variable;
	auto &table = PGQPredicateOperand(PGQArgument(function, 0), PGQElementKind::ANY, predicate, scope, variable);
	vector<string> conditions;
	bool has_main_label = false;
	for (auto &label : labels) {
		if (scope.pg_table.label_map.find(label) == scope.pg_table.label_map.end()) {
			throw BinderException("%s: the label %s is not registered in property graph %s", predicate, label,
			                      scope.pg_table.property_graph_name);
		}
		has_main_label = has_main_label || table.main_label == label;
		auto condition = PGQSublabelCondition(table, label, variable);
		if (!condition.empty()) {
			conditions.push_back(std::move(condition));
		}
	}
	if (has_main_label || conditions.empty()) {
		return PGQTruthValueOfBound({variable}, has_main_label);
	}
	return "(" + StringUtil::Join(conditions, " OR ") + ")";
}

// 8.4: the key comparison by which the edge references the vertex, on the columns of the edge row as stored; false
// when the vertex table is not that end of the edge table.
string PGQIsEndpointSQL(const FunctionExpression &function, const PGQElementScope &scope, bool source) {
	auto predicate = source ? string("IS SOURCE OF") : string("IS DESTINATION OF");
	PGQCheckArgumentCount(function, 2, predicate);
	string vertex;
	string edge;
	auto &vertex_table =
	    PGQPredicateOperand(PGQArgument(function, 0), PGQElementKind::VERTEX, predicate, scope, vertex);
	auto &edge_table = PGQPredicateOperand(PGQArgument(function, 1), PGQElementKind::EDGE, predicate, scope, edge);
	auto &end_table = source ? edge_table.source_pg_table : edge_table.destination_pg_table;
	if (!end_table || !end_table->SameTableIdentity(vertex_table)) {
		return PGQTruthValueOfBound({vertex, edge}, false);
	}
	auto &vertex_keys = source ? edge_table.source_pk : edge_table.destination_pk;
	auto &edge_keys = source ? edge_table.source_fk : edge_table.destination_fk;
	vector<string> comparisons;
	for (idx_t i = 0; i < vertex_keys.size(); i++) {
		comparisons.push_back(DuckPGQSQL::Column(vertex_keys[i], vertex) + " = " +
		                      DuckPGQSQL::Column(edge_keys[i], edge));
	}
	return "(" + StringUtil::Join(comparisons, " AND ") + ")";
}

// 8.8: whether the table of the element exports a property of that name, which is the same for each of its rows.
string PGQPropertyExistsSQL(const FunctionExpression &function, const PGQElementScope &scope) {
	if (function.GetArguments().size() != 2 ||
	    PGQArgument(function, 1).GetExpressionClass() != ExpressionClass::COLUMN_REF ||
	    PGQArgument(function, 1).Cast<ColumnRefExpression>().ColumnNames().size() != 1) {
		throw BinderException("PROPERTY_EXISTS takes an element variable and a property name");
	}
	auto &property = PGQArgument(function, 1).Cast<ColumnRefExpression>().GetColumnName();
	string variable;
	auto &table = PGQPredicateOperand(PGQArgument(function, 0), PGQElementKind::ANY,
	                                  "PROPERTY_EXISTS(..., " + property.GetIdentifierName() + ")", scope, variable);
	return PGQTruthValueOfBound({variable}, table.FindPropertyColumn(property) != nullptr);
}

} // namespace

bool PGQIsPropertyExists(const ParsedExpression &expression) {
	return expression.GetExpressionClass() == ExpressionClass::FUNCTION &&
	       StringUtil::CIEquals(expression.Cast<FunctionExpression>().FunctionName().GetIdentifierName(),
	                            PGQElementPredicate::PROPERTY_EXISTS);
}

bool PGQRewriteElementPredicate(unique_ptr<ParsedExpression> &expression, const PGQElementScope &scope) {
	if (expression->GetExpressionClass() != ExpressionClass::FUNCTION) {
		return false;
	}
	auto &function = expression->Cast<FunctionExpression>();
	auto name = function.FunctionName().GetIdentifierName();
	string condition;
	if (StringUtil::CIEquals(name, PGQElementPredicate::IS_DIRECTED)) {
		condition = PGQIsDirectedSQL(function, scope);
	} else if (StringUtil::CIEquals(name, PGQElementPredicate::IS_LABELED)) {
		condition = PGQIsLabeledSQL(function, scope);
	} else if (StringUtil::CIEquals(name, PGQElementPredicate::IS_SOURCE_OF)) {
		condition = PGQIsEndpointSQL(function, scope, true);
	} else if (StringUtil::CIEquals(name, PGQElementPredicate::IS_DESTINATION_OF)) {
		condition = PGQIsEndpointSQL(function, scope, false);
	} else if (PGQIsPropertyExists(function)) {
		condition = PGQPropertyExistsSQL(function, scope);
	} else {
		return false;
	}
	// Named as written, so that a COLUMNS entry without AS is not named after the translation.
	auto alias = expression->HasAlias() ? expression->GetAlias() : Identifier(expression->ToString());
	expression = DuckPGQSQL::ParseExpression(condition, "DuckPGQ MATCH element predicate");
	expression->SetAlias(alias);
	return true;
}

} // namespace duckdb
