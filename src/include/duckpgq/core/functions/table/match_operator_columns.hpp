//===----------------------------------------------------------------------===//
//                         DuckPGQ
//
// duckpgq/core/functions/table/match_operator_columns.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckpgq/common.hpp"
#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/parser/parsed_expression.hpp"

// What the columns of COLUMNS refer to, which decides whether the path-finding operator can serve a MATCH and in which
// query around the operator a column is computed.

namespace duckdb {

class LambdaExpression;

//! Whether [expression] contains a subquery. The expression iterator does not enter one, so what a subquery
//! references is not known to the translation.
bool PGQContainsSubquery(const ParsedExpression &expression);

//! Whether [expression] contains a window function, which is what MATCHNUM() is rewritten to: a number per row of
//! the query it is evaluated in.
bool PGQContainsWindow(const ParsedExpression &expression);

//! The name of a column of COLUMNS in the result, set as its alias when it has none.
string PGQEnsureColumnAlias(ParsedExpression &column);

//! The unqualified names that the left side of [lambda] declares: its parameters, or nothing when the arrow is the JSON
//! operator on a qualified column or another expression.
vector<string> PGQLambdaParameters(const LambdaExpression &lambda);

//! Whether [expression] has a reference that cannot be passed on to the query after the operator: one inside a
//! subquery, a star, or an unqualified name other than [local_names] and the parameters of a lambda around it. The
//! left side of `x -> ...` counts as such a name, since it may be a JSON column as well as a parameter.
bool PGQHasUnresolvedReference(const ParsedExpression &expression, const case_insensitive_set_t &local_names);

//! Whether [expression] has a column reference that is not a column of [binding]. The argument of a path function on
//! one of [path_variables] is no column.
bool PGQReferencesOtherThan(const ParsedExpression &expression, const string &binding,
                            const case_insensitive_set_t &path_variables);

bool PGQReferencesBinding(const ParsedExpression &expression, const string &binding);

} // namespace duckdb
