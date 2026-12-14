#include "duckpgq/core/functions/table/k_hop_neighborhood.hpp"
#include "duckdb/function/table_function.hpp"

#include <duckpgq/core/functions/table.hpp>
#include <duckpgq/core/utils/compressed_sparse_row.hpp>
#include <duckpgq/core/utils/duckpgq_sql.hpp>
#include <duckpgq/core/utils/duckpgq_utils.hpp>

namespace duckdb {

unique_ptr<TableRef> KHopNeighborhoodFunction::KHopNeighborhoodBindReplace(ClientContext &context,
                                                                           TableFunctionBindInput &input) {
	for (idx_t i = 0; i < 3; i++) {
		if (input.inputs[i].IsNull()) {
			throw InvalidInputException("k_hop_neighborhood: the graph and labels must not be NULL");
		}
	}
	auto pg_name = StringValue::Get(input.inputs[0]);
	auto node_table = StringUtil::Lower(StringValue::Get(input.inputs[1]));
	auto edge_table = StringUtil::Lower(StringValue::Get(input.inputs[2]));
	auto &source_key = input.inputs[3];
	if (source_key.IsNull()) {
		throw InvalidInputException("k_hop_neighborhood: the source vertex must not be NULL");
	}
	auto &k = input.inputs[4];
	if (k.IsNull() || k.GetValue<int64_t>() < 0) {
		throw InvalidInputException("k_hop_neighborhood: k must be a non-negative number of hops");
	}

	auto edge_pg_entry = ValidateSourceNodeAndEdgeTable(context, pg_name, node_table, edge_table);
	if (!edge_pg_entry->source_pg_table->SameTableIdentity(*edge_pg_entry->destination_pg_table)) {
		throw InvalidInputException("k_hop_neighborhood: edge table %s connects two different vertex tables; its "
		                            "source and destination must be the same vertex table",
		                            edge_table);
	}

	auto csr_id = GetDuckPGQState(context)->NextCSRId();
	auto cte = CreateDirectedCSRCTE(edge_pg_entry, "src", "edge", "dst", csr_id);

	// One call answers the whole neighbourhood as a list, which is unnested and joined back to the vertex keys.
	auto &vertex_table = *edge_pg_entry->source_pg_table;
	auto &key = edge_pg_entry->source_pk[0];
	std::ostringstream query;
	query << "SELECT " << DuckPGQSQL::Column(key, string("__v")) << ", "
	      << DuckPGQSQL::Column(string("hops"), string("__n")) << " FROM (SELECT unnest(k_hop_neighborhood(" << csr_id
	      << ", (SELECT " << DuckPGQSQL::Column(string("rowid"), string("__src")) << " FROM "
	      << DuckPGQSQL::TableRef(vertex_table, string("__src")) << " WHERE "
	      << DuckPGQSQL::Column(key, string("__src")) << " = " << source_key.ToSQLString() << "), add("
	      << k.GetValue<int64_t>() << ", " << DuckPGQSQL::Column(string("temp"), string("__x"))
	      << ")), recursive := true) FROM " << DuckPGQSQL::CSRCountTableRef("csr_cte", "__x") << ") AS __n JOIN "
	      << DuckPGQSQL::TableRef(vertex_table, string("__v")) << " ON "
	      << DuckPGQSQL::Column(string("rowid"), string("__v")) << " = "
	      << DuckPGQSQL::Column(string("vertex"), string("__n"));
	auto select_statement = DuckPGQSQL::ParseSelect(query.str());
	auto select_node = unique_ptr_cast<QueryNode, SelectNode>(std::move(select_statement->node));

	return CreateTableFunctionSubquery(std::move(select_node), std::move(cte), "csr_cte", "k_hop_neighborhood");
}

//------------------------------------------------------------------------------
// Register functions
//------------------------------------------------------------------------------
void CoreTableFunctions::RegisterKHopNeighborhoodTableFunction(ExtensionLoader &loader) {
	loader.RegisterFunction(KHopNeighborhoodFunction());
}

} // namespace duckdb
