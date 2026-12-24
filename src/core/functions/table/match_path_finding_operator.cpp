#include "duckpgq/core/functions/table/match.hpp"
#include "duckpgq/core/functions/table/match_cheapest_path.hpp"
#include "duckpgq/core/functions/table/match_element_rewrite.hpp"
#include "duckpgq/core/functions/table/match_path_finding_operator.hpp"

#include "duckpgq/core/index/csr_index.hpp"
#include "duckpgq/core/operator/partitioned_csr_geometry.hpp"
#include "duckpgq/core/option/duckpgq_option.hpp"
#include "duckpgq/core/utils/compressed_sparse_row.hpp"
#include "duckpgq/core/utils/duckpgq_sql.hpp"
#include "duckpgq/core/utils/foreign_key.hpp"
#include "duckpgq/parser/subpath_element.hpp"

#include "duckdb/catalog/catalog_entry/duck_table_entry.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/comparison_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/lambda_expression.hpp"
#include "duckdb/parser/expression/operator_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/statement/select_statement.hpp"

#include <sstream>

// Which quantified edges the path-finding operator takes (duckpgq_path_finding_operator), and which path functions wait
// for that decision. Such an edge is left out of the SQL translation. match_path_finding_order.cpp plans the order in
// which the operators run, and match_path_finding_queries.cpp builds their queries around the translated MATCH.

