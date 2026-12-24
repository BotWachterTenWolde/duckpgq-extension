#include "duckpgq/core/functions/table/match_element_reads.hpp"

#include "duckpgq/core/functions/table/match_element_rewrite.hpp"
#include "duckpgq/core/utils/duckpgq_utils.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/lambda_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"

namespace duckdb {

PGQElementReads PGQElementReader::Read(unique_ptr<ParsedExpression> &expression) const {
	PGQElementReads reads;
	Collect(expression, case_insensitive_set_t(), reads);
	return reads;
}

void PGQElementReader::Collect(unique_ptr<ParsedExpression> &expression,
                               const case_insensitive_set_t &lambda_parameters, PGQElementReads &reads) const {
	switch (expression->GetExpressionClass()) {
	case ExpressionClass::SUBQUERY:
		// The expression iterator does not enter the query, so what it reads is not known.
		reads.any_element = true;
		reads.replaceable = false;
		break;
	case ExpressionClass::COLUMN_REF: {
		auto &first_name = expression->Cast<ColumnRefExpression>().ColumnNames()[0];
		if (!lambda_parameters.count(first_name.GetIdentifierName())) {
			CollectName(first_name, reads);
			reads.column_refs.push_back(expression);
		}
		return;
	}
	case ExpressionClass::LAMBDA:
		CollectLambda(*expression, lambda_parameters, reads);
		return;
	case ExpressionClass::FUNCTION: {
		if (!PGQGetPathFunctionCall(*expression, path_variables).function_name.empty()) {
			return;
		}
		auto &function_name = expression->Cast<FunctionExpression>().GetQualifiedName();
		if (!function_name.Schema().empty()) {
			auto &first_name = function_name.Catalog().empty() ? function_name.Schema() : function_name.Catalog();
			if (element_tables.count(first_name.GetIdentifierName()) || IsElementColumn(first_name)) {
				CollectName(first_name, reads);
				reads.replaceable = false;
			}
		}
		break;
	}
	default:
		break;
	}
	ParsedExpressionIterator::EnumerateChildren(
	    *expression, [&](unique_ptr<ParsedExpression> &child) { Collect(child, lambda_parameters, reads); });
}

void PGQElementReader::CollectLambda(ParsedExpression &expression, const case_insensitive_set_t &lambda_parameters,
                                     PGQElementReads &reads) const {
	auto &lambda = expression.Cast<LambdaExpression>();
	const bool single_arrow = lambda.GetLambdaSyntaxType() != LambdaSyntaxType::LAMBDA_KEYWORD;
	string error;
	auto parameters = lambda.ExtractColumnRefExpressions(error);
	auto body_parameters = lambda_parameters;
	// x -> ... is a lambda or the JSON operator, whose left side is an operand; a qualified name is no parameter
	bool json_operator = !error.empty();
	for (auto &parameter : parameters) {
		auto &names = parameter.get().Cast<ColumnRefExpression>().ColumnNames();
		if (names.size() > 1) {
			json_operator = true;
			continue;
		}
		if (single_arrow && IsElementColumn(names[0])) {
			reads.any_element = true;
			reads.replaceable = false;
		}
		body_parameters.insert(names[0].GetIdentifierName());
	}
	if (json_operator) {
		Collect(lambda.LeftMutable(), lambda_parameters, reads);
	}
	Collect(lambda.RightMutable(), body_parameters, reads);
}

void PGQElementReader::CollectName(const Identifier &first_name, PGQElementReads &reads) const {
	if (element_tables.count(first_name.GetIdentifierName())) {
		reads.elements.insert(first_name.GetIdentifierName());
	} else if (IsElementColumn(first_name)) {
		reads.any_element = true;
	} else {
		reads.other_relations = true;
	}
}

bool PGQElementReader::IsElementColumn(const Identifier &name) const {
	for (auto &element : element_tables) {
		auto table = TryGetPropertyGraphTableEntry(context, *element.second);
		if (table && table->ColumnExists(name)) {
			return true;
		}
	}
	return false;
}

bool PGQContainsWindow(const ParsedExpression &expression) {
	if (expression.GetExpressionClass() == ExpressionClass::WINDOW) {
		return true;
	}
	bool found = false;
	ParsedExpressionIterator::EnumerateChildren(
	    expression, [&](const ParsedExpression &child) { found = found || PGQContainsWindow(child); });
	return found;
}

} // namespace duckdb
