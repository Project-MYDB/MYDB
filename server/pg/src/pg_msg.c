#include "pg_msg.h"
#include "pg_protocol.h"

void pg_msg_error(PgBuf *b, const char *severity, const char *sqlstate,
                  const char *message)
{
    size_t at = pgbuf_begin(b, PqMsg_ErrorResponse);
    pgbuf_putbyte(b, 'S');  pgbuf_putstr(b, severity);
    pgbuf_putbyte(b, 'V');  pgbuf_putstr(b, severity);  /* never translated */
    pgbuf_putbyte(b, 'C');  pgbuf_putstr(b, sqlstate);
    pgbuf_putbyte(b, 'M');  pgbuf_putstr(b, message);
    pgbuf_putbyte(b, 0);                                /* end of fields */
    pgbuf_end(b, at);
}

#define PG_TYPE_TEXT_OID  25

void pg_msg_row_description_text(PgBuf *b, const char *column_name)
{
    size_t at = pgbuf_begin(b, PqMsg_RowDescription);
    pgbuf_put16(b, 1);                  /* one field                        */
    pgbuf_putstr(b, column_name);
    pgbuf_put32(b, 0);                  /* table OID: not a table column    */
    pgbuf_put16(b, 0);                  /* column number                    */
    pgbuf_put32(b, PG_TYPE_TEXT_OID);
    pgbuf_put16(b, -1);                 /* typlen: variable                 */
    pgbuf_put32(b, -1);                 /* typmod: none                     */
    pgbuf_put16(b, 0);                  /* format: text                     */
    pgbuf_end(b, at);
}

void pg_msg_data_row_text(PgBuf *b, const char *value, size_t len)
{
    size_t at = pgbuf_begin(b, PqMsg_DataRow);
    pgbuf_put16(b, 1);
    pgbuf_put32(b, (int32_t)len);
    pgbuf_putbytes(b, value, len);
    pgbuf_end(b, at);
}

void pg_msg_command_complete(PgBuf *b, const char *tag)
{
    size_t at = pgbuf_begin(b, PqMsg_CommandComplete);
    pgbuf_putstr(b, tag);
    pgbuf_end(b, at);
}

void pg_msg_empty_query(PgBuf *b)
{
    size_t at = pgbuf_begin(b, PqMsg_EmptyQueryResponse);
    pgbuf_end(b, at);
}

void pg_msg_negotiate_version(PgBuf *b, int32_t newest_minor,
                              const char *const *options, int n_options)
{
    size_t at = pgbuf_begin(b, PqMsg_NegotiateProtocolVersion);
    pgbuf_put32(b, newest_minor);
    pgbuf_put32(b, n_options);
    for (int i = 0; i < n_options; i++)
        pgbuf_putstr(b, options[i]);
    pgbuf_end(b, at);
}
