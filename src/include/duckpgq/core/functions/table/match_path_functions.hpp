//===----------------------------------------------------------------------===//
//                         DuckPGQ
//
// duckpgq/core/functions/table/match_path_functions.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckpgq/common.hpp"
#include "duckpgq/core/functions/table/match_element_rewrite.hpp"
#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/parser/parsed_expression.hpp"

#include <functional>

namespace duckdb {

//! Builds the translation of a call of a path function.
using PGQPathFunctionTranslator = std::function<unique_ptr<ParsedExpression>(const PGQPathFunctionCall &call)>;

//! Replaces every call of a path function on [path_variables] in [expression], nested calls included, by what
//! [translate] builds for it. Returns whether a call was replaced.
bool PGQReplacePathFunctions(unique_ptr<ParsedExpression> &expression, const case_insensitive_set_t &path_variables,
                             const PGQPathFunctionTranslator &translate);

} // namespace duckdb
