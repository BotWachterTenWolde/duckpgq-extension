#include "duckpgq/core/functions/table/match_path_modes.hpp"
#include "duckpgq/core/functions/table/match_cheapest_path.hpp"
#include "duckpgq/core/functions/table/match_element_labels.hpp"
#include "duckpgq/core/functions/table/match_element_predicates.hpp"
#include "duckpgq/core/functions/table/match_path_finding.hpp"

#include "duckpgq/core/utils/compressed_sparse_row.hpp"
#include "duckpgq/core/utils/duckpgq_sql.hpp"
#include "duckpgq/core/utils/duckpgq_utils.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/comparison_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"

namespace duckdb {

namespace {

const char *PathModeName(PGQPathMode mode) {
	switch (mode) {
	case PGQPathMode::TRAIL:
		return "TRAIL";
	case PGQPathMode::SIMPLE:
		return "SIMPLE";
	case PGQPathMode::ACYCLIC:
		return "ACYCLIC";
	default:
		return "WALK";
	}
}

//! Whether the mode excludes paths that repeat an element, which also makes every quantifier finite.
bool RestrictsRepetition(PGQPathMode mode) {
	return mode == PGQPathMode::TRAIL || mode == PGQPathMode::SIMPLE || mode == PGQPathMode::ACYCLIC;
}

void CheckPathModeSupport(const PathReference &path_reference, bool shortest, PGQPathMode enclosing_mode) {
	if (path_reference.path_reference_type != PGQPathReferenceType::SUBPATH) {
		return;
	}
	auto &subpath = path_reference.Cast<SubPath>();
	const auto mode = subpath.path_mode == PGQPathMode::NONE ? enclosing_mode : subpath.path_mode;
	if (!shortest && subpath.upper == NumericLimits<int64_t>::Maximum() && !RestrictsRepetition(mode)) {
		throw ConstraintException("ALL unbounded with path mode WALK is not possible as this could lead to infinite "
		                          "results. Consider specifying an upper bound or path mode other than WALK");
	}
	for (auto &child : subpath.path_list) {
		CheckPathModeSupport(*child, shortest, mode);
	}
}

//! The cheapest-path search finds the cheapest walk and cannot exclude repeated elements.
void CheckNoPathModeUnderCheapest(const PathPattern &path_pattern) {
	if (path_pattern.path_elements.size() != 1 ||
	    path_pattern.path_elements[0]->path_reference_type != PGQPathReferenceType::SUBPATH) {
		return;
	}
	auto mode = path_pattern.path_elements[0]->Cast<SubPath>().path_mode;
	if (RestrictsRepetition(mode)) {
		throw NotImplementedException("The path mode %s is not supported under ANY CHEAPEST yet.", PathModeName(mode));
	}
}

//! One element of the path a mode applies to: the element pattern and, when it has a WHERE or a quantifier, the
//! subpath around it.
struct ModeElement {
	reference<PathElement> element;
	optional_ptr<SubPath> subpath;

