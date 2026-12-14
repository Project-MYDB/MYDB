#include "pg_auth.h"
#include "pg_errcodes.h"
#include "pg_io.h"
#include "pg_msg.h"
#include "pg_protocol.h"

#include "crypto.h"
#include "engine.h"

#include <stdio.h>
#include <string.h>

/* Clients parse the leading number into PQserverVersion(); psql warns when
 * its own major version differs, so match the psql you test with. */
#define PG_SERVER_VERSION  "17.0 (MyDB 1.0)"

/* The user created by engine_bootstrap has user_id 1. */
#define ROOT_USER_ID  1

static void param(PgBuf *b, const char *name, const char *value)
{
    size_t at = pgbuf_begin(b, PqMsg_ParameterStatus);
    pgbuf_putstr(b, name);
    pgbuf_putstr(b, value);
    pgbuf_end(b, at);
}

/* The engine session `conn_id` is open and the client has proved who it is:
 * send AuthenticationOk, the parameters clients read, BackendKeyData and
 * ReadyForQuery, all in one write. */
static int finish_login(PgConn *pc, int fd, struct EngineState *eng,
                        int conn_id)
{
    pc->conn_id = conn_id;

    size_t at = pgbuf_begin(&pc->out, PqMsg_AuthenticationRequest);
    pgbuf_put32(&pc->out, AUTH_REQ_OK);
    pgbuf_end(&pc->out, at);

    /* PostgreSQL database = MyDB schema.  A missing name, the user's own
     * name and "postgres" (what clients default to) mean no schema yet; the
     * user then runs USE.  The error follows AuthenticationOk, as in
     * PostgreSQL, so that it does not reveal which databases exist to
     * someone who has not logged in. */
    const char *db = pc->database;
    if (db[0] != '\0' && strcmp(db, pc->user) != 0 && strcmp(db, "postgres") != 0 &&
        engine_use_schema(eng, conn_id, db) != MYDB_OK) {
        engine_logout(eng, conn_id);
        pc->conn_id = -1;
        pg_conn_fatal(pc, fd, SQLSTATE_INVALID_CATALOG_NAME,
                      "database \"%s\" does not exist", db);
        return -1;
    }

    param(&pc->out, "server_version", PG_SERVER_VERSION);
    param(&pc->out, "server_encoding", "UTF8");
    param(&pc->out, "client_encoding", "UTF8");
    param(&pc->out, "DateStyle", "ISO, MDY");        /* psycopg2 checks this */
    param(&pc->out, "IntervalStyle", "postgres");
    param(&pc->out, "TimeZone", "UTC");
    param(&pc->out, "integer_datetimes", "on");
    param(&pc->out, "standard_conforming_strings", "on");
    param(&pc->out, "is_superuser",
          eng->conn_pool.conns[conn_id].user_id == ROOT_USER_ID ? "on" : "off");
    param(&pc->out, "session_authorization", pc->user);
    param(&pc->out, "application_name", pc->application_name);
    param(&pc->out, "default_transaction_read_only", "off");
    param(&pc->out, "in_hot_standby", "off");
    param(&pc->out, "scram_iterations", "4096");

    /* Nothing can be cancelled (one statement runs at a time), but some
     * drivers warn without it.  The pid only has to be unique per live
     * session. */
    uint8_t secret[4];
    if (crypto_random_bytes(secret, sizeof(secret)) != MYDB_OK) {
        engine_logout(eng, conn_id);
        pc->conn_id = -1;
        pg_conn_fatal(pc, fd, SQLSTATE_INTERNAL_ERROR, "cannot generate a key");
        return -1;
    }
    pc->cancel_pid = conn_id + 1;
    pc->cancel_key = (int32_t)(((uint32_t)secret[0] << 24) | ((uint32_t)secret[1] << 16) |
                               ((uint32_t)secret[2] << 8)  |  (uint32_t)secret[3]);
    at = pgbuf_begin(&pc->out, PqMsg_BackendKeyData);
    pgbuf_put32(&pc->out, pc->cancel_pid);
    pgbuf_put32(&pc->out, pc->cancel_key);
    pgbuf_end(&pc->out, at);

    at = pgbuf_begin(&pc->out, PqMsg_ReadyForQuery);
    pgbuf_putbyte(&pc->out, 'I');
    pgbuf_end(&pc->out, at);

    pc->state = PG_ST_READY;
    return pg_flush(&pc->out, fd);
}

