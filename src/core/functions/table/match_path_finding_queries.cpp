#include "duckpgq/core/functions/table/match.hpp"
#include "duckpgq/core/functions/table/match_element_reads.hpp"
#include "duckpgq/core/functions/table/match_path_finding_operator.hpp"
#include "duckpgq/core/functions/table/match_path_functions.hpp"
#include "duckpgq/core/utils/duckpgq_sql.hpp"

#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/statement/select_statement.hpp"

#include <sstream>

// The queries that run the path-finding operators of one MATCH, see docs/REACH_MODE_MATCH_PLANNING.md. The translated
// MATCH yields the candidates. Around it come two queries per operator: one that runs the operator over the rows of
// the query inside it, and one that keeps the rows with a path and joins the vertices planned for that level. The
// outermost query computes the columns of COLUMNS.

namespace duckdb {

namespace {

constexpr const char *PATH_FINDING_CANDIDATES_ALIAS = "__duckpgq_candidate_pairs";
constexpr const char *PATH_FINDING_PAIRS_ALIAS = "__duckpgq_path_pairs";
//! Prefixes of the columns that the queries hand to the queries around them: the endpoints and the result of an
//! operator, numbered by operator, and what COLUMNS reads
constexpr const char *PATH_FINDING_PAIR_SRC = "__duckpgq_pair_src_";
constexpr const char *PATH_FINDING_PAIR_DST = "__duckpgq_pair_dst_";
constexpr const char *PATH_FINDING_RESULT = "__duckpgq_path_result_";
constexpr const char *PATH_FINDING_CARRIED_COLUMN = "__duckpgq_column_";

string NumberedColumn(const char *prefix, idx_t number) {
	return prefix + std::to_string(number);
}

//! A column handed on by the query inside
string PairsColumn(const string &column_name) {
	return DuckPGQSQL::Column(column_name, string(PATH_FINDING_PAIRS_ALIAS));
}

//! The name of a column of COLUMNS in the result
string OutputName(const ParsedExpression &column) {
	if (column.GetAlias().empty() && column.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		return column.Cast<ColumnRefExpression>().ColumnNames().back().GetIdentifierName();
	}
	return column.GetName().GetIdentifierName();
}

//! The path length in the result of operator [number]
string PathLengthSQL(const PathFindingOperatorEdge &edge, idx_t number) {
	auto result = PairsColumn(NumberedColumn(PATH_FINDING_RESULT, number));
	if (edge.reach) {
		return result + "[2]";
	}
	return edge.return_path ? "(len(" + result + ") // 2)" : result;
}

//! A path function of the path that operator [number] searches. A path holds vertices and edges in turn.
unique_ptr<ParsedExpression> PathFunctionExpression(const PathFindingOperatorEdge &edge, idx_t number,
                                                    const string &function_name) {
	if (function_name == "path_length") {
		return DuckPGQSQL::ParseExpression(PathLengthSQL(edge, number));
	}
	auto result = PairsColumn(NumberedColumn(PATH_FINDING_RESULT, number));
	if (function_name == "edges") {
		return DuckPGQSQL::ParseExpression("list_slice(" + result + ", 2, -1, 2)");
	}
	const bool interleaved = function_name == "element_id";
	auto path = interleaved ? result : "list_slice(" + result + ", 1, -1, 2)";
	return PGQMatchFunction::PathWithVertexKeys(DuckPGQSQL::ParseExpression(path), edge.vertex_key_values, interleaved);
}

//! The call of the marker function that the optimizer rule replaces by operator [number]
string OperatorCallSQL(const PathFindingOperatorEdge &edge, idx_t number) {
	auto endpoint_column = [](const char *column) {
		return DuckPGQSQL::Column(string(column), string(PATH_FINDING_ENDPOINTS_ALIAS));
	};
	const auto candidates = string(PATH_FINDING_CANDIDATES_ALIAS);
	const auto source = DuckPGQSQL::Column(NumberedColumn(PATH_FINDING_PAIR_SRC, number), candidates);
	// A reach has no destination: the marker keeps the argument, which repeats the source and is ignored
	const auto destination =
	    edge.reach ? source : DuckPGQSQL::Column(NumberedColumn(PATH_FINDING_PAIR_DST, number), candidates);
	std::ostringstream call;
	call << (edge.reach         ? "reachoperator("
	         : edge.return_path ? "shortestpathoperator("
	                            : "iterativelengthoperator(")
	     << source << ", " << destination << ", ";
	// With a CSR index the marker has no endpoint input: the operator reads the index for its transaction
	if (edge.endpoint_input) {
		call << "struct_pack(src := " << endpoint_column(PATH_FINDING_EDGE_SRC)
		     << ", dst := " << endpoint_column(PATH_FINDING_EDGE_DST);
		if (edge.return_path) {
			call << ", id := " << endpoint_column(PATH_FINDING_EDGE_ID);
		}
		call << "), ";
	}
	call << edge.vertex_count << "::BIGINT, " << edge.edge_count << "::BIGINT, "
	     << DuckPGQSQL::StringLiteral(edge.cache_key);
	const bool bounded = edge.upper != NumericLimits<int64_t>::Maximum();
	if (bounded || edge.lower > 0) {
		// The operator stops expanding beyond the longest path the pattern accepts (0: no bound)
		call << ", " << (bounded ? edge.upper : 0) << "::BIGINT";
	}
	if (edge.lower > 0) {
		// With a lower bound of 1 a vertex is matched with itself over the shortest cycle, not at length 0
		call << ", " << edge.lower << "::BIGINT";
	}
	call << ")";
	return call.str();
}

class PathFindingQueryBuilder {
public:
	PathFindingQueryBuilder(PathFindingOperatorPlan &plan_p,
	                        const case_insensitive_map_t<shared_ptr<PropertyGraphTable>> &alias_map_p)
	    : plan(plan_p), alias_map(alias_map_p), reader(plan_p.context, alias_map_p, plan_p.ServedPaths()),
	      last_level(plan_p.edges.size()), levels(last_level + 1), result_used(last_level + 1, false) {
	}

