#include "duckpgq/core/parser/duckpgq_parser.hpp"

#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension_callback_manager.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/drop_statement.hpp"
#include "duckdb/parser/statement/extension_statement.hpp"
#include "duckpgq/core/functions/table/alter_property_graph.hpp"
#include "duckpgq/core/functions/table/create_property_graph.hpp"
#include "duckpgq/core/functions/table/drop_property_graph.hpp"
#include "duckpgq/core/utils/duckpgq_utils.hpp"
#include "duckpgq/parser/parsed_data/create_property_graph_info.hpp"
#include "duckpgq/parser/parsed_data/drop_property_graph_info.hpp"
#include "duckpgq_state.hpp"

namespace duckdb {

//! The table function that executes a graph-management statement the grammar extension wraps in an
//! ExtensionStatement. Queries containing GRAPH_TABLE are native SELECT statements and never reach this callback.
static TableFunction duckpgq_statement_function(SQLStatement &statement) {
	if (statement.type == StatementType::CREATE_STATEMENT) {
		auto &create_statement = statement.Cast<CreateStatement>();
		// ALTER PROPERTY GRAPH travels as a CreateStatement whose info derives from CreatePropertyGraphInfo.
		if (dynamic_cast<AlterPropertyGraphInfo *>(create_statement.info.get())) {
			return AlterPropertyGraphFunction();
		}
		if (dynamic_cast<CreatePropertyGraphInfo *>(create_statement.info.get())) {
			return CreatePropertyGraphFunction();
		}
	}
	if (statement.type == StatementType::DROP_STATEMENT) {
		return DropPropertyGraphFunction();
	}
	throw NotImplementedException("%s has not been implemented yet for DuckPGQ statements",
	                              StatementTypeToString(statement.type));
}

//! Whether the statement drops a graph that does not exist: it changes nothing, and the drop reports the missing graph
//! unless IF EXISTS was given, like DROP TABLE.
static bool duckpgq_drops_nothing(ClientContext &context, DuckPGQState &state, SQLStatement &statement) {
	if (statement.type != StatementType::DROP_STATEMENT) {
		return false;
	}
	auto &info = statement.Cast<DropStatement>().info->Cast<DropPropertyGraphInfo>();
	return !state.TryGetPropertyGraph(context, info.GetQualifiedName());
}

//! A graph-management statement changes __duckpgq_internal, which DuckPGQState::PersistPropertyGraphs writes on a
//! connection of its own when the transaction commits, in the default database of new connections. Rejects the
//! statement before it runs when that database is read-only, as DuckDB rejects a write to it, instead of failing at
//! commit after the session's graphs have changed.
static void duckpgq_check_writable(ClientContext &context, DuckPGQState &state, SQLStatement &statement) {
	auto &manager = DatabaseManager::Get(context);
	auto database_name = manager.GetDefaultDatabase();
	if (database_name.empty() || duckpgq_drops_nothing(context, state, statement)) {
		return;
	}
	auto database = manager.GetDatabase(context, database_name);
	if (database && database->IsReadOnly()) {
		throw InvalidInputException(
		    "Cannot execute statement of type \"%s\" on database \"%s\" which is attached in read-only mode!",
		    StatementTypeToString(statement.type), database_name.GetIdentifierName());
	}
}

ParserExtensionPlanResult duckpgq_plan(ParserExtensionInfo *, ClientContext &context,
                                       unique_ptr<ParserExtensionParseData> parse_data) {
	auto duckpgq_state = GetDuckPGQState(context);
	duckpgq_state->parse_data = std::move(parse_data);
	auto duckpgq_parse_data = dynamic_cast<DuckPGQParseData *>(duckpgq_state->parse_data.get());
	if (!duckpgq_parse_data) {
		throw BinderException("No DuckPGQ parse data found");
	}
	duckpgq_check_writable(context, *duckpgq_state, *duckpgq_parse_data->statement);
	ParserExtensionPlanResult result;
	result.function = duckpgq_statement_function(*duckpgq_parse_data->statement);
	result.requires_valid_transaction = true;
	result.return_type = StatementReturnType::QUERY_RESULT;
	return result;
}

//------------------------------------------------------------------------------
// Register functions
//------------------------------------------------------------------------------
void CorePGQParser::RegisterPGQParserExtension(ExtensionLoader &loader) {
	auto &db = loader.GetDatabaseInstance();
	auto &manager = ExtensionCallbackManager::Get(db);
	manager.Register(DuckPGQParserExtension());
}

} // namespace duckdb
