#include "pg_conn.h"
#include "pg_auth.h"
#include "pg_errcodes.h"
#include "pg_io.h"
#include "pg_msg.h"
#include "pg_protocol.h"
#include "pg_query.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>

void pg_conn_init(PgConn *pc, const PgConfig *cfg, int is_local)
{
    memset(pc, 0, sizeof(*pc));
    pc->state         = PG_ST_STARTUP;
    pc->cfg           = cfg;
    pc->is_local      = is_local;
    pc->conn_id       = -1;
    pc->auth_deadline = pg_now() + PG_AUTH_TIMEOUT_SEC;
    pgbuf_init(&pc->out);
}

void pg_conn_release(PgConn *pc)
{
    if (!pc) return;
    pgbuf_free(&pc->out);
    memset(pc, 0, sizeof(*pc));
    pc->state   = PG_ST_CLOSED;
    pc->conn_id = -1;
}

void pg_conn_set_timeouts(int fd)
{
    struct timeval tv = { .tv_sec = PG_SOCKET_TIMEOUT_SEC, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

void pg_conn_fatal(PgConn *pc, int fd, const char *sqlstate,
                   const char *fmt, ...)
{
    char msg[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    pg_msg_error(&pc->out, "FATAL", sqlstate, msg);
    pg_flush(&pc->out, fd);
}

int pg_conn_check_timeout(PgConn *pc, int fd)
{
    if (pc->state != PG_ST_STARTUP && pc->state != PG_ST_AUTH_PASSWORD)
        return 0;
    if (pg_now() < pc->auth_deadline) return 0;

    pg_conn_fatal(pc, fd, SQLSTATE_QUERY_CANCELED,
                  "canceling authentication due to timeout");
    pc->state = PG_ST_CLOSED;
    return -1;
}

/* One packet from a client in PG_ST_STARTUP. */
static int service_startup(PgConn *pc, int fd, struct EngineState *eng)
{
    uint8_t  lenbuf[4];
    uint8_t  body[PG_MAX_STARTUP_BODY];

    if (pg_read_exact(fd, lenbuf, 4) != 0) return -1;
    uint32_t len = ((uint32_t)lenbuf[0] << 24) | ((uint32_t)lenbuf[1] << 16) |
                   ((uint32_t)lenbuf[2] << 8)  |  (uint32_t)lenbuf[3];

    /* Out of range, or not a startup packet at all (a TLS ClientHello
     * starts with 0x16, which reads as a huge length): close silently. */
    if (len < PG_MIN_STARTUP_LEN || len > MAX_STARTUP_PACKET_LENGTH) return -1;
    if (pg_read_exact(fd, body, len - 4) != 0) return -1;

    PgFirstPacket pkt;
    pg_startup_classify(body, len, pc->sent_ssl_reply, pc->sent_gss_reply, &pkt);

    switch (pkt.kind) {
    case PG_PKT_SSL_REQUEST:
        pc->sent_ssl_reply = 1;
        return pg_write_exact(fd, "N", 1);   /* one raw byte, not a message */

    case PG_PKT_GSS_REQUEST:
        pc->sent_gss_reply = 1;
        return pg_write_exact(fd, "N", 1);

    case PG_PKT_CANCEL:
        return -1;                           /* nothing to cancel; no reply */

    case PG_PKT_ERROR:
        pg_conn_fatal(pc, fd, pkt.err_sqlstate, "%s", pkt.err_message);
        return -1;

    case PG_PKT_STARTUP:
        break;
    }

    pc->proto_version = pkt.version;
    snprintf(pc->user, sizeof(pc->user), "%s", pkt.user);
    snprintf(pc->database, sizeof(pc->database), "%s", pkt.database);
    snprintf(pc->application_name, sizeof(pc->application_name), "%s",
             pkt.application_name);

    /* We speak 3.0 only: tell a newer client, or one asking for _pq_
     * options, then carry on as 3.0.  It goes out with whatever the login
     * sends next. */
    if (pkt.negotiate)
        pg_msg_negotiate_version(&pc->out, 0, pkt.pq_options,
                                 pkt.n_pq_options);

    return pg_auth_start(pc, fd, eng);
}

/* A Query message: read it, check it, run it. */
static int service_query(PgConn *pc, int fd, struct EngineState *eng,
                         uint32_t len)
{
    size_t n = len - 4;                    /* body: SQL and its NUL */
    char *sql = malloc(n ? n : 1);
    if (!sql) {
        pg_conn_fatal(pc, fd, SQLSTATE_INTERNAL_ERROR, "out of memory");
        return -1;
    }
    if (pg_read_exact(fd, sql, n) != 0) { free(sql); return -1; }

    /* The string must end with a NUL and have no other. */
    if (n < 1 || sql[n - 1] != '\0' || strlen(sql) != n - 1) {
        free(sql);
        pg_conn_fatal(pc, fd, SQLSTATE_PROTOCOL_VIOLATION,
                      "invalid message format");
        return -1;
    }

    int rc;
    if (n - 1 > PG_MAX_QUERY_LEN) {
        pg_msg_error(&pc->out, "ERROR", SQLSTATE_PROGRAM_LIMIT_EXCEEDED,
                     "query is too long (limit is 65535 bytes)");
        rc = pg_send_ready(pc, fd);
    } else {
        rc = pg_query_run(pc, fd, eng, sql);
    }
    free(sql);
    return rc;
}

/* The extended protocol is not written yet: the first message of that
 * family gets an error, and the rest are ignored until Sync. */
static int is_extended(uint8_t type)
{
    switch (type) {
    case PqMsg_Parse: case PqMsg_Bind: case PqMsg_Describe:
    case PqMsg_Execute: case PqMsg_Close: case PqMsg_Flush:
    case PqMsg_FunctionCall:
        return 1;
    default:
        return 0;
    }
}

/* One message from a logged-in client. */
static int service_ready(PgConn *pc, int fd, struct EngineState *eng)
{
    uint8_t  type;
    uint32_t len;
    if (pg_read_msg_header(fd, &type, &len) != 0) return -1;
    if (len < 4 || len > PG_MAX_MESSAGE_LEN) {
        pg_conn_fatal(pc, fd, SQLSTATE_PROTOCOL_VIOLATION,
                      "invalid message length");
        return -1;
    }

    if (type == PqMsg_Terminate) return -1;

    if (type == PqMsg_Sync) {
        if (pg_skip(fd, len - 4) != 0) return -1;
        pc->skip_to_sync = 0;
        return pg_send_ready(pc, fd);
    }

    if (pc->skip_to_sync) return pg_skip(fd, len - 4);

    if (type == PqMsg_Query) return service_query(pc, fd, eng, len);

    if (is_extended(type)) {
        if (pg_skip(fd, len - 4) != 0) return -1;
        pc->skip_to_sync = 1;
        pg_msg_error(&pc->out, "ERROR", SQLSTATE_FEATURE_NOT_SUPPORTED,
                     "the extended query protocol is not supported yet");
        return pg_flush(&pc->out, fd);
    }

    pg_conn_fatal(pc, fd, SQLSTATE_FEATURE_NOT_SUPPORTED,
                  "message type %d is not supported", type);
    return -1;
}

int pg_conn_service(PgConn *pc, int fd, struct EngineState *eng)
{
    int rc = -1;
    switch (pc->state) {
    case PG_ST_STARTUP:       rc = service_startup(pc, fd, eng); break;
    case PG_ST_AUTH_PASSWORD: rc = pg_auth_password(pc, fd, eng); break;
    case PG_ST_READY:         rc = service_ready(pc, fd, eng); break;
    case PG_ST_CLOSED:        break;
    }
    if (rc != 0) pc->state = PG_ST_CLOSED;
    return rc;
}
