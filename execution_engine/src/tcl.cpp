/*
 * tcl.cpp — BEGIN / COMMIT / ROLLBACK handlers.
 *
 * Also owns g_in_explicit_txn — the flag DML handlers read to decide
 * whether to wrap their operation in their own transaction.
 *
 * Rules enforced here:
 *   BEGIN    — rejected if a transaction is already open.
 *   COMMIT   — rejected if no transaction is active.
 *   ROLLBACK — rejected if no transaction is active.
 *
 * On COMMIT or ROLLBACK failure we still clear g_in_explicit_txn
 * because the transaction is dead regardless of what the storage
 * layer did — leaving the flag set would block every future BEGIN.
 *
 * Design 3 output: "OK  BEGIN/COMMIT/ROLLBACK".
 * Errors:          "  Error: ..."
 */

#include "ast_executor.hpp"
#include "exec_sink.hpp"

/* Defined here; declared extern in ast_executor.hpp so every other
 * .cpp file that includes ast_executor.hpp can read and test this flag. */
bool g_in_explicit_txn = false;

int exec_tcl(ExecContext *ectx, const TransactionStatement *s,
             char *, size_t)
{
    int rc;

    switch (s->command) {

    case TransactionCommand::BEGIN:
        if (g_in_explicit_txn)
            return sink_errorf(ectx, MYDB_ERR,
                               "there is already an open transaction");
        rc = pm_begin(ectx->partition);
        if (rc != MYDB_OK)
            return sink_errorf(ectx, rc, "pm_begin failed (rc=%d)", rc);
        g_in_explicit_txn = true;
        return sink_ok(ectx, "BEGIN", -1, "OK  BEGIN");

    case TransactionCommand::COMMIT:
        if (!g_in_explicit_txn)
            return sink_errorf(ectx, MYDB_ERR_NO_TXN, "no active transaction");
        rc = pm_commit(ectx->partition);
        g_in_explicit_txn = false;   /* clear even on error — txn is dead */
        if (rc != MYDB_OK)
            return sink_errorf(ectx, rc, "commit failed (rc=%d)", rc);
        return sink_ok(ectx, "COMMIT", -1, "OK  COMMIT");

    case TransactionCommand::ROLLBACK:
        if (!g_in_explicit_txn)
            return sink_errorf(ectx, MYDB_ERR_NO_TXN, "no active transaction");
        rc = pm_rollback(ectx->partition);
        g_in_explicit_txn = false;
        if (rc != MYDB_OK)
            return sink_errorf(ectx, rc, "rollback failed (rc=%d)", rc);
        return sink_ok(ectx, "ROLLBACK", -1, "OK  ROLLBACK");

    default:
        return sink_errorf(ectx, MYDB_ERR, "unknown transaction command");
    }
}
