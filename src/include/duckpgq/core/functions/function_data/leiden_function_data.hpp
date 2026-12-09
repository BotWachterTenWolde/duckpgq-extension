//===----------------------------------------------------------------------===//
//                         DuckPGQ
//
// duckpgq/core/functions/function_data/leiden_function_data.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once
#include "duckdb/main/client_context.hpp"
#include "duckpgq/common.hpp"

namespace duckdb {

struct LeidenFunctionData final : FunctionData {
	ClientContext &context;
	int32_t csr_id;
	double resolution;
	std::mutex state_lock;
	bool computed;
	//! The community of every vertex, indexed by rowid
	vector<int64_t> community;

	LeidenFunctionData(ClientContext &context, int32_t csr_id, double resolution);
	static unique_ptr<FunctionData> LeidenBind(BindScalarFunctionInput &input);

	unique_ptr<FunctionData> Copy() const override;
	bool Equals(const FunctionData &other_p) const override;
};

} // namespace duckdb
