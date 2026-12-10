/*
 * exec_engine_api.cpp — the single extern "C" entry point into the
 * execution engine.
 *
 * Called exclusively by engine_execute_sql() in engine/src/engine.c.
 * Validates pre-conditions, then delegates to exec_dispatch().
 *
 * This file intentionally stays thin.  All real logic lives in
 * dispatch.cpp and the per-statement handlers.
 */

#include "exec_engine_api.h"
#include "ast_executor.hpp"
#include "text_sink.hpp"

#include <cstdio>

extern "C" int exec_engine_execute_sink(ExecContext *ectx,
                                        ParserAST   *ast,
                                        ResultSink  *sink)
{
    if (!ectx || !ectx->conn || !ast || !sink) return MYDB_ERR;
    ectx->sink = sink;

    int rc;
    const ASTNode *node = parser_ast_node(ast);
    if (!ectx->conn->logged_in) {
        sink->error(sink->ctx, MYDB_ERR_PERM, nullptr, "not logged in", nullptr);
        rc = MYDB_ERR_PERM;
    } else if (!node) {
        sink->error(sink->ctx, MYDB_ERR, nullptr, "empty AST", nullptr);
        rc = MYDB_ERR;
    } else {
        rc = exec_dispatch(ectx, node, nullptr, 0);
    }
    ectx->sink = nullptr;
    return rc;
}

extern "C" int exec_engine_execute(ExecContext *ectx,
                                   ParserAST   *ast,
                                   char        *result_out,
                                   size_t       result_cap)
{
    if (!ectx || !ectx->conn || !ast || !result_out || result_cap == 0)
        return MYDB_ERR;

    /* The MyDB client's text goes through a TextSink onto result_out. */
    TextSink text(result_out, result_cap);
    return exec_engine_execute_sink(ectx, ast, text.sink());
}