	unique_ptr<SelectNode> Build(unique_ptr<SelectNode> candidates, vector<unique_ptr<ParsedExpression>> column_list,
	                             vector<unique_ptr<ParsedExpression>> conditions) {
		for (auto &condition : conditions) {
			if (condition) {
				AddCondition(std::move(condition));
			}
		}
		for (auto &column : column_list) {
			AddColumn(std::move(column));
		}
		for (idx_t number = 1; number <= last_level; number++) {
			AddEndpoints(number);
		}
		auto node = std::move(candidates);
		node->where_clause = PGQMatchFunction::CreateWhereClause(levels[0].conditions);
		node->select_list = std::move(levels[0].columns);
		for (idx_t number = 1; number <= last_level; number++) {
			node = CreateResultQuery(CreateOperatorQuery(std::move(node), number), number);
		}
		return node;
	}

private:
	//! What the query after a number of operators evaluates: level 0 is the translated MATCH, the last level the
	//! outermost query
	struct LevelQuery {
		vector<unique_ptr<ParsedExpression>> columns;
		vector<unique_ptr<ParsedExpression>> conditions;
	};

	//! A condition is evaluated where the last element it reads is joined, and one that reads nothing at all, such as
	//! random() < 0.5, on the matches.
	void AddCondition(unique_ptr<ParsedExpression> condition) {
		auto reads = reader.Read(condition);
		idx_t level = 0;
		for (auto &element : reads.elements) {
			level = MaxValue(level, plan.Level(element));
		}
		if (reads.elements.empty() && !reads.other_relations && !reads.any_element) {
			level = last_level;
		}
		levels[level].conditions.push_back(std::move(condition));
	}

	//! COLUMNS is computed over the matches, so in the outermost query: a window function ranges over them, and
	//! MATCHNUM() is one. What a column reads of the elements joined before is carried there.
	void AddColumn(unique_ptr<ParsedExpression> column) {
		const auto name = OutputName(*column);
		auto reads = reader.Read(column);
		if (reads.replaceable) {
			for (auto &column_ref : reads.column_refs) {
				auto &element = column_ref.get()->Cast<ColumnRefExpression>().ColumnNames()[0];
				auto level = plan.Level(element.GetIdentifierName());
				if (level < last_level) {
					Carry(column_ref.get(), level);
				}
			}
		} else if (PGQContainsWindow(*column)) {
			throw NotImplementedException("A column of COLUMNS with a window function or MATCHNUM() and a subquery is "
			                              "not supported next to a quantified edge with duckpgq_path_finding_operator; "
			                              "set duckpgq_path_finding_operator = false");
		} else {
			// All elements are joined before the first operator, see PlanPathFindingOrder
			Carry(column, 0);
		}
		PGQReplacePathFunctions(column, plan.ServedPaths(), [&](const PGQPathFunctionCall &call) {
			const auto number = OperatorOfPath(call.path_variable);
			result_used[number] = true;
			return PathFunctionExpression(plan.edges[number - 1], number, call.function_name);
		});
		column->SetAlias(Identifier(name));
		levels[last_level].columns.push_back(std::move(column));
	}

