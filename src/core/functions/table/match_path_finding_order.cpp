#include "duckpgq/core/functions/table/match.hpp"
#include "duckpgq/core/functions/table/match_element_reads.hpp"
#include "duckpgq/core/functions/table/match_path_finding_operator.hpp"
#include "duckpgq/core/option/duckpgq_option.hpp"

#include <tuple>

// The order of the path-finding operators of one MATCH, see docs/REACH_MODE_MATCH_PLANNING.md. Every operator runs over
// the rows that the ones before it leave, so the order and the moment a vertex table is joined decide how many pairs
// each of them is given.

namespace duckdb {

namespace {

//! How the rest of the MATCH restricts the endpoints of the edges the operators search.
struct EndpointRestrictions {
	//! Vertices joined before the first operator: they are joined to other elements of the pattern
	case_insensitive_set_t joined_first;
	//! Vertices with a condition of their own
	case_insensitive_set_t filtered;
	//! Vertices that a column reads together with another element
	case_insensitive_set_t combined;
	//! An expression can read any element, so all of them are joined before the first operator
	bool all_joined_first = false;
};

void AddConditionRestrictions(const PGQElementReads &reads, EndpointRestrictions &restrictions) {
	if (reads.any_element) {
		restrictions.all_joined_first = true;
	}
	if (reads.elements.size() > 1 || reads.other_relations) {
		restrictions.joined_first.insert(reads.elements.begin(), reads.elements.end());
	} else {
		restrictions.filtered.insert(reads.elements.begin(), reads.elements.end());
	}
}

void AddColumnRestrictions(const PGQElementReads &reads, bool counts_matches, const vector<string> &destinations,
                           EndpointRestrictions &restrictions) {
	if (reads.any_element || !reads.replaceable) {
		restrictions.all_joined_first = true;
	}
	for (auto &destination : destinations) {
		const idx_t destination_reads = reads.elements.count(destination);
		const bool reads_others = reads.other_relations || reads.elements.size() > destination_reads;
		if (reads_others && (destination_reads > 0 || counts_matches)) {
			restrictions.combined.insert(destination);
		}
	}
}

//! Picks the edges one by one. A vertex is bound once its table is joined.
class PathFindingOrder {
public:
	PathFindingOrder(PathFindingOperatorPlan &plan_p, const EndpointRestrictions &restrictions_p)
	    : plan(plan_p), restrictions(restrictions_p), allow_reach(GetPathFindingReachOption(plan_p.context)) {
	}

	void Plan() {
		auto pending = std::move(plan.edges);
		plan.edges.clear();
		for (auto &edge : pending) {
			for (auto &binding : {edge.source_binding, edge.destination_binding}) {
				if (restrictions.all_joined_first || restrictions.joined_first.count(binding)) {
					bound.insert(binding);
				}
			}
		}
		while (!pending.empty()) {
			auto next =
			    std::min_element(pending.begin(), pending.end(),
			                     [&](const PathFindingOperatorEdge &left, const PathFindingOperatorEdge &right) {
				                     return Cost(left) < Cost(right);
			                     });
			auto edge = std::move(*next);
			pending.erase(next);
			AddEdge(std::move(edge));
		}
	}

private:
	//! 0 for a vertex that is bound, 1 for one with a condition of its own, 2 for any vertex of its table
	idx_t VertexCost(const string &binding) const {
		if (bound.count(binding)) {
			return 0;
		}
		return restrictions.filtered.count(binding) ? 1 : 2;
	}

	//! Lower runs earlier: first an edge that continues from a bound vertex, since any other one multiplies the rows
	//! by its own; then the edge with the most restricted endpoints, and of those the one with the fewest sources
	std::tuple<bool, idx_t, idx_t> Cost(const PathFindingOperatorEdge &edge) const {
		const auto source_cost = VertexCost(edge.source_binding);
		const auto destination_cost = VertexCost(edge.destination_binding);
		return std::make_tuple(source_cost > 0 && destination_cost > 0, source_cost + destination_cost, source_cost);
	}

	//! Joins the table of the vertex [binding] after [level] operators, unless it is joined already
	void Bind(const string &binding, idx_t level) {
		if (bound.insert(binding).second && level > 0) {
			plan.late_elements[binding] = level;
		}
	}

	//! Whether an operator can find the destinations of the edge itself. A condition on the destination keeps the pair
	//! mode: with few selected destinations each search stops early, while a reach runs to exhaustion.
	bool CanReach(const PathFindingOperatorEdge &edge) const {
		auto &destination = edge.destination_binding;
		return allow_reach && !bound.count(destination) && !restrictions.filtered.count(destination) &&
		       !restrictions.combined.count(destination);
	}

	void AddEdge(PathFindingOperatorEdge edge) {
		Bind(edge.source_binding, plan.edges.size());
		if (CanReach(edge)) {
			if (!edge.return_path) {
				AddReach(std::move(edge));
				return;
			}
			// A path is reconstructed per pair. After another operator the pairs would be all its rows times the
			// destination table, so a reach finds the pairs that have a path first.
			if (!plan.edges.empty()) {
				AddReach(edge.CopyForReach());
			}
		}
		Bind(edge.destination_binding, plan.edges.size());
		plan.edges.push_back(std::move(edge));
	}

	void AddReach(PathFindingOperatorEdge edge) {
		edge.reach = true;
		// The destination is joined to the vertices the operator returns
		Bind(edge.destination_binding, plan.edges.size() + 1);
		plan.edges.push_back(std::move(edge));
	}

private:
	PathFindingOperatorPlan &plan;
	const EndpointRestrictions &restrictions;
	const bool allow_reach;
	case_insensitive_set_t bound;
};

} // namespace

void PGQMatchFunction::PlanPathFindingOrder(PathFindingOperatorPlan &plan, MatchExpression &ref,
                                            vector<unique_ptr<ParsedExpression>> &conditions,
                                            const case_insensitive_map_t<shared_ptr<PropertyGraphTable>> &alias_map,
                                            const OptionalMatches &optional_matches) {
	if (plan.edges.empty()) {
		return;
	}
	vector<string> destinations;
	for (auto &edge : plan.edges) {
		destinations.push_back(edge.destination_binding);
	}
	PGQElementReader reader(plan.context, alias_map, plan.ServedPaths());
	EndpointRestrictions restrictions;
	// The conditions of an optional segment are not among [conditions].
	restrictions.all_joined_first = !optional_matches.segments.empty();
	for (auto &condition : conditions) {
		if (condition) {
			AddConditionRestrictions(reader.Read(condition), restrictions);
		}
	}
	for (auto &column : ref.column_list) {
		AddColumnRestrictions(reader.Read(column), PGQContainsWindow(*column), destinations, restrictions);
	}
	PathFindingOrder(plan, restrictions).Plan();
}

} // namespace duckdb
