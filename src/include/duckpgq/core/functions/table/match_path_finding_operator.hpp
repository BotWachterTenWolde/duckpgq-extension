//===----------------------------------------------------------------------===//
//                         DuckPGQ
//
// duckpgq/core/functions/table/match_path_finding_operator.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckpgq/common.hpp"

namespace duckdb {

//! The endpoint input of an operator that builds its CSR for the query: its alias and its columns, the row ids of the
//! two vertices of every edge and of the edge itself
constexpr const char *PATH_FINDING_ENDPOINTS_ALIAS = "__duckpgq_path_edges";
constexpr const char *PATH_FINDING_EDGE_SRC = "pathfinding_edge_src";
constexpr const char *PATH_FINDING_EDGE_DST = "pathfinding_edge_dst";
constexpr const char *PATH_FINDING_EDGE_ID = "pathfinding_edge_id";

} // namespace duckdb
