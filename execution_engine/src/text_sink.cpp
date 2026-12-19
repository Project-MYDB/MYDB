/*
 * text_sink.cpp — TextSink: the MyDB client's text output.
 *
 * A result set is collected in a TableBuilder and printed when it is
 * finished (by the next begin_rows, by complete, or by error), because the
 * column widths depend on every row.
 */

#include "text_sink.hpp"

#include <string>
#include <vector>

TextSink::TextSink(char *out, size_t cap)
    : rb_(out, cap)
{
    if (out && cap > 0) out[0] = '\0';
    rs_.ctx        = this;
    rs_.pg_style   = 0;
    rs_.begin_rows = &TextSink::begin_rows;
    rs_.row        = &TextSink::row;
    rs_.complete   = &TextSink::complete;
    rs_.error      = &TextSink::error;
    rs_.text       = &TextSink::text;
    rs_.notice     = &TextSink::notice;
}

void TextSink::flush_table()
{
    if (!in_table_) return;
    tb_.render(rb_);
    tb_ = TableBuilder();
    in_table_ = false;
}

int TextSink::begin_rows(void *ctx, const SinkColumn *cols, int ncols)
{
    TextSink *t = static_cast<TextSink *>(ctx);
    t->flush_table();
    std::vector<std::string> headers;
    for (int i = 0; i < ncols; i++) headers.push_back(cols[i].name);
    t->tb_.set_headers(headers);
    t->in_table_ = true;
    return 0;
}

int TextSink::row(void *ctx, const SinkCell *cells, int ncols)
{
    TextSink *t = static_cast<TextSink *>(ctx);
    std::vector<std::string> r;
    for (int i = 0; i < ncols; i++)
        r.push_back(cells[i].is_null ? "NULL" : cells[i].text);
    t->tb_.add_row(r);
    return 0;
}

int TextSink::complete(void *ctx, const char *, int64_t, const char *text)
{
    TextSink *t = static_cast<TextSink *>(ctx);
    t->flush_table();
    if (text) t->rb_.append(text);
    return 0;
}

int TextSink::error(void *ctx, int, const char *, const char *message,
                    const char *detail)
{
    TextSink *t = static_cast<TextSink *>(ctx);
    t->flush_table();
    t->rb_.append("  Error: ");
    t->rb_.append(message);
    if (detail) {
        t->rb_.append(": ");
        t->rb_.append(detail);
    }
    return 0;
}

int TextSink::text(void *ctx, const char *s)
{
    TextSink *t = static_cast<TextSink *>(ctx);
    t->flush_table();
    t->rb_.append(s);
    return 0;
}

int TextSink::notice(void *, const char *, const char *)
{
    return 0;   /* the MyDB client has no notices */
}