namespace duckdb {

//! The largest lower bound of a quantifier the operator answers
static constexpr int64_t PATH_FINDING_OPERATOR_MAX_LOWER_BOUND = 1;

static bool GetPathFindingStorageCounts(ClientContext &context, const PropertyGraphTable &edge_table,
                                        PGQMatchType edge_type, idx_t &vertex_count, idx_t &edge_count) {
	if (!GetDirectedPathFindingStorageCounts(context, edge_table, vertex_count, edge_count)) {
		return false;
	}
	if (edge_type == PGQMatchType::MATCH_EDGE_ANY) {
		if (edge_count > NumericLimits<idx_t>::Maximum() / 2) {
			throw OutOfRangeException("Undirected path-finding edge count is too large");
		}
		edge_count *= 2;
	}
	return true;
}

//! Row ids of the endpoints of every edge as pathfinding_edge_src, pathfinding_edge_dst and, with_edge_ids, the
//! edge row id as pathfinding_edge_id (paths report edges by row id)
static string GetDirectedPathFindingEndpointsSQL(const PropertyGraphTable &edge_table, bool with_edge_ids) {
	const string edge_alias = "__duckpgq_edge";
	const string source_alias = "__duckpgq_source";
	const string destination_alias = "__duckpgq_destination";
	std::ostringstream query;
	query << "SELECT CAST(" << DuckPGQSQL::Column(string("rowid"), source_alias) << " AS BIGINT) AS "
	      << PATH_FINDING_EDGE_SRC << ", CAST(" << DuckPGQSQL::Column(string("rowid"), destination_alias)
	      << " AS BIGINT) AS " << PATH_FINDING_EDGE_DST;
	if (with_edge_ids) {
		query << ", CAST(" << DuckPGQSQL::Column(string("rowid"), edge_alias) << " AS BIGINT) AS "
		      << PATH_FINDING_EDGE_ID;
	}
	query << " FROM " << EdgeEndpointsJoinSQL(edge_table, "", edge_alias, source_alias, destination_alias);
	return query.str();
}

//! The endpoint input of the build-per-query route: (src row id, dst row id) per edge, both directions for an
//! undirected pattern, plus the edge row id when the query returns paths
static unique_ptr<SubqueryRef> CreatePathFindingEndpointSubquery(const PropertyGraphTable &edge_table,
                                                                 PGQMatchType edge_type, const string &alias,
                                                                 bool with_edge_ids) {
	auto directed = GetDirectedPathFindingEndpointsSQL(edge_table, with_edge_ids);
	if (edge_type == PGQMatchType::MATCH_EDGE_RIGHT) {
		return DuckPGQSQL::ParseSubqueryRef(directed, alias, "DuckPGQ path-finding endpoint input");
	}
	if (edge_type != PGQMatchType::MATCH_EDGE_ANY) {
		return nullptr;
	}
	string id_column = with_edge_ids ? ", " + DuckPGQSQL::Identifier(string(PATH_FINDING_EDGE_ID)) : string();
	std::ostringstream query;
	query << "WITH __duckpgq_directed_endpoints AS MATERIALIZED (" << directed << ") SELECT "
	      << DuckPGQSQL::Identifier(string(PATH_FINDING_EDGE_SRC)) << ", "
	      << DuckPGQSQL::Identifier(string(PATH_FINDING_EDGE_DST)) << id_column
	      << " FROM __duckpgq_directed_endpoints UNION ALL SELECT "
	      << DuckPGQSQL::Identifier(string(PATH_FINDING_EDGE_DST)) << " AS "
	      << DuckPGQSQL::Identifier(string(PATH_FINDING_EDGE_SRC)) << ", "
	      << DuckPGQSQL::Identifier(string(PATH_FINDING_EDGE_SRC)) << " AS "
	      << DuckPGQSQL::Identifier(string(PATH_FINDING_EDGE_DST)) << id_column << " FROM __duckpgq_directed_endpoints";
	return DuckPGQSQL::ParseSubqueryRef(query.str(), alias, "DuckPGQ undirected path-finding endpoint input");
}

//! vertices(p) and element_id(p) name a vertex by its key on every route. The index route's paths hold keys; the
//! build route and the SQL translation number vertices by their row in the vertex table, so their paths go through
//! duckpgq_path_vertex_keys. Returns its arguments after the path (the two vertex tables), or an
//! empty string when the path keeps row ids: a multi-column key, or an edge between two different vertex tables
//! (the function takes the first vertex from the source table and the others from the destination table, which
//! holds along one direction only; left for later with the other key types). Edges stay row ids.
static vector<string> EdgeTableVertexKeyValues(const PropertyGraphTable &edge_table) {
	if (!edge_table.source_pg_table || !edge_table.destination_pg_table || edge_table.source_pk.size() != 1 ||
	    edge_table.destination_pk.size() != 1 ||
	    !edge_table.source_pg_table->SameTableIdentity(*edge_table.destination_pg_table)) {
		return {};
	}
	auto &source = *edge_table.source_pg_table;
	auto &destination = *edge_table.destination_pg_table;
	// Two tables, each as catalog, schema, table, key column
	return {source.catalog_name.GetIdentifierName(),      source.schema_name.GetIdentifierName(),
	        source.table_name.GetIdentifierName(),        edge_table.source_pk[0].GetIdentifierName(),
	        destination.catalog_name.GetIdentifierName(), destination.schema_name.GetIdentifierName(),
	        destination.table_name.GetIdentifierName(),   edge_table.destination_pk[0].GetIdentifierName()};
}

//! The SQL translation's path (a list of row ids) with its vertices as keys, when the path runs over one edge table
//! whose two ends are the same vertex table; otherwise the path as it is
unique_ptr<ParsedExpression> PGQMatchFunction::PathWithVertexKeys(unique_ptr<ParsedExpression> path,
                                                                  const vector<string> &values, bool interleaved) {
	if (values.empty()) {
		return path;
	}
	vector<unique_ptr<ParsedExpression>> children;
	children.push_back(std::move(path));
	for (idx_t table = 0; table < values.size(); table += 4) {
		vector<unique_ptr<ParsedExpression>> parts;
		for (idx_t i = table; i < table + 4; i++) {
			parts.push_back(ConstantExpression::String(values[i]));
		}
		children.push_back(make_uniq<FunctionExpression>("list_value", std::move(parts)));
	}
	children.push_back(ConstantExpression::Boolean(interleaved));
	return make_uniq<FunctionExpression>("duckpgq_path_vertex_keys", std::move(children));
}

vector<string> PGQMatchFunction::PathVertexKeyValues(SubPath &subpath, CreatePropertyGraphInfo &pg_table) {
	// Keys only for a path over exactly one edge table
	shared_ptr<PropertyGraphTable> path_edge_table;
	idx_t edge_elements = 0;
	for (auto &reference : subpath.path_list) {
		auto element = GetPathElement(reference);
		if (!element) {
			auto nested = reinterpret_cast<SubPath *>(reference.get());
			element = nested->path_list.empty() ? nullptr : GetPathElement(nested->path_list[0]);
		}
		if (element && element->match_type != PGQMatchType::MATCH_VERTEX) {
			edge_elements++;
			path_edge_table = FindGraphTable(element->label, pg_table);
		}
	}
	if (edge_elements != 1 || !path_edge_table) {
		return {};
	}
	return EdgeTableVertexKeyValues(*path_edge_table);
}

//! Whether the operator takes a quantified edge, as far as the pattern decides it. A left-pointing edge keeps the SQL
//! translation, and so does an edge with a WHERE, which the SQL translation applies to the edges of its CSR. A sublabel
//! of the edge arrives here as such a WHERE (PGQApplyEdgeSublabelFilters), so it keeps the SQL translation as well.
static bool PGQOperatorTakesEdge(const PathFindingOperatorPlan &plan, const SubPath &edge_subpath,
                                 PGQMatchType edge_type, const PropertyGraphTable &edge_table) {
	if (!plan.enabled || edge_subpath.where_clause ||
	    (edge_type != PGQMatchType::MATCH_EDGE_RIGHT && edge_type != PGQMatchType::MATCH_EDGE_ANY)) {
		return false;
	}
	// A lower bound is met by the shortest walk at least that long. For {1,n} that is the shortest path, and for a
	// vertex and itself the shortest cycle, which the operator searches (PathFindingInput::min_depth). From 2 on the
	// walk may repeat vertices, which no shortest-path search finds: the SQL translation keeps the edge.
	if (edge_subpath.lower > PATH_FINDING_OPERATOR_MAX_LOWER_BOUND) {
		return false;
	}
	// The operator numbers the vertices of one table: over an index by key, in a CSR built for the query by row id.
	// The keys and row ids of two vertex tables overlap, so an edge table between two of them keeps the SQL
	// translation, which numbers both tables together.
	return edge_table.source_pg_table && edge_table.destination_pg_table &&
	       edge_table.source_pg_table->SameTableIdentity(*edge_table.destination_pg_table);
}

PathFindingOperatorEdge PathFindingOperatorEdge::CopyForReach() const {
	PathFindingOperatorEdge copy;
	copy.source_binding = source_binding;
	copy.destination_binding = destination_binding;
	copy.source_column = source_column;
	copy.destination_column = destination_column;
	copy.endpoint_input = endpoint_input ? endpoint_input->Copy() : nullptr;
	copy.cache_key = cache_key;
	copy.vertex_count = vertex_count;
	copy.edge_count = edge_count;
	copy.lower = lower;
	copy.upper = upper;
	return copy;
}

bool PGQMatchFunction::PlanPathFindingOperator(const string &prev_binding, const string &next_binding,
                                               const shared_ptr<PropertyGraphTable> &edge_table,
                                               CreatePropertyGraphInfo &pg_table, SubPath &subpath,
                                               PGQMatchType edge_type, PathFindingOperatorPlan &plan) {
	if (!PGQOperatorTakesEdge(plan, subpath, edge_type, *edge_table)) {
		return false;
	}
	auto &context = plan.context;
	auto index_name = CSRIndex::FindForEdgeTable(context, *edge_table, edge_type == PGQMatchType::MATCH_EDGE_ANY);
	// duckpgq_csr_index_requires_foreign_key: the index holds every edge row, also one whose
	// vertex row is missing, which the build route's join with the vertex table drops. With the setting the
	// index is taken only when foreign keys hold both ends of the edge table; otherwise the query builds its CSR.
	if (!index_name.empty() && GetCSRIndexRequiresForeignKey(context)) {
		auto edge_entry = CSRIndex::FindTable(context, *edge_table);
		if (!edge_entry || !EdgeEndsHeldByForeignKeys(*edge_entry, *edge_table)) {
			index_name.clear();
		}
	}
	PathFindingOperatorEdge edge;
	edge.source_binding = prev_binding;
	edge.destination_binding = next_binding;
	edge.lower = subpath.lower;
	edge.upper = subpath.upper;
	edge.path_variable = plan.path_variable;
	// element_id(p), vertices(p) or edges(p) are projected: the operator must return the path, not the length
	edge.return_path = !edge.path_variable.empty() && plan.path_projections.count(edge.path_variable) > 0;
	if (!index_name.empty() && edge_table->source_pk.size() == 1 && edge_table->destination_pk.size() == 1) {
		// The index identifies vertices by key, so the pairs are the endpoint keys rather than row ids
		edge.source_column = edge_table->source_pk[0].GetIdentifierName();
		edge.destination_column = edge_table->destination_pk[0].GetIdentifierName();
		edge.cache_key = CSRIndex::CacheKey(*edge_table, index_name);
		plan.edges.push_back(std::move(edge));
		return true;
	}
	if (!GetPathFindingStorageCounts(context, *edge_table, edge_type, edge.vertex_count, edge.edge_count)) {
		return false;
	}
	// Without an index the CSR is built for the query; paths carry the edge row ids through the build
	edge.source_column = "rowid";
	edge.destination_column = "rowid";
	edge.endpoint_input =
	    CreatePathFindingEndpointSubquery(*edge_table, edge_type, PATH_FINDING_ENDPOINTS_ALIAS, edge.return_path);
	edge.cache_key = pg_table.property_graph_name + "|" + edge_table->FullTableName() + "|" +
	                 (edge_type == PGQMatchType::MATCH_EDGE_ANY ? "undirected" : "directed");
	edge.vertex_key_values = EdgeTableVertexKeyValues(*edge_table);
	plan.edges.push_back(std::move(edge));
	return true;
}

//! Adds to [paths] the variables of which [expression] projects the elements
static void PGQCollectPathProjections(const ParsedExpression &expression, case_insensitive_set_t &paths) {
	if (expression.GetExpressionClass() == ExpressionClass::FUNCTION) {
		auto &function = expression.Cast<FunctionExpression>();
		auto function_name = StringUtil::Lower(function.FunctionName().GetIdentifierName());
		auto &arguments = function.GetArguments();
		if ((function_name == "element_id" || function_name == "vertices" || function_name == "edges") &&
		    arguments.size() == 1 && arguments[0].GetExpression().GetExpressionClass() == ExpressionClass::COLUMN_REF) {
			auto &column_names = arguments[0].GetExpression().Cast<ColumnRefExpression>().ColumnNames();
			if (column_names.size() == 1) {
				paths.insert(column_names[0].GetIdentifierName());
			}
		}
	}
	ParsedExpressionIterator::EnumerateChildren(
	    expression, [&](const ParsedExpression &child) { PGQCollectPathProjections(child, paths); });
}

void PGQMatchFunction::CollectPathProjections(const MatchExpression &ref, PathFindingOperatorPlan &plan) {
	if (!plan.enabled) {
		return;
	}
	for (auto &expression : ref.column_list) {
		PGQCollectPathProjections(*expression, plan.path_projections);
	}
}

//! Whether [expression] contains a call of a path function on one of [path_variables]
static bool PGQContainsPathFunction(const ParsedExpression &expression, const case_insensitive_set_t &path_variables) {
	if (!PGQGetPathFunctionCall(expression, path_variables).function_name.empty()) {
		return true;
	}
	bool found = false;
	ParsedExpressionIterator::EnumerateChildren(expression, [&](const ParsedExpression &child) {
		if (!found) {
			found = PGQContainsPathFunction(child, path_variables);
		}
	});
	return found;
}

//! Whether a column can be computed from the result of the operator, where the elements are not in scope: everything
//! it reads of them must be a column reference that PGQElementReader can replace. The names are not resolved yet, so
//! this looks at the syntax alone. The cost of an ANY CHEAPEST path is translated to an expression with a subquery.
static bool PGQComputableFromResult(const ParsedExpression &expression) {
	if (expression.GetExpressionClass() == ExpressionClass::SUBQUERY) {
		return false;
	}
	if (expression.GetExpressionClass() == ExpressionClass::FUNCTION) {
		auto &function = expression.Cast<FunctionExpression>();
		if (!function.GetQualifiedName().Schema().empty() || function.FunctionName() == PGQ_PATH_COST_FUNCTION) {
			return false;
		}
	}
	if (expression.GetExpressionClass() == ExpressionClass::LAMBDA) {
		// x -> ... with an unqualified x is a lambda or the JSON operator on a column
		auto &lambda = expression.Cast<LambdaExpression>();
		if (lambda.GetLambdaSyntaxType() != LambdaSyntaxType::LAMBDA_KEYWORD &&
		    lambda.Left().GetExpressionClass() == ExpressionClass::COLUMN_REF &&
		    lambda.Left().Cast<ColumnRefExpression>().ColumnNames().size() == 1) {
			return false;
		}
	}
	bool computable = true;
	ParsedExpressionIterator::EnumerateChildren(
	    expression, [&](const ParsedExpression &child) { computable = computable && PGQComputableFromResult(child); });
	return computable;
}

bool PGQMatchFunction::DeferPathFunctions(SubPath &subpath, const MatchExpression &ref,
                                          CreatePropertyGraphInfo &pg_table, PathFindingOperatorPlan &plan) {
	// An ANY CHEAPEST path is searched by the SQL translation, which also rejects path_cost(p) of any other path.
	if (!plan.defer_path_functions || PGQIsCheapestPath(subpath.path_list)) {
		return false;
	}
	// The operator searches one quantified edge, so it answers the path functions of a path that is that edge
	// between its two vertices. A longer path keeps the SQL translation, which concatenates every segment.
	const idx_t single_edge_path_elements = 3;
	if (subpath.path_list.size() != single_edge_path_elements) {
		return false;
	}
	// A quantified edge the operator declines is searched by the SQL translation alone: its path functions are
	// translated now, so that the shortest-path CTE applies the quantifier and no second search is added for it.
	const idx_t path_edge_position = 1;
	auto quantified_edge = GetSubPath(subpath.path_list[path_edge_position]);
	if (quantified_edge && quantified_edge->upper > 1 && quantified_edge->path_list.size() == 1) {
		auto edge_element = GetPathElement(quantified_edge->path_list[0]);
		auto edge_table = edge_element ? pg_table.label_map.find(edge_element->label) : pg_table.label_map.end();
		if (edge_table != pg_table.label_map.end() &&
		    !PGQOperatorTakesEdge(plan, *quantified_edge, edge_element->match_type, *edge_table->second)) {
			return false;
		}
	}
	const case_insensitive_set_t path_variables {subpath.path_variable};
	bool has_path_function = false;
	for (auto &column : ref.column_list) {
		if (!PGQContainsPathFunction(*column, path_variables)) {
			continue;
		}
		if (!PGQComputableFromResult(*column)) {
			// Translated now, to the shortest-path CTE, which keeps the quantified edge with the SQL translation
			return false;
		}
		has_path_function = true;
	}
	if (!has_path_function) {
		return false;
	}
	// Decided after the pattern is processed: the operator serves the subpath, or TranslateDeferredPathFunctions
	// expands the shortest-path CTE
	if (std::find(plan.deferred_subpaths.begin(), plan.deferred_subpaths.end(), &subpath) ==
	    plan.deferred_subpaths.end()) {
		plan.deferred_subpaths.push_back(&subpath);
	}
	return true;
}

void PGQMatchFunction::TranslateDeferredPathFunctions(MatchExpression &ref, CreatePropertyGraphInfo &pg_table,
                                                      unique_ptr<SelectNode> &final_select_node,
                                                      vector<unique_ptr<ParsedExpression>> &conditions,
                                                      PathFindingCSRs &csrs, PathFindingOperatorPlan &plan) {
	plan.defer_path_functions = false;
	const auto served_paths = plan.ServedPaths();
	for (auto *subpath : plan.deferred_subpaths) {
		if (!served_paths.count(subpath->path_variable)) {
			CheckNamedSubpath(*subpath, ref, pg_table, final_select_node, conditions, csrs, plan);
		}
	}
}

} // namespace duckdb
