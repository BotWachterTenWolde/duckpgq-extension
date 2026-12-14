//===----------------------------------------------------------------------===//
//                         DuckPGQ
//
// duckpgq/core/functions/table/match_path_modes.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckpgq/common.hpp"
#include "duckpgq/core/functions/table/match.hpp"

namespace duckdb {

//! Throws for what the search prefix and path modes of path_pattern cannot express, before anything of it is bound:
//! ALL SHORTEST, SHORTEST k, and an unbounded quantifier under the path mode WALK without a search prefix, which has
//! infinitely many matches.
void PGQCheckPathModeSupport(const PathPattern &path_pattern);

//! Restricts the matches of path_pattern to the paths its path mode allows: TRAIL repeats no edge, ACYCLIC no vertex,
//! SIMPLE no vertex except that the last may be the first. Called after label resolution and before ProcessPathList,
//! which then translates the rest of the pattern.
//! - Without a quantified edge, the mode is a condition that the element rowids differ.
//! - A quantified edge becomes a relation with one row per path the mode allows, registered in
//!   csrs.shortest_path_ctes, so that the path-finding translation uses it instead of a search over a CSR. Under ANY
//!   SHORTEST it holds the shortest such path per pair of endpoints, unless the shortest walk that the existing search
//!   finds always satisfies the mode.
void PGQApplyPathMode(PathPattern &path_pattern, CreatePropertyGraphInfo &pg_table, unique_ptr<SelectNode> &select_node,
                      vector<unique_ptr<ParsedExpression>> &conditions, VertexJoinMap &vertex_joins,
                      PathFindingCSRs &csrs);

} // namespace duckdb
