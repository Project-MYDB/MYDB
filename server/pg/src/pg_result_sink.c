#include "pg_result_sink.h"
#include "pg_errcodes.h"
#include "pg_io.h"
#include "pg_msg.h"
#include "pg_protocol.h"

#include <stdio.h>
#include <string.h>

/* PostgreSQL type OIDs (pg_type.dat) and their sizes, as sent in
 * RowDescription. */
#define OID_BOOL       16
#define OID_INT8       20
#define OID_INT4       23
#define OID_TEXT       25
#define OID_VARCHAR  1043
#define OID_DATE     1082
#define OID_TIMESTAMP 1114
#define OID_NUMERIC  1700

/* PostgreSQL stores the declared length / precision in typmod with 4 added
 * (VARHDRSZ); -1 means "none". */
#define VARHDRSZ  4

static void type_of(const SinkColumn *c, int32_t *oid, int16_t *len,
                    int32_t *typmod)
{
    *typmod = -1;
    switch (c->type) {
    case SINK_INT4:      *oid = OID_INT4;      *len = 4;  break;
    case SINK_INT8:      *oid = OID_INT8;      *len = 8;  break;
    case SINK_BOOL:      *oid = OID_BOOL;      *len = 1;  break;
    case SINK_DATE:      *oid = OID_DATE;      *len = 4;  break;
    case SINK_TIMESTAMP: *oid = OID_TIMESTAMP; *len = 8;  break;
    case SINK_NUMERIC:
        *oid = OID_NUMERIC; *len = -1;
        if (c->typmod >= 0) *typmod = c->typmod + VARHDRSZ;
        break;
    case SINK_VARCHAR:
        *oid = OID_VARCHAR; *len = -1;
        if (c->typmod >= 0) *typmod = c->typmod + VARHDRSZ;
        break;
    case SINK_TEXT:
    default:             *oid = OID_TEXT;      *len = -1; break;
    }
}

/* Send what has piled up once it is large enough. */
static int flush_if_large(PgSink *s)
{
    if (s->out->len < PG_SINK_FLUSH_AT) return 0;
    if (pg_flush(s->out, s->fd) != 0) { s->failed = 1; return -1; }
    return 0;
}

static int sink_begin_rows(void *ctx, const SinkColumn *cols, int ncols)
{
    PgSink *s = ctx;
    if (s->failed) return -1;
    s->sets++;
    if (s->sets > 1) return 0;        /* only the first result set is sent */

    s->ncols = ncols;
    s->nrows = 0;
    size_t at = pgbuf_begin(s->out, PqMsg_RowDescription);
    pgbuf_put16(s->out, (int16_t)ncols);
    for (int i = 0; i < ncols; i++) {
        int32_t oid, typmod;
        int16_t len;
        type_of(&cols[i], &oid, &len, &typmod);
        pgbuf_putstr(s->out, cols[i].name ? cols[i].name : "?column?");
        pgbuf_put32(s->out, 0);        /* table OID: not a table column   */
        pgbuf_put16(s->out, 0);        /* column number                   */
        pgbuf_put32(s->out, oid);
        pgbuf_put16(s->out, len);
        pgbuf_put32(s->out, typmod);
        pgbuf_put16(s->out, 0);        /* format: text                    */
    }
    pgbuf_end(s->out, at);
    return flush_if_large(s);
}

static int sink_row(void *ctx, const SinkCell *cells, int ncols)
{
    PgSink *s = ctx;
    if (s->failed) return -1;
    if (s->sets != 1) return 0;        /* a dropped result set */

    size_t at = pgbuf_begin(s->out, PqMsg_DataRow);
    pgbuf_put16(s->out, (int16_t)ncols);
    for (int i = 0; i < ncols; i++) {
        if (cells[i].is_null) {
            pgbuf_put32(s->out, -1);   /* NULL: no bytes follow */
        } else {
            size_t n = strlen(cells[i].text);
            pgbuf_put32(s->out, (int32_t)n);
            pgbuf_putbytes(s->out, cells[i].text, n);   /* no trailing NUL */
        }
    }
    pgbuf_end(s->out, at);
    s->nrows++;
    return flush_if_large(s);
}

static int sink_complete(void *ctx, const char *tag, int64_t rows,
                         const char *text)
{
    PgSink *s = ctx;
    (void)text;                        /* only the MyDB client prints it */
    if (s->failed) return -1;

    char t[128];
    if (strcmp(tag, "INSERT") == 0)
        snprintf(t, sizeof(t), "INSERT 0 %lld", (long long)(rows < 0 ? 0 : rows));
    else if (strcmp(tag, "SELECT") == 0)
        snprintf(t, sizeof(t), "SELECT %lld", (long long)s->nrows);
    else if (strcmp(tag, "SHOW") == 0)
        snprintf(t, sizeof(t), "SHOW");
    else if (rows >= 0)
        snprintf(t, sizeof(t), "%s %lld", tag, (long long)rows);
    else
        snprintf(t, sizeof(t), "%s", tag);

    pg_msg_command_complete(s->out, t);
    return flush_if_large(s);
}

static int sink_error(void *ctx, int mydb_rc, const char *sqlstate,
                      const char *message, const char *detail)
{
    PgSink *s = ctx;
    (void)mydb_rc;                     /* mapped to a SQLSTATE in milestone 5 */
    (void)detail;
    if (s->failed) return -1;

    pg_msg_error(s->out, "ERROR", sqlstate ? sqlstate : SQLSTATE_INTERNAL_ERROR,
                 message ? message : "statement failed");
    s->sent_error = 1;
    return flush_if_large(s);
}

static int sink_text(void *ctx, const char *text)
{
    (void)ctx; (void)text;             /* MyDB client only */
    return 0;
}

static int sink_notice(void *ctx, const char *sqlstate, const char *message)
{
    (void)ctx; (void)sqlstate; (void)message;
    return 0;
}

void pg_sink_init(PgSink *s, PgBuf *out, int fd)
{
    memset(s, 0, sizeof(*s));
    s->out = out;
    s->fd  = fd;
    s->base.ctx        = s;
    s->base.pg_style   = 1;
    s->base.begin_rows = sink_begin_rows;
    s->base.row        = sink_row;
    s->base.complete   = sink_complete;
    s->base.error      = sink_error;
    s->base.text       = sink_text;
    s->base.notice     = sink_notice;
}
