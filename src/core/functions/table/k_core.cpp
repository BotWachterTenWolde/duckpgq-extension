#include "duckpgq/core/functions/table/k_core.hpp"
#include "duckdb/function/table_function.hpp"

#include "duckpgq/core/utils/compressed_sparse_row.hpp"
#include <duckpgq/core/functions/table.hpp>
#include <duckpgq/core/utils/duckpgq_utils.hpp>

namespace duckdb {

unique_ptr<TableRef> KCoreFunction::KCoreBindReplace(ClientContext &context, TableFunctionBindInput &input) {
	auto pg_name = StringUtil::Lower(StringValue::Get(input.inputs[0]));
	auto node_label = StringUtil::Lower(StringValue::Get(input.inputs[1]));
	auto edge_label = StringUtil::Lower(StringValue::Get(input.inputs[2]));

	auto duckpgq_state = GetDuckPGQState(context);
	auto pg_info = GetPropertyGraphInfo(duckpgq_state, pg_name);
	auto edge_pg_entry = ValidateSourceNodeAndEdgeTable(pg_info, node_label, edge_label);

	auto select_node = CreateSelectNode(edge_pg_entry, "k_core", "core_number");

	auto cte = CreateUndirectedCSRCTE(edge_pg_entry, select_node);
	return CreateTableFunctionSubquery(std::move(select_node), std::move(cte), "csr_cte", "k_core");
}

//------------------------------------------------------------------------------
// Register functions
//------------------------------------------------------------------------------
void CoreTableFunctions::RegisterKCoreTableFunction(ExtensionLoader &loader) {
	loader.RegisterFunction(KCoreFunction());
}

} // namespace duckdb
