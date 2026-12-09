#include "pg_startup.h"
#include "pg_errcodes.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

static uint32_t get32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |  (uint32_t)p[3];
}

static void fail(PgFirstPacket *out, const char *sqlstate, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

static void fail(PgFirstPacket *out, const char *sqlstate, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(out->err_message, sizeof(out->err_message), fmt, ap);
    va_end(ap);
    out->kind        = PG_PKT_ERROR;
    out->err_sqlstate = sqlstate;
}

/* Copy `value` into `dst`, cutting it to fit (PostgreSQL does the same
 * with long names). */
static void copy_trunc(char *dst, size_t cap, const char *value)
{
    snprintf(dst, cap, "%s", value);
}

static int encoding_ok(const char *v)
{
    return strcasecmp(v, "UTF8") == 0 || strcasecmp(v, "UNICODE") == 0 ||
           strcasecmp(v, "SQL_ASCII") == 0;
}

void pg_startup_classify(const uint8_t *body, uint32_t len,
                         bool ssl_done, bool gss_done, PgFirstPacket *out)
{
    memset(out, 0, sizeof(*out));

    uint32_t code = get32(body);

    if (code == NEGOTIATE_SSL_CODE && len == 8 && !ssl_done) {
        out->kind = PG_PKT_SSL_REQUEST;
        return;
    }
    if (code == NEGOTIATE_GSS_CODE && len == 8 && !gss_done) {
        out->kind = PG_PKT_GSS_REQUEST;
        return;
    }
    if (code == CANCEL_REQUEST_CODE) {
        if (len != 16)
            fail(out, SQLSTATE_PROTOCOL_VIOLATION,
                 "invalid length of startup packet");
        else
            out->kind = PG_PKT_CANCEL;
        return;
    }

    /* Anything else must be a StartupMessage. */
    uint32_t major = PG_PROTOCOL_MAJOR(code);
    uint32_t minor = PG_PROTOCOL_MINOR(code);
    if (major != 3) {
        fail(out, SQLSTATE_FEATURE_NOT_SUPPORTED,
             "unsupported frontend protocol %u.%u: server supports 3.0 to 3.0",
             major, minor);
        return;
    }

    /* name\0value\0 pairs, then one more \0 as the very last byte. */
    const uint8_t *p   = body + 4;
    const uint8_t *end = body + (len - 4);
    int terminated = 0;

    if (p >= end || end[-1] != '\0') {
        fail(out, SQLSTATE_PROTOCOL_VIOLATION,
             "invalid startup packet layout: expected terminator as last byte");
        return;
    }

    while (p < end) {
        const char *name = (const char *)p;
        p += strlen(name) + 1;           /* the last byte is \0, so this stays in */
        if (name[0] == '\0') {
            terminated = (p == end);
            break;
        }
        if (p >= end) break;             /* a name with no value */
        const char *value = (const char *)p;
        p += strlen(value) + 1;

        if (strcmp(name, "user") == 0) {
            if (strlen(value) >= sizeof(out->user)) {
                fail(out, SQLSTATE_INVALID_AUTHORIZATION_SPECIFICATION,
                     "user name too long (at most %zu characters)",
                     sizeof(out->user) - 1);
                return;
            }
            copy_trunc(out->user, sizeof(out->user), value);
        } else if (strcmp(name, "database") == 0) {
            copy_trunc(out->database, sizeof(out->database), value);
        } else if (strcmp(name, "application_name") == 0) {
            copy_trunc(out->application_name, sizeof(out->application_name),
                       value);
        } else if (strcmp(name, "client_encoding") == 0) {
            if (!encoding_ok(value)) {
                fail(out, SQLSTATE_INVALID_PARAMETER_VALUE,
                     "invalid value for parameter \"client_encoding\": \"%.64s\"",
                     value);
                return;
            }
        } else if (strcmp(name, "replication") == 0) {
            if (strcasecmp(value, "false") != 0) {
                fail(out, SQLSTATE_FEATURE_NOT_SUPPORTED,
                     "replication connections are not supported");
                return;
            }
        } else if (strncmp(name, "_pq_.", 5) == 0) {
            if (out->n_pq_options == PG_MAX_PQ_OPTIONS) {
                fail(out, SQLSTATE_PROTOCOL_VIOLATION,
                     "too many protocol options");
                return;
            }
            out->pq_options[out->n_pq_options++] = name;
        }
        /* Every other setting (DateStyle, TimeZone, options, ...) is
         * accepted and ignored. */
    }

    if (!terminated) {
        fail(out, SQLSTATE_PROTOCOL_VIOLATION,
             "invalid startup packet layout: expected terminator as last byte");
        return;
    }
    if (out->user[0] == '\0') {
        fail(out, SQLSTATE_INVALID_AUTHORIZATION_SPECIFICATION,
             "no PostgreSQL user name specified in startup packet");
        return;
    }

    out->kind      = PG_PKT_STARTUP;
    out->version   = code;
    out->negotiate = minor > 0 || out->n_pq_options > 0;
}
