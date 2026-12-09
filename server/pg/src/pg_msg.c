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