	//! Evaluates [expression] in the query of [level] and replaces it by a reference to the column that hands it on
	void Carry(unique_ptr<ParsedExpression> &expression, idx_t level) {
		expression->SetAlias(Identifier());
		auto entry = carried_columns.emplace(expression->ToString(), string());
		auto &column_name = entry.first->second;
		if (entry.second) {
			column_name = NumberedColumn(PATH_FINDING_CARRIED_COLUMN, carried_columns.size());
			expression->SetAlias(Identifier(column_name));
			levels[level].columns.push_back(std::move(expression));
		}
		expression = DuckPGQSQL::ParseExpression(PairsColumn(column_name));
	}

	idx_t OperatorOfPath(const string &path_variable) const {
		for (idx_t number = 1; number <= last_level; number++) {
			if (StringUtil::CIEquals(plan.edges[number - 1].path_variable, path_variable)) {
				return number;
			}
		}
		throw InternalException("No path-finding operator searches the path %s", path_variable);
	}

	//! Adds the endpoints of operator [number] to the queries that join their tables
	void AddEndpoints(idx_t number) {
		auto &edge = plan.edges[number - 1];
		auto add_endpoint = [&](const string &binding, const string &column, const char *prefix) {
			levels[plan.Level(binding)].columns.push_back(
			    DuckPGQSQL::ParseExpression("CAST(" + DuckPGQSQL::Column(column, binding) + " AS BIGINT)",
			                                NumberedColumn(prefix, number), "DuckPGQ path-finding endpoint"));
		};
		add_endpoint(edge.source_binding, edge.source_column, PATH_FINDING_PAIR_SRC);
		if (!edge.reach) {
			add_endpoint(edge.destination_binding, edge.destination_column, PATH_FINDING_PAIR_DST);
		}
	}

	//! SELECT candidates.*, <operator> AS result FROM (node) candidates [, <endpoints of the edges>]
	unique_ptr<SelectNode> CreateOperatorQuery(unique_ptr<SelectNode> node, idx_t number) {
		auto &edge = plan.edges[number - 1];
		auto query = DuckPGQSQL::ParseSelect("SELECT " + DuckPGQSQL::Identifier(string(PATH_FINDING_CANDIDATES_ALIAS)) +
		                                         ".*, " + OperatorCallSQL(edge, number) + " AS " +
		                                         DuckPGQSQL::Identifier(NumberedColumn(PATH_FINDING_RESULT, number)),
		                                     "DuckPGQ path-finding operator projection");
		auto operator_node = unique_ptr_cast<QueryNode, SelectNode>(std::move(query->node));
		operator_node->from_table = CreateSubquery(std::move(node), PATH_FINDING_CANDIDATES_ALIAS);
		if (edge.endpoint_input) {
			PGQAppendCrossJoin(operator_node->from_table, std::move(edge.endpoint_input));
		}
		return operator_node;
	}

