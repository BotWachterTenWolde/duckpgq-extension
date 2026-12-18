#include "duckpgq/core/functions/table/triangle_count.hpp"
#include "duckdb/function/table_function.hpp"

#include "duckpgq/core/utils/compressed_sparse_row.hpp"
#include <duckpgq/core/functions/table.hpp>
#include <duckpgq/core/utils/duckpgq_utils.hpp>

namespace duckdb {

unique_ptr<TableRef> TriangleCountFunction::TriangleCountBindReplace(ClientContext &context,
                                                                     TableFunctionBindInput &input) {
	auto edge_pg_entry = ValidateVertexAndEdgeTable(context, input, "triangle_count");

	auto csr_id = GetDuckPGQState(context)->NextCSRId();
	auto select_node = CreateSelectNode(edge_pg_entry, "triangle_count", "triangles", csr_id);

	auto cte = CreateUndirectedCSRCTE(edge_pg_entry, select_node, csr_id);
	return CreateTableFunctionSubquery(std::move(select_node), std::move(cte), "csr_cte", "triangle_count");
}

//------------------------------------------------------------------------------
// Register functions
//------------------------------------------------------------------------------
void CoreTableFunctions::RegisterTriangleCountTableFunction(ExtensionLoader &loader) {
	loader.RegisterFunction(TriangleCountFunction());
}

} // namespace duckdb
