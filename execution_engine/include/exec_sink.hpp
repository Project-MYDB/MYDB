#pragma once
/*
 * exec_sink.hpp — what a statement handler calls to report its result.
 *
 * These wrap ectx->sink (see result_sink.h).  Each returns the code the
 * handler should return.
 */

#include <string>
#include <utility>
#include <vector>

#include "ast_executor.hpp"
#include "result_fmt.hpp"
#include "result_sink.h"

/* Success without a result set.  `fmt` is the message the MyDB client
 * prints ("OK  1 row affected"); `tag` / `rows` are for PgSink.
 * Returns MYDB_OK (MYDB_ERR if the sink failed). */
int sink_ok(ExecContext *ectx, const char *tag, int64_t rows,
            const char *fmt, ...) __attribute__((format(printf, 4, 5)));

/* Failure.  `message` has no "Error:" prefix.  Returns `rc`. */
int sink_errorf(ExecContext *ectx, int rc, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

/* Failure described by a MYDB_* code and an optional context, worded like
 * format_error().  Returns `rc`. */
int sink_error_rc(ExecContext *ectx, int rc, const char *ctx);

/* Text for the MyDB client only, between two result sets. */
int sink_text(ExecContext *ectx, const char *s);

/* One value of a row: its text, or SQL NULL.  The MyDB client prints a
 * NULL as "NULL"; PgSink sends it as length -1.  A string or C string
 * converts to a non-NULL Cell, so `{"a", std::to_string(n)}` works. */
struct Cell {
    std::string text;
    bool        is_null = false;
    Cell() = default;
    Cell(std::string t) : text(std::move(t)) {}
    Cell(const char *t) : text(t) {}
    static Cell Null() { Cell c; c.is_null = true; return c; }
};

/* A column's label and type for SinkTable. */
struct SinkCol {
    std::string name;
    SinkType    type   = SINK_TEXT;
    int32_t     typmod = -1;
};

/* The column of a table, as the sink sees it. */
SinkCol sink_col_of(const std::string &label, const ColumnDef &col);

/* The text of `v` for the sink's style (see ResultSink.pg_style), or a
 * NULL Cell. */
Cell cell_of(ExecContext *ectx, const Value &v, const ColumnDef &col);

/* A result set, built the way TableBuilder was: set the columns (or just
 * the headers, for text columns), add rows, then emit() sends them to the
 * sink.  End the statement with sink_end_rows(). */
class SinkTable {
public:
    explicit SinkTable(ExecContext *ectx) : ectx_(ectx) {}
    void set_headers(const std::vector<std::string> &h);
    void set_columns(const std::vector<SinkCol> &c) { cols_ = c; }
    void add_row(const std::vector<Cell> &r)        { rows_.push_back(r); }
    int  emit();
private:
    ExecContext                *ectx_;
    std::vector<SinkCol>        cols_;
    std::vector<std::vector<Cell>> rows_;
};

/* Start a result set of text columns (SHOW, DESCRIBE). */
int sink_begin_text(ExecContext *ectx, const char *const *names, int n);

/* One row of text values; NULL marks SQL NULL. */
int sink_text_row(ExecContext *ectx, const char *const *values, int n);

/* End a result set: complete() with no message. */
int sink_end_rows(ExecContext *ectx, const char *tag);
