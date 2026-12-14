//===----------------------------------------------------------------------===//
//                         DuckPGQ
//
// duckpgq/core/functions/function_data/k_core_function_data.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once
#include "duckdb/main/client_context.hpp"
#include "duckpgq/common.hpp"
#include "duckpgq/core/utils/memory_reservation.hpp"

namespace duckdb {

struct KCoreFunctionData final : FunctionData {
	ClientContext &context;
	int32_t csr_id;
	std::mutex k_core_lock;
	std::atomic<bool> computed;
	// The core number of each vertex, indexed by its position in the CSR.
	vector<int64_t> core_numbers;
	//! The bytes of core_numbers, counted against memory_limit.
	DuckPGQMemoryReservation memory;

	KCoreFunctionData(ClientContext &context, int32_t csr_id);

	static unique_ptr<FunctionData> KCoreBind(BindScalarFunctionInput &input);

	unique_ptr<FunctionData> Copy() const override;
	bool Equals(const FunctionData &other_p) const override;
};

} // namespace duckdb
