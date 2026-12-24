//===----------------------------------------------------------------------===//
//                         DuckPGQ
//
// duckpgq/core/functions/table/match_element_reads.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckpgq/common.hpp"
#include "duckpgq/parser/property_graph_table.hpp"
#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/parser/parsed_expression.hpp"

namespace duckdb {

class ClientContext;

//! What an expression of the translated MATCH reads, which decides in which of its queries it can be evaluated.
struct PGQElementReads {
	//! The element variables of which it names a column
	case_insensitive_set_t elements;
	//! It names a column of something else: a CTE or subquery of the translation, or an outer table of a lateral
	//! GRAPH_TABLE
	bool other_relations = false;
	//! It can read any element: it has a subquery, or an unqualified name that is a column of an element table. Such an
	//! expression only means the same where every element table is in scope.
	bool any_element = false;
	//! Whether column_refs are all the places where it reads a column, so that it can be evaluated elsewhere once they
	//! are replaced. Not so for a subquery, or a function called on a column (a.name.lower()), which the parser takes
	//! for a function in a schema.
	bool replaceable = true;
	//! The column references of the expression, in place; the parameters of lambdas are not among them
	vector<reference<unique_ptr<ParsedExpression>>> column_refs;
};

//! Finds what expressions read of the elements in element_tables. A call of a path function on one of path_variables
//! reads no element.
class PGQElementReader {
public:
	PGQElementReader(ClientContext &context_p,
	                 const case_insensitive_map_t<shared_ptr<PropertyGraphTable>> &element_tables_p,
	                 case_insensitive_set_t path_variables_p)
	    : context(context_p), element_tables(element_tables_p), path_variables(std::move(path_variables_p)) {
	}

	PGQElementReads Read(unique_ptr<ParsedExpression> &expression) const;

private:
	void Collect(unique_ptr<ParsedExpression> &expression, const case_insensitive_set_t &lambda_parameters,
	             PGQElementReads &reads) const;
	void CollectLambda(ParsedExpression &expression, const case_insensitive_set_t &lambda_parameters,
	                   PGQElementReads &reads) const;
	//! Records what a dotted name reads, given its first part
	void CollectName(const Identifier &first_name, PGQElementReads &reads) const;
	bool IsElementColumn(const Identifier &name) const;

private:
	ClientContext &context;
	const case_insensitive_map_t<shared_ptr<PropertyGraphTable>> &element_tables;
	case_insensitive_set_t path_variables;
};

//! Whether [expression] contains a window function, which is what MATCHNUM() is rewritten to: a number per row of
//! the query it is evaluated in.
bool PGQContainsWindow(const ParsedExpression &expression);

} // namespace duckdb
