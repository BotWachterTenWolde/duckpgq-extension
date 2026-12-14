//===----------------------------------------------------------------------===//
//                         DuckPGQ
//
// duckpgq/core/utils/loop_interrupt_check.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/main/client_context.hpp"

namespace duckdb {

//! Calls InterruptCheck every CHECK_INTERVAL steps of a loop, so that the query can be cancelled and
//! max_execution_time holds without a check on every step of an inner loop
class LoopInterruptCheck {
public:
	explicit LoopInterruptCheck(ClientContext &context) : context(context) {
	}

public:
	void Step() {
		if (++steps == CHECK_INTERVAL) {
			steps = 0;
			context.InterruptCheck();
		}
	}

private:
	static constexpr idx_t CHECK_INTERVAL = 1024;
	ClientContext &context;
	idx_t steps = 0;
};

} // namespace duckdb
