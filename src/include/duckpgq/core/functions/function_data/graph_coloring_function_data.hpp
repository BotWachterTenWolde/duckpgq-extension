//===----------------------------------------------------------------------===//
//                         DuckPGQ
//
// duckpgq/core/functions/function_data/graph_coloring_function_data.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once
#include "duckdb/main/client_context.hpp"
#include "duckpgq/common.hpp"
#include "duckpgq/core/utils/memory_reservation.hpp"

namespace duckdb {

struct GraphColoringFunctionData final : FunctionData {
	int32_t csr_id;
	std::mutex state_lock;
	bool computed = false;
	//! The colour of every vertex, indexed by rowid
	vector<int64_t> color;
	//! The memory of color, counted against memory_limit
	DuckPGQMemoryReservation color_memory;

	explicit GraphColoringFunctionData(int32_t csr_id);
	static unique_ptr<FunctionData> GraphColoringBind(BindScalarFunctionInput &input);

	//! A copy that has not computed the colours yet; it computes them from the same CSR when it runs
	unique_ptr<FunctionData> Copy() const override;
	bool Equals(const FunctionData &other_p) const override;
};

} // namespace duckdb
