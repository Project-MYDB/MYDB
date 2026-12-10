#include "pg_query.h"
#include "pg_errcodes.h"
#include "pg_io.h"
#include "pg_msg.h"
#include "pg_protocol.h"

#include "engine.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

int pg_send_ready(PgConn *pc, int fd)
{
    size_t at = pgbuf_begin(&pc->out, PqMsg_ReadyForQuery);
    pgbuf_putbyte(&pc->out, 'I');
    pgbuf_end(&pc->out, at);
    return pg_flush(&pc->out, fd);
}

/* True if the string has no statement: only spaces and semicolons. */
static int is_blank(const char *s)
{
    for (; *s; s++)
        if (*s != ';' && !isspace((unsigned char)*s)) return 0;
    return 1;
}

/* The engine writes errors as "  Error: <text>"; keep just the text. */
static const char *error_text(char *s)
{
    while (isspace((unsigned char)*s)) s++;
    if (strncmp(s, "Error:", 6) == 0) {
        s += 6;
        while (isspace((unsigned char)*s)) s++;
    }
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1])) s[--n] = '\0';
    return n ? s : "statement failed";
}

int pg_query_run(PgConn *pc, int fd, struct EngineState *eng, const char *sql)
{
    if (is_blank(sql)) {
        pg_msg_empty_query(&pc->out);
        return pg_send_ready(pc, fd);
    }

    char *result = malloc(PG_MAX_QUERY_LEN + 1);
    if (!result) {
        pg_msg_error(&pc->out, "ERROR", SQLSTATE_INTERNAL_ERROR, "out of memory");
        return pg_send_ready(pc, fd);
    }
    result[0] = '\0';

    int rc = engine_execute_sql(eng, pc->conn_id, sql, result,
                                PG_MAX_QUERY_LEN + 1);
    if (rc == MYDB_OK) {
        pg_msg_row_description_text(&pc->out, "result");
        pg_msg_data_row_text(&pc->out, result, strlen(result));
        pg_msg_command_complete(&pc->out, "SELECT 1");
    } else {
        pg_msg_error(&pc->out, "ERROR", SQLSTATE_INTERNAL_ERROR,
                     error_text(result));
    }
    free(result);
    return pg_send_ready(pc, fd);
}