	//! The query over the result of operator [number]: it keeps the rows whose path has a length within the bounds,
	//! joins the vertices of this level, and hands on what the queries around it need
	unique_ptr<SelectNode> CreateResultQuery(unique_ptr<SelectNode> operator_node, idx_t number) {
		auto &edge = plan.edges[number - 1];
		auto &level = levels[number];
		auto node = make_uniq<SelectNode>();
		node->from_table = CreateSubquery(std::move(operator_node), PATH_FINDING_PAIRS_ALIAS);
		// Before the conditions and columns are consumed
		if (edge.reach && ReadsElement(level, edge.destination_binding)) {
			JoinReachedVertex(node->from_table, edge, number);
		}
		for (auto &element : plan.late_elements) {
			const bool reached = edge.reach && StringUtil::CIEquals(element.first, edge.destination_binding);
			if (element.second == number && !reached) {
				PGQAppendCrossJoin(node->from_table, DuckPGQSQL::ParseFromTableRef(DuckPGQSQL::TableRef(
				                                         *alias_map.at(element.first), element.first)));
			}
		}

		auto length_filter = PathLengthSQL(edge, number);
		if (edge.upper == NumericLimits<int64_t>::Maximum()) {
			length_filter += " >= " + std::to_string(edge.lower);
		} else {
			length_filter += " BETWEEN " + std::to_string(edge.lower) + " AND " + std::to_string(edge.upper);
		}
		level.conditions.push_back(DuckPGQSQL::ParseExpression(length_filter));
		node->where_clause = PGQMatchFunction::CreateWhereClause(level.conditions);

		if (number < last_level) {
			node->select_list.push_back(HandedOnColumns(edge, number));
		}
		for (auto &column : level.columns) {
			node->select_list.push_back(std::move(column));
		}
		return node;
	}

	//! The columns of the query inside, without the ones that only operator [number] needed: the next operator keeps
	//! its whole input in memory
	unique_ptr<ParsedExpression> HandedOnColumns(const PathFindingOperatorEdge &edge, idx_t number) const {
		std::ostringstream columns;
		columns << DuckPGQSQL::Identifier(string(PATH_FINDING_PAIRS_ALIAS)) << ".* EXCLUDE ("
		        << DuckPGQSQL::Identifier(NumberedColumn(PATH_FINDING_PAIR_SRC, number));
		if (!edge.reach) {
			columns << ", " << DuckPGQSQL::Identifier(NumberedColumn(PATH_FINDING_PAIR_DST, number));
		}
		if (!result_used[number]) {
			columns << ", " << DuckPGQSQL::Identifier(NumberedColumn(PATH_FINDING_RESULT, number));
		}
		columns << ")";
		return DuckPGQSQL::ParseExpression(columns.str());
	}

	bool ReadsElement(LevelQuery &level, const string &binding) const {
		return std::any_of(level.columns.begin(), level.columns.end(), [&](unique_ptr<ParsedExpression> &column) {
			return reader.Read(column).elements.count(binding) > 0;
		});
	}

	void JoinReachedVertex(unique_ptr<TableRef> &from_table, const PathFindingOperatorEdge &edge, idx_t number) const {
		auto &binding = edge.destination_binding;
		auto join = make_uniq<JoinRef>(JoinRefType::REGULAR);
		join->left = std::move(from_table);
		join->right = DuckPGQSQL::ParseFromTableRef(DuckPGQSQL::TableRef(*alias_map.at(binding), binding));
		join->condition = DuckPGQSQL::ParseExpression(
		    "CAST(" + DuckPGQSQL::Column(edge.destination_column, binding) +
		    " AS BIGINT) = " + PairsColumn(NumberedColumn(PATH_FINDING_RESULT, number)) + "[1]");
		from_table = std::move(join);
	}

	static unique_ptr<TableRef> CreateSubquery(unique_ptr<SelectNode> node, const char *alias) {
		auto statement = make_uniq<SelectStatement>();
		statement->node = std::move(node);
		return make_uniq<SubqueryRef>(std::move(statement), Identifier(alias));
	}

private:
	PathFindingOperatorPlan &plan;
	const case_insensitive_map_t<shared_ptr<PropertyGraphTable>> &alias_map;
	const PGQElementReader reader;
	const idx_t last_level;
	vector<LevelQuery> levels;
	//! Whether a column uses the result of operator [index], numbered from 1
	vector<bool> result_used;
	//! Expression as text -> the column that hands it on
	unordered_map<string, string> carried_columns;
};

} // namespace

unique_ptr<SelectNode> PGQMatchFunction::FinishPathFindingOperator(
    unique_ptr<SelectNode> final_select_node, vector<unique_ptr<ParsedExpression>> column_list,
    vector<unique_ptr<ParsedExpression>> conditions,
    const case_insensitive_map_t<shared_ptr<PropertyGraphTable>> &alias_map, PathFindingOperatorPlan &plan) {
	return PathFindingQueryBuilder(plan, alias_map)
	    .Build(std::move(final_select_node), std::move(column_list), std::move(conditions));
}

} // namespace duckdb