	bool IsPathFinding() const {
		return subpath && subpath->upper > 1;
	}
};

struct PathModeContext {
	PGQPathMode mode;
	bool shortest;
	CreatePropertyGraphInfo &pg_table;
	unique_ptr<SelectNode> &select_node;
	vector<unique_ptr<ParsedExpression>> &conditions;
	VertexJoinMap &vertex_joins;
	PathFindingCSRs &csrs;
};

ModeElement GetModeElement(PathReference &path_reference, PGQPathMode mode) {
	if (path_reference.path_reference_type == PGQPathReferenceType::PATH_ELEMENT) {
		return ModeElement {path_reference.Cast<PathElement>(), nullptr};
	}
	auto &subpath = path_reference.Cast<SubPath>();
	if (subpath.path_list.size() != 1 ||
	    subpath.path_list[0]->path_reference_type != PGQPathReferenceType::PATH_ELEMENT) {
		throw NotImplementedException("The path mode %s is not supported on a nested path pattern yet.",
		                              PathModeName(mode));
	}
	return ModeElement {subpath.path_list[0]->Cast<PathElement>(), &subpath};
}

bool SameElementTable(CreatePropertyGraphInfo &pg_table, const PathElement &left, const PathElement &right) {
	return PGQSameElementTable(*PGQMatchFunction::FindGraphTable(left.label, pg_table),
	                           *PGQMatchFunction::FindGraphTable(right.label, pg_table));
}

void AddRowidsDiffer(PathModeContext &context, const string &left, const string &right) {
	context.conditions.push_back(make_uniq<ComparisonExpression>(ExpressionType::COMPARE_NOTEQUAL,
	                                                             CreateColumnRefExpression(string("rowid"), left),
	                                                             CreateColumnRefExpression(string("rowid"), right)));
}

//! The vertices of a path without a quantified edge differ pairwise (ACYCLIC; SIMPLE but for the first and the last),
//! or its edges do (TRAIL). Elements of different tables are different elements.
void AddFixedPathConditions(PathModeContext &context, const vector<ModeElement> &vertices,
                            const vector<ModeElement> &edges) {
	if (context.mode == PGQPathMode::TRAIL) {
		for (idx_t i = 0; i < edges.size(); i++) {
			for (idx_t j = i + 1; j < edges.size(); j++) {
				auto &left = edges[i].element.get();
				auto &right = edges[j].element.get();
				if (!SameElementTable(context.pg_table, left, right)) {
					continue;
				}
				// A directed or undirected edge binds the rowid of its stored row; <-[k]-> joins two copies of the
				// table.
				for (auto *edge : {&left, &right}) {
					if (edge->match_type == PGQMatchType::MATCH_EDGE_LEFT_RIGHT) {
						throw NotImplementedException(
						    "The path mode TRAIL is not supported yet on the edge pattern %s, "
						    "which points both ways, next to another edge pattern of its "
						    "edge table.",
						    edge->ToString());
					}
				}
				AddRowidsDiffer(context, left.variable_binding, right.variable_binding);
			}
		}
		return;
	}
	for (idx_t i = 0; i < vertices.size(); i++) {
		for (idx_t j = i + 1; j < vertices.size(); j++) {
			if (context.mode == PGQPathMode::SIMPLE && i == 0 && j + 1 == vertices.size()) {
				continue;
			}
			auto &left = vertices[i].element.get();
			auto &right = vertices[j].element.get();
			if (!SameElementTable(context.pg_table, left, right)) {
				continue;
			}
			context.vertex_joins.MarkRequired(left.variable_binding);
			context.vertex_joins.MarkRequired(right.variable_binding);
			AddRowidsDiffer(context, left.variable_binding, right.variable_binding);
		}
	}
}

//! Whether expression references nothing but properties of binding, so that it can be evaluated on that vertex alone.
bool ReferencesOnly(const ParsedExpression &expression, const string &binding) {
	switch (expression.GetExpressionClass()) {
	case ExpressionClass::SUBQUERY:
		return false;
	case ExpressionClass::COLUMN_REF: {
		auto &column_names = expression.Cast<ColumnRefExpression>().ColumnNames();
		return column_names.size() > 1 && StringUtil::CIEquals(column_names[0].GetIdentifierName(), binding);
	}
	default:
		break;
	}
	bool result = true;
	ParsedExpressionIterator::EnumerateChildren(
	    expression, [&](const ParsedExpression &child) { result = result && ReferencesOnly(child, binding); });
	return result;
}

//! The edges a quantified edge can traverse, as rowids of the edge and of the vertices it leads from and to, in the
//! direction of the pattern; an undirected pattern traverses every edge both ways, a self-loop once.
string PathModeStepsSQL(const PropertyGraphTable &edge_table, const PathElement &edge, const string &edge_filter) {
	const string source_alias = "__pgq_source";
	const string destination_alias = "__pgq_destination";
	const auto &edge_alias = edge.variable_binding;
	const auto edge_rowid = DuckPGQSQL::Column(string("rowid"), edge_alias);
	const auto source_rowid = DuckPGQSQL::Column(string("rowid"), source_alias);
	const auto destination_rowid = DuckPGQSQL::Column(string("rowid"), destination_alias);
	const auto from =
	    " FROM " + EdgeEndpointsJoinSQL(edge_table, CSRFilteredEdgesSQL(edge_table, edge_alias, edge_filter),
	                                    edge_alias, source_alias, destination_alias);
	auto forward = "SELECT " + edge_rowid + " AS edge, " + source_rowid + " AS from_rowid, " + destination_rowid +
	               " AS to_rowid" + from;
	auto backward = "SELECT " + edge_rowid + " AS edge, " + destination_rowid + " AS from_rowid, " + source_rowid +
	                " AS to_rowid" + from;
	switch (edge.match_type) {
	case PGQMatchType::MATCH_EDGE_RIGHT:
		return forward;
	case PGQMatchType::MATCH_EDGE_LEFT:
		return backward;
	case PGQMatchType::MATCH_EDGE_ANY:
		return forward + " UNION ALL " + backward + " WHERE " + source_rowid + " <> " + destination_rowid;
	default:
		throw NotImplementedException("The path mode is not supported on the quantified edge pattern %s yet.",
		                              edge.ToString());
	}
}

//! The condition under which the path in __pgq_walk can be extended by the edge in __pgq_step.
string PathModeStepConditionSQL(PGQPathMode mode) {
	const string vertices = "list_slice(__pgq_walk.path, 1, -1, 2)";
	const string edges = "list_slice(__pgq_walk.path, 2, -1, 2)";
	switch (mode) {
	case PGQPathMode::TRAIL:
		return "NOT list_contains(" + edges + ", __pgq_step.edge)";
	case PGQPathMode::ACYCLIC:
		return "NOT list_contains(" + vertices + ", __pgq_step.to_rowid)";
	case PGQPathMode::SIMPLE:
		// A path that has returned to its first vertex ends there.
		return "(len(__pgq_walk.path) = 1 OR __pgq_walk.dst_rowid <> __pgq_walk.src_rowid) AND (__pgq_step.to_rowid = "
		       "__pgq_walk.src_rowid OR NOT list_contains(" +
		       vertices + ", __pgq_step.to_rowid))";
	default:
		throw InternalException("PathModeStepConditionSQL called for path mode %s", PathModeName(mode));
	}
}

//! One row per path from a vertex of from_table that the mode allows and the quantifier admits, with the columns of a
//! shortest-path CTE: path (rowids of vertices and edges, alternating), src_rowid and dst_rowid. The paths grow in a
//! recursive CTE, and the mode is what ends the recursion. Under ANY SHORTEST only a shortest path per endpoint pair is
//! kept.
string PathModePathsSQL(PathModeContext &context, const PropertyGraphTable &edge_table,
                        const PropertyGraphTable &from_table, ModeElement &from, ModeElement &edge) {
	auto &edge_element = edge.element.get();
	auto &edge_subpath = *edge.subpath;
	const auto &from_binding = from.element.get().variable_binding;
	const auto from_rowid = DuckPGQSQL::Column(string("rowid"), from_binding);

	std::ostringstream query;
	query << "WITH RECURSIVE __pgq_steps AS ("
	      << PathModeStepsSQL(edge_table, edge_element,
	                          PGQQuantifiedEdgeFilter(edge_subpath, edge_element.variable_binding))
	      << "), __pgq_walks(src_rowid, dst_rowid, path) AS (SELECT " << from_rowid << ", " << from_rowid
	      << ", list_value(" << from_rowid << ") FROM " << DuckPGQSQL::TableRef(from_table, from_binding);
	// The paths start at the vertices that satisfy the WHERE of the first vertex pattern; the main query applies it
	// again, and applies it alone when it needs more than that vertex.
	if (from.subpath && from.subpath->where_clause && ReferencesOnly(*from.subpath->where_clause, from_binding)) {
		query << " WHERE " << from.subpath->where_clause->ToString();
	}
	query << " UNION ALL SELECT __pgq_walk.src_rowid, __pgq_step.to_rowid, list_concat(__pgq_walk.path, "
	         "list_value(__pgq_step.edge, __pgq_step.to_rowid)) FROM __pgq_walks AS __pgq_walk JOIN __pgq_steps AS "
	         "__pgq_step ON __pgq_step.from_rowid = __pgq_walk.dst_rowid WHERE "
	      << PathModeStepConditionSQL(context.mode);
	if (edge_subpath.upper != NumericLimits<int64_t>::Maximum()) {
		query << " AND len(__pgq_walk.path) // 2 < " << edge_subpath.upper;
	}
	query << ") SELECT path, src_rowid, dst_rowid FROM __pgq_walks WHERE len(path) // 2 >= " << edge_subpath.lower;
	if (context.shortest) {
		query << " QUALIFY row_number() OVER (PARTITION BY src_rowid, dst_rowid ORDER BY len(path)) = 1";
	}
	return query.str();
}

//! Whether the shortest walk within the bounds, which the existing search finds, always satisfies the mode. Between
//! two different vertices a shortest walk repeats no vertex. From a vertex to itself it is the path of length 0 under
//! a lower bound of 0, and a cycle under a lower bound of 1: directed it repeats only its first vertex, undirected it
//! may walk one edge forth and back, which is no trail. ACYCLIC excludes the cycle, see ApplyQuantifiedEdgeMode.
//! The pairs of different vertices are not split off onto the search: to find the closed trails the enumeration grows
//! every trail from the start vertex anyway, so it would cost as much as it does for all pairs.
bool ShortestWalkSatisfiesMode(PGQPathMode mode, const PathElement &edge, const SubPath &edge_subpath) {
	if (edge_subpath.lower == 0) {
		return true;
	}
	if (edge_subpath.lower > 1) {
		return false;
	}
	return mode != PGQPathMode::TRAIL || edge.match_type != PGQMatchType::MATCH_EDGE_ANY;
}

void ApplyQuantifiedEdgeMode(PathModeContext &context, ModeElement &from, ModeElement &edge, ModeElement &to) {
	auto &edge_element = edge.element.get();
	auto &edge_subpath = *edge.subpath;
	auto &from_binding = from.element.get().variable_binding;
	auto &to_binding = to.element.get().variable_binding;
	if (edge_element.match_type == PGQMatchType::MATCH_EDGE_LEFT_RIGHT) {
		throw NotImplementedException("The path mode %s is not supported on the quantified edge pattern %s yet.",
		                              PathModeName(context.mode), edge_element.ToString());
	}
	context.vertex_joins.MarkRequired(from_binding);
	context.vertex_joins.MarkRequired(to_binding);
	auto from_table = PGQMatchFunction::FindGraphTable(from.element.get().label, context.pg_table);
	auto to_table = PGQMatchFunction::FindGraphTable(to.element.get().label, context.pg_table);
	if (context.shortest && ShortestWalkSatisfiesMode(context.mode, edge_element, edge_subpath)) {
		// The search numbers the vertices by the rows of their table, whatever label the table is listed under.
		if (context.mode == PGQPathMode::ACYCLIC && edge_subpath.lower == 1 &&
		    from_table->SameTableIdentity(*to_table)) {
			AddRowidsDiffer(context, from_binding, to_binding);
		}
		return;
	}

	auto edge_table = PGQMatchFunction::FindGraphTable(edge_element.label, context.pg_table);
	if (!edge_table->source_pg_table || !edge_table->destination_pg_table ||
	    !edge_table->source_pg_table->SameTableIdentity(*edge_table->destination_pg_table)) {
		throw NotImplementedException("The path mode %s is not supported yet on the quantified edge pattern %s, whose "
		                              "edge table connects two different vertex tables.",
		                              PathModeName(context.mode), edge_element.ToString());
	}
	if (!PGQEdgeTableConnects(*edge_table, edge_element.match_type, from_table, to_table)) {
		throw BinderException("The edge table %s of the quantified edge pattern %s does not connect %s and %s",
		                      edge_table->table_name.GetIdentifierName(), edge_element.ToString(),
		                      from_table->main_label, to_table->main_label);
	}

	auto &paths = context.csrs.path_relations;
	const auto paths_alias = "__pgq_paths" + std::to_string(paths.size());
	paths[edge_element.variable_binding] = paths_alias;
	PGQAppendCrossJoin(context.select_node->from_table,
	                   DuckPGQSQL::ParseSubqueryRef(PathModePathsSQL(context, *edge_table, *from_table, from, edge),
	                                                paths_alias, "DuckPGQ path mode enumeration"));
	context.conditions.push_back(make_uniq<ComparisonExpression>(
	    ExpressionType::COMPARE_EQUAL, CreateColumnRefExpression(string("src_rowid"), paths_alias),
	    CreateColumnRefExpression(string("rowid"), from_binding)));
	context.conditions.push_back(make_uniq<ComparisonExpression>(
	    ExpressionType::COMPARE_EQUAL, CreateColumnRefExpression(string("dst_rowid"), paths_alias),
	    CreateColumnRefExpression(string("rowid"), to_binding)));
}

} // namespace

void PGQCheckPathModeSupport(const PathPattern &path_pattern) {
	if (path_pattern.all && path_pattern.shortest) {
		throw NotImplementedException("ALL SHORTEST has not been implemented yet.");
	}
	if (path_pattern.topk) {
		throw NotImplementedException("TopK has not been implemented yet.");
	}
	if (path_pattern.cheapest) {
		PGQCheckCheapestPathPattern(path_pattern);
		CheckNoPathModeUnderCheapest(path_pattern);
	}
	for (auto &path_reference : path_pattern.path_elements) {
		CheckPathModeSupport(*path_reference, path_pattern.shortest || path_pattern.cheapest, PGQPathMode::NONE);
	}
}

void PGQApplyPathMode(PathPattern &path_pattern, CreatePropertyGraphInfo &pg_table, unique_ptr<SelectNode> &select_node,
                      vector<unique_ptr<ParsedExpression>> &conditions, VertexJoinMap &vertex_joins,
                      PathFindingCSRs &csrs) {
	// A path variable or a path mode wraps the whole path pattern in one subpath, see TransformPathPattern.
	if (path_pattern.path_elements.size() != 1 ||
	    path_pattern.path_elements[0]->path_reference_type != PGQPathReferenceType::SUBPATH) {
		return;
	}
	auto &path = path_pattern.path_elements[0]->Cast<SubPath>();
	if (!RestrictsRepetition(path.path_mode)) {
		return;
	}
	PathModeContext context {path.path_mode, path_pattern.shortest, pg_table, select_node,
	                         conditions,     vertex_joins,          csrs};
	vector<ModeElement> vertices;
	vector<ModeElement> edges;
	for (idx_t i = 0; i < path.path_list.size(); i++) {
		auto element = GetModeElement(*path.path_list[i], path.path_mode);
		(i % 2 == 0 ? vertices : edges).push_back(element);
	}
	idx_t path_finding_edges = 0;
	for (auto &edge : edges) {
		if (!edge.subpath) {
			continue;
		}
		if (edge.subpath->optional) {
			throw NotImplementedException("The path mode %s is not supported yet on an edge quantified with ?.",
			                              PathModeName(path.path_mode));
		}
		if (edge.subpath->lower == 0 && edge.subpath->upper <= 1) {
			throw NotImplementedException("The path mode %s is not supported yet on an edge quantified with {0,%d}.",
			                              PathModeName(path.path_mode), edge.subpath->upper);
		}
		if (edge.IsPathFinding()) {
			path_finding_edges++;
		}
	}
	if (path_finding_edges == 0) {
		AddFixedPathConditions(context, vertices, edges);
		return;
	}
	if (edges.size() > 1) {
		throw NotImplementedException("The path mode %s is not supported yet on a path pattern with a quantified edge "
		                              "and further edges.",
		                              PathModeName(path.path_mode));
	}
	ApplyQuantifiedEdgeMode(context, vertices[0], edges[0], vertices[1]);
}

} // namespace duckdb
