#include "duckpgq/core/functions/table/match_operator_columns.hpp"
#include "duckpgq/core/functions/table/match_element_rewrite.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/lambda_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"

namespace duckdb {

bool PGQContainsSubquery(const ParsedExpression &expression) {
	if (expression.GetExpressionClass() == ExpressionClass::SUBQUERY) {
		return true;
	}
	bool found = false;
	ParsedExpressionIterator::EnumerateChildren(
	    expression, [&](const ParsedExpression &child) { found = found || PGQContainsSubquery(child); });
	return found;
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

string PGQEnsureColumnAlias(ParsedExpression &column) {
	string alias = column.GetAlias().GetIdentifierName();
	if (alias.empty()) {
		if (column.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
			alias = column.Cast<ColumnRefExpression>().ColumnNames().back().GetIdentifierName();
		} else {
			alias = column.GetName().GetIdentifierName();
		}
		column.SetAlias(Identifier(alias));
	}
	return alias;
}

vector<string> PGQLambdaParameters(const LambdaExpression &lambda) {
	string error;
	vector<string> parameters;
	for (auto &parameter : lambda.ExtractColumnRefExpressions(error)) {
		auto &names = parameter.get().Cast<ColumnRefExpression>().ColumnNames();
		if (names.size() > 1) {
			return {};
		}
		parameters.push_back(names[0].GetIdentifierName());
	}
	return parameters;
}

bool PGQHasUnresolvedReference(const ParsedExpression &expression, const case_insensitive_set_t &local_names) {
	switch (expression.GetExpressionClass()) {
	case ExpressionClass::SUBQUERY:
	case ExpressionClass::STAR:
		return true;
	case ExpressionClass::COLUMN_REF: {
		auto &names = expression.Cast<ColumnRefExpression>().ColumnNames();
		return names.size() < 2 && !local_names.count(names[0].GetIdentifierName());
	}
	case ExpressionClass::LAMBDA: {
		auto &lambda = expression.Cast<LambdaExpression>();
		if (lambda.GetLambdaSyntaxType() != LambdaSyntaxType::LAMBDA_KEYWORD) {
			break;
		}
		auto body_names = local_names;
		for (auto &parameter : PGQLambdaParameters(lambda)) {
			body_names.insert(parameter);
		}
		return PGQHasUnresolvedReference(lambda.Right(), body_names);
	}
	default:
		break;
	}
	bool found = false;
	ParsedExpressionIterator::EnumerateChildren(expression, [&](const ParsedExpression &child) {
		found = found || PGQHasUnresolvedReference(child, local_names);
	});
	return found;
}

bool PGQReferencesOtherThan(const ParsedExpression &expression, const string &binding,
                            const case_insensitive_set_t &path_variables) {
	if (!PGQGetPathFunctionCall(expression, path_variables).function_name.empty()) {
		return false;
	}
	if (expression.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		auto &names = expression.Cast<ColumnRefExpression>().ColumnNames();
		return names.size() < 2 || !StringUtil::CIEquals(names[0].GetIdentifierName(), binding);
	}
	bool found = false;
	ParsedExpressionIterator::EnumerateChildren(expression, [&](const ParsedExpression &child) {
		found = found || PGQReferencesOtherThan(child, binding, path_variables);
	});
	return found;
}

bool PGQReferencesBinding(const ParsedExpression &expression, const string &binding) {
	if (expression.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		auto &names = expression.Cast<ColumnRefExpression>().ColumnNames();
		return names.size() >= 2 && StringUtil::CIEquals(names[0].GetIdentifierName(), binding);
	}
	bool found = false;
	ParsedExpressionIterator::EnumerateChildren(expression, [&](const ParsedExpression &child) {
		if (!found) {
			found = PGQReferencesBinding(child, binding);
		}
	});
	return found;
}

} // namespace duckdb
