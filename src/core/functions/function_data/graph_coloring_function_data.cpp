#include "duckpgq/core/functions/function_data/graph_coloring_function_data.hpp"

#include "duckdb/execution/expression_executor.hpp"

#include <duckpgq/core/utils/duckpgq_utils.hpp>

namespace duckdb {

GraphColoringFunctionData::GraphColoringFunctionData(int32_t csr_id) : csr_id(csr_id) {
}

unique_ptr<FunctionData> GraphColoringFunctionData::GraphColoringBind(BindScalarFunctionInput &input) {
	auto &context = input.GetClientContext();
	auto &arguments = input.GetArguments();
	if (!arguments[0]->IsFoldable()) {
		throw InvalidInputException("Id must be constant.");
	}

	int32_t csr_id = ExpressionExecutor::EvaluateScalar(context, *arguments[0]).GetValue<int32_t>();
	GetDuckPGQState(context)->csr_to_delete.insert(csr_id);
	return make_uniq<GraphColoringFunctionData>(csr_id);
}

unique_ptr<FunctionData> GraphColoringFunctionData::Copy() const {
	return make_uniq<GraphColoringFunctionData>(csr_id);
}

bool GraphColoringFunctionData::Equals(const FunctionData &other_p) const {
	auto &other = other_p.Cast<GraphColoringFunctionData>();
	return csr_id == other.csr_id;
}

} // namespace duckdb