int pg_auth_start(PgConn *pc, int fd, struct EngineState *eng)
{
    PgAuthMethod method = pc->is_local ? pc->cfg->auth_local
                                       : pc->cfg->auth_host;
    (void)eng;      /* SCRAM will need the engine */

    switch (method) {
    case PG_AUTH_PASSWORD: {
        size_t at = pgbuf_begin(&pc->out, PqMsg_AuthenticationRequest);
        pgbuf_put32(&pc->out, AUTH_REQ_PASSWORD);
        pgbuf_end(&pc->out, at);
        pc->state = PG_ST_AUTH_PASSWORD;
        return pg_flush(&pc->out, fd);
    }

    case PG_AUTH_SCRAM:
        pg_conn_fatal(pc, fd, SQLSTATE_INVALID_AUTHORIZATION_SPECIFICATION,
                      "SCRAM-SHA-256 authentication is not available yet");
        return -1;

    case PG_AUTH_REJECT:
        break;
    }
    pg_conn_fatal(pc, fd, SQLSTATE_INVALID_AUTHORIZATION_SPECIFICATION,
                  "MyDB rejects connection for user \"%s\"", pc->user);
    return -1;
}

int pg_auth_password(PgConn *pc, int fd, struct EngineState *eng)
{
    uint8_t  type;
    uint32_t len;
    if (pg_read_msg_header(fd, &type, &len) != 0) return -1;

    if (type == PqMsg_Terminate) return -1;          /* quiet close */
    if (type != PqMsg_PasswordMessage) {
        pg_conn_fatal(pc, fd, SQLSTATE_PROTOCOL_VIOLATION,
                      "expected password response, got message type %d", type);
        return -1;
    }
    /* At least the final \0, and no more than PostgreSQL's limit for
     * messages from a client that has not logged in yet. */
    if (len < 5 || len > MAX_STARTUP_PACKET_LENGTH) {
        pg_conn_fatal(pc, fd, SQLSTATE_PROTOCOL_VIOLATION,
                      "invalid password packet size");
        return -1;
    }

    uint8_t pw[PG_MAX_STARTUP_BODY];
    size_t  n = len - 4;
    if (pg_read_exact(fd, pw, n) != 0) {
        explicit_bzero(pw, sizeof(pw));
        return -1;
    }
    /* One string: the first \0 is the last byte. */
    if (pw[n - 1] != '\0' || strlen((char *)pw) != n - 1) {
        explicit_bzero(pw, sizeof(pw));
        pg_conn_fatal(pc, fd, SQLSTATE_PROTOCOL_VIOLATION,
                      "invalid password packet size");
        return -1;
    }

    int conn_id = -1;
    int rc = engine_login_password(eng, pc->user, (char *)pw, &conn_id);
    explicit_bzero(pw, sizeof(pw));

    if (rc == MYDB_OK) return finish_login(pc, fd, eng, conn_id);
    if (rc == MYDB_ERR_FULL)
        pg_conn_fatal(pc, fd, SQLSTATE_TOO_MANY_CONNECTIONS,
                      "sorry, too many clients already");
    else if (rc == MYDB_ERR_NOT_FOUND || rc == MYDB_ERR_AUTH)
        /* The same answer for a wrong password and an unknown user. */
        pg_conn_fatal(pc, fd, SQLSTATE_INVALID_PASSWORD,
                      "password authentication failed for user \"%s\"", pc->user);
    else if (rc == MYDB_ERR_PERM)
        /* Only after the right password, as in PostgreSQL (NOLOGIN). */
        pg_conn_fatal(pc, fd, SQLSTATE_INVALID_AUTHORIZATION_SPECIFICATION,
                      "role \"%s\" is not permitted to log in", pc->user);
    else
        pg_conn_fatal(pc, fd, SQLSTATE_INTERNAL_ERROR, "login failed");
    return -1;
}
