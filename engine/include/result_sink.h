#ifndef MYDB_RESULT_SINK_H
#define MYDB_RESULT_SINK_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * result_sink.h — where the executor sends the result of a statement.
 *
 * The executor no longer writes formatted text.  It reports what it found
 * to a ResultSink, and the sink decides how to show it:
 *
 *   TextSink  builds the aligned text the MyDB client prints
 *             (execution_engine/src/text_sink.cpp)
 *   PgSink    writes PostgreSQL RowDescription / DataRow / CommandComplete
 *
 * A statement calls exactly one of complete() or error().  A statement that
 * returns rows calls begin_rows() once (or once per result set), then row()
 * for every row, then complete().
 *
 * A callback returns 0, or non-zero if the output failed (for example the
 * socket broke); the executor then stops and returns.
 */

/* What a column holds.  The sink maps these to its own types (for PgSink:
 * the PostgreSQL type OIDs). */
typedef enum {
    SINK_TEXT = 0,      /* SHOW / DESCRIBE columns, labels               */
    SINK_INT4,          /* INT, integer expressions                      */
    SINK_INT8,          /* COUNT, SUM of INT                             */
    SINK_NUMERIC,       /* DECIMAL, AVG                                  */
    SINK_VARCHAR,       /* VARCHAR(n)                                    */
    SINK_BOOL,
    SINK_DATE,
    SINK_TIMESTAMP      /* DATETIME                                      */
} SinkType;

typedef struct {
    const char *name;     /* column label: alias, or the column's name   */
    SinkType    type;
    int32_t     typmod;   /* VARCHAR(n): n;  DECIMAL(p,s): (p << 16) | s;
                             otherwise -1                                */
} SinkColumn;

/* One value of a row, already written as text in the style the sink asked
 * for with ResultSink.pg_style.  `text` is NUL-terminated; it is ignored
 * when is_null is set. */
typedef struct {
    const char *text;
    int         is_null;
} SinkCell;

typedef struct ResultSink {
    void *ctx;

    /* 0: values are written the way the MyDB client prints them
     *    (dates as DD-MM-YYYY, booleans as true / false).
     * 1: values are written the way PostgreSQL does (ISO dates, t / f). */
    int pg_style;

    /* Start a result set.  `ncols` may be 0. */
    int (*begin_rows)(void *ctx, const SinkColumn *cols, int ncols);

    /* One row of the current result set; `ncols` matches begin_rows. */
    int (*row)(void *ctx, const SinkCell *cells, int ncols);

    /* The statement succeeded.
     *   tag   what PostgreSQL calls it: "SELECT", "INSERT", "CREATE TABLE"
     *   rows  rows returned or changed; -1 if the tag carries no count
     *         (for SELECT the sink uses the rows it was given)
     *   text  the message the MyDB client prints, e.g. "OK  1 row affected";
     *         NULL after a result set.  PgSink ignores it. */
    int (*complete)(void *ctx, const char *tag, int64_t rows, const char *text);

    /* The statement failed (instead of complete).  `message` has no
     * "Error:" prefix.  `sqlstate` is a 5-character code, or NULL to derive
     * it from `mydb_rc`.  `detail` may be NULL. */
    int (*error)(void *ctx, int mydb_rc, const char *sqlstate,
                 const char *message, const char *detail);

    /* Text for the MyDB client only: a blank line or a title between two
     * result sets of one statement.  Other sinks ignore it. */
    int (*text)(void *ctx, const char *s);

    /* A warning that does not fail the statement. */
    int (*notice)(void *ctx, const char *sqlstate, const char *message);
} ResultSink;

#ifdef __cplusplus
}
#endif

#endif /* MYDB_RESULT_SINK_H */
