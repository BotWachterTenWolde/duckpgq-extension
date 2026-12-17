//===----------------------------------------------------------------------===//
//                         DuckPGQ
//
// duckpgq/core/functions/table/match_zero_length.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckpgq/common.hpp"
#include "duckpgq/parser/path_pattern.hpp"
#include "duckpgq/parser/property_graph_table.hpp"
#include "duckpgq/parser/tableref/matchref.hpp"
#include "duckpgq/parser/parsed_data/create_property_graph_info.hpp"
#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/parser/tableref.hpp"

namespace duckdb {

//! The most branches a MATCH is translated into, after its label disjunctions and {0,1} edges are expanded.
constexpr idx_t PGQ_MAX_MATCH_BRANCHES = 1024;

//! Expands every edge quantified with {0,1} (not with ?) into a branch that takes the edge once and a branch that takes
//! it zero times, written as {0,0}; a MATCH with n such edges becomes 2^n branches, the branch that takes all edges
//! first. The matches of the MATCH are the union of those of its branches.
vector<unique_ptr<MatchExpression>> PGQExpandZeroOrOneEdges(vector<unique_ptr<MatchExpression>> branches);

//! Binds the variable of every {0,0} edge that no other element pattern binds to a row of nulls of its edge table, so
//! that references to the edge are the null value. alias_map holds the bound variables.
void PGQBindZeroLengthEdges(vector<unique_ptr<PathPattern>> &path_patterns,
                            const case_insensitive_map_t<shared_ptr<PropertyGraphTable>> &alias_map,
                            CreatePropertyGraphInfo &pg_table, unique_ptr<TableRef> &from_clause);

} // namespace duckdb
