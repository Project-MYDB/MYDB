#pragma once
/*
 * ast_executor.hpp — internal per-statement handler declarations.
 *
 * Every SQL statement type has one handler function.  All handlers share
 * the same signature:
 *
 *   int exec_<stmt>(ExecContext *ectx, const <StmtType> *s);
 *
 * Responsibilities of each handler:
 *   - Report the result to ectx->sink (see exec_sink.hpp): a result set,
 *     a "complete" message, or an error.
 *   - Return a MYDB_* code (MYDB_OK on success).
 *   - Own its own auto-commit bracket for DML (using g_in_explicit_txn).
 *
 * The dispatcher in dispatch.cpp calls these; exec_engine_api.cpp calls
 * the dispatcher.  Nothing outside execution_engine touches these headers.
 */

extern "C" {
#include "common.h"
#include "relation_def.h"
#include "engine.h"
#include "pm_api.h"        /* PartitionCtx, pm_* wrappers, Row/Cursor (storage.h) */
#include "exec_context.h"  /* ExecContext — the handler's first parameter */
}
#include "AST.hpp"
#include "parser_api.hpp"

/* ------------------------------------------------------------------
 * Auto-commit state
 * Defined in tcl.cpp.  DML handlers read it to decide whether to
 * wrap their operation in their own begin/commit pair.
 * ------------------------------------------------------------------ */
extern bool g_in_explicit_txn;

/* ------------------------------------------------------------------
 * Dispatcher
 * ------------------------------------------------------------------ */
int exec_dispatch(ExecContext *ectx, const ASTNode *node);

/* ------------------------------------------------------------------
 * TCL  (src/tcl.cpp)
 * ------------------------------------------------------------------ */
int exec_tcl(ExecContext *ectx, const TransactionStatement *s);

/* ------------------------------------------------------------------
 * DDL  (src/ddl.cpp)
 * ------------------------------------------------------------------ */
int exec_create_table   (ExecContext *ectx, const CreateTableStatement    *s);
int exec_create_index   (ExecContext *ectx, const CreateIndexStatement    *s);
int exec_drop_table     (ExecContext *ectx, const DropTableStatement      *s);
int exec_create_database(ExecContext *ectx, const CreateDatabaseStatement *s);
int exec_drop_database  (ExecContext *ectx, const DropDatabaseStatement   *s);
int exec_use            (ExecContext *ectx, const UseStatement            *s);
int exec_show_tables    (ExecContext *ectx, const ShowTablesStatement     *s);
int exec_show_databases (ExecContext *ectx, const ShowDatabasesStatement  *s);
int exec_show_users     (ExecContext *ectx, const ShowUsersStatement      *s);
int exec_database       (ExecContext *ectx, const DatabaseStatement       *s);
int exec_show_grants    (ExecContext *ectx, const ShowGrantsStatement     *s);
int exec_describe_table     (ExecContext *ectx, const DescribeTableStatement     *s);
int exec_describe_schema    (ExecContext *ectx, const DescribeSchemaStatement    *s);
int exec_describe_partition (ExecContext *ectx, const DescribePartitionStatement *s);
int exec_disconnect         (ExecContext *ectx, const DisconnectStatement        *s);

/* ------------------------------------------------------------------
 * DML  (src/dml.cpp)
 * ------------------------------------------------------------------ */
int exec_insert(ExecContext *ectx, const InsertStatement *s);
int exec_update(ExecContext *ectx, const UpdateStatement *s);
int exec_delete(ExecContext *ectx, const DeleteStatement *s);

/* ------------------------------------------------------------------
 * DQL  (src/dql.cpp)
 * ------------------------------------------------------------------ */
int exec_select(ExecContext *ectx, const SelectStatement *s);

/* ------------------------------------------------------------------
 * Utility  (src/ddl.cpp)
 * ------------------------------------------------------------------ */
int exec_analyze_table(ExecContext *ectx, const AnalyzeTableStatement *s);

/* ------------------------------------------------------------------
 * User management  (src/ddl.cpp)
 * ------------------------------------------------------------------ */
int exec_create_user(ExecContext *ectx, const CreateUserStatement *s);
int exec_drop_user  (ExecContext *ectx, const DropUserStatement   *s);
int exec_alter_user (ExecContext *ectx, const AlterUserStatement  *s);
