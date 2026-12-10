#pragma once
/*
 * text_sink.hpp — the ResultSink behind the MyDB client's text output.
 *
 * Writes into a caller's buffer exactly what the executor used to write
 * itself: "OK  ..." for statements, "  Error: ..." for failures, and the
 * aligned table with its "(N rows)" footer for result sets.
 */

#include <cstddef>
#include <cstdint>

#include "result_fmt.hpp"
#include "result_sink.h"

class TextSink {
public:
    /* Output is written to out[0..cap); out is NUL-terminated at once. */
    TextSink(char *out, size_t cap);

    TextSink(const TextSink &)            = delete;
    TextSink &operator=(const TextSink &) = delete;

    ResultSink *sink() { return &rs_; }

private:
    static int begin_rows(void *ctx, const SinkColumn *cols, int ncols);
    static int row(void *ctx, const SinkCell *cells, int ncols);
    static int complete(void *ctx, const char *tag, int64_t rows,
                        const char *text);
    static int error(void *ctx, int rc, const char *sqlstate,
                     const char *message, const char *detail);
    static int text(void *ctx, const char *s);
    static int notice(void *ctx, const char *sqlstate, const char *message);

    /* Print the result set being collected, if any. */
    void flush_table();

    ResultSink   rs_;
    ResultBuf    rb_;
    TableBuilder tb_;
    bool         in_table_ = false;
};
