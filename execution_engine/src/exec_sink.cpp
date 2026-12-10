/*
 * exec_sink.cpp — the helpers handlers use to report a result.
 */

#include "exec_sink.hpp"

#include <cstdarg>
#include <cstdio>
#include <vector>

int sink_ok(ExecContext *ectx, const char *tag, int64_t rows,
            const char *fmt, ...)
{
    char text[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    ResultSink *s = ectx->sink;
    return s->complete(s->ctx, tag, rows, text) == 0 ? MYDB_OK : MYDB_ERR;
}

int sink_errorf(ExecContext *ectx, int rc, const char *fmt, ...)
{
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    ResultSink *s = ectx->sink;
    s->error(s->ctx, rc, nullptr, msg, nullptr);
    return rc;
}

int sink_error_rc(ExecContext *ectx, int rc, const char *ctx)
{
    char msg[512];
    format_error_message(rc, msg, sizeof(msg), ctx);
    ResultSink *s = ectx->sink;
    s->error(s->ctx, rc, nullptr, msg, nullptr);
    return rc;
}

int sink_begin_text(ExecContext *ectx, const char *const *names, int n)
{
    std::vector<SinkColumn> cols(n);
    for (int i = 0; i < n; i++) cols[i] = { names[i], SINK_TEXT, -1 };
    ResultSink *s = ectx->sink;
    return s->begin_rows(s->ctx, cols.data(), n) == 0 ? MYDB_OK : MYDB_ERR;
}

int sink_text_row(ExecContext *ectx, const char *const *values, int n)
{
    std::vector<SinkCell> cells(n);
    for (int i = 0; i < n; i++)
        cells[i] = { values[i] ? values[i] : "", values[i] == nullptr };
    ResultSink *s = ectx->sink;
    return s->row(s->ctx, cells.data(), n) == 0 ? MYDB_OK : MYDB_ERR;
}

int sink_end_rows(ExecContext *ectx, const char *tag)
{
    ResultSink *s = ectx->sink;
    return s->complete(s->ctx, tag, -1, nullptr) == 0 ? MYDB_OK : MYDB_ERR;
}

int sink_text(ExecContext *ectx, const char *s)
{
    ResultSink *k = ectx->sink;
    return k->text(k->ctx, s) == 0 ? MYDB_OK : MYDB_ERR;
}

void SinkTable::set_headers(const std::vector<std::string> &h)
{
    cols_.clear();
    for (const auto &n : h) cols_.push_back({ n, SINK_TEXT, -1 });
}

SinkCol sink_col_of(const std::string &label, const ColumnDef &col)
{
    switch (col.type) {
    case TYPE_INT:      return { label, SINK_INT4,      -1 };
    case TYPE_DECIMAL:  return { label, SINK_NUMERIC,
                                 (int32_t)((col.max_len << 16) | col.scale) };
    case TYPE_VARCHAR:  return { label, SINK_VARCHAR,   (int32_t)col.max_len };
    case TYPE_BOOL:     return { label, SINK_BOOL,      -1 };
    case TYPE_DATE:     return { label, SINK_DATE,      -1 };
    case TYPE_DATETIME: return { label, SINK_TIMESTAMP, -1 };
    case TYPE_ENUM:
    default:            return { label, SINK_TEXT,      -1 };
    }
}

Cell cell_of(ExecContext *ectx, const Value &v, const ColumnDef &col)
{
    if (v.is_null) return Cell::Null();
    return ectx->sink->pg_style ? Cell(pg_value_to_text(v, col))
                                : Cell(value_to_str(v, col));
}

int SinkTable::emit()
{
    int n = (int)cols_.size();
    std::vector<SinkColumn> cols(n);
    for (int i = 0; i < n; i++)
        cols[i] = { cols_[i].name.c_str(), cols_[i].type, cols_[i].typmod };
    ResultSink *k = ectx_->sink;
    if (k->begin_rows(k->ctx, cols.data(), n) != 0) return MYDB_ERR;

    std::vector<SinkCell> cells(n);
    for (const auto &r : rows_) {
        for (int i = 0; i < n; i++) {
            if (i < (int)r.size())
                cells[i] = { r[i].text.c_str(), r[i].is_null ? 1 : 0 };
            else
                cells[i] = { "", 0 };
        }
        if (k->row(k->ctx, cells.data(), n) != 0) return MYDB_ERR;
    }
    return MYDB_OK;
}
