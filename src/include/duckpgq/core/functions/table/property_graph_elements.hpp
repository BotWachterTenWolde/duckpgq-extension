//===----------------------------------------------------------------------===//
//                         DuckPGQ
//
// duckpgq/core/functions/table/property_graph_elements.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once
#include "duckpgq/common.hpp"
#include "duckdb/function/table_function.hpp"

namespace duckdb {

//! duckpgq_property_graph_elements([graph]): one row per element table of the named graph, or of every graph the
//! connection sees when no name is given, with its labels, keys and properties. A supported description of the
//! graphs, so that clients do not have to read __duckpgq_internal.
class PropertyGraphElementsFunction {
public:
	static TableFunctionSet GetFunctionSet();

	struct BindData : public TableFunctionData {
		vector<vector<Value>> rows;
	};

	struct GlobalData : public GlobalTableFunctionState {
		idx_t offset = 0;
	};

	static unique_ptr<FunctionData> Bind(ClientContext &context, TableFunctionBindInput &input,
	                                     vector<LogicalType> &return_types, vector<Identifier> &names);

	static unique_ptr<GlobalTableFunctionState> Init(ClientContext &context, TableFunctionInitInput &input);

	static void Function(ClientContext &context, TableFunctionInput &data_p, DataChunk &output);
};

} // namespace duckdb
