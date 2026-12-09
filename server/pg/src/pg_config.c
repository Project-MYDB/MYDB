#include "pg_config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int parse_method(const char *s, PgAuthMethod *out)
{
    if      (strcmp(s, "password") == 0) *out = PG_AUTH_PASSWORD;
    else if (strcmp(s, "scram")    == 0) *out = PG_AUTH_SCRAM;
    else if (strcmp(s, "reject")   == 0) *out = PG_AUTH_REJECT;
    else return -1;
    return 0;
}

/* $name selects the method. */
static PgAuthMethod method_from_env(const char *name)
{
    PgAuthMethod m = PG_AUTH_PASSWORD;      /* SCRAM, once it exists */
    const char *env = getenv(name);
    if (!env || env[0] == '\0') return m;

    PgAuthMethod parsed;
    if (parse_method(env, &parsed) != 0)
        fprintf(stderr, "mydb-server: pgwire: %s=%s is not a method "
                        "(password, scram, reject); using password\n",
                name, env);
    else
        m = parsed;
    return m;
}

void pg_config_load(PgConfig *cfg)
{
    cfg->port = PG_DEFAULT_PORT;

    const char *env = getenv("MYDB_PG_PORT");
    if (env && env[0] != '\0') {
        char *end;
        long port = strtol(env, &end, 10);
        if (*end == '\0' && port > 0 && port <= 65535)
            cfg->port = (uint16_t)port;
    }

    cfg->auth_local = method_from_env("MYDB_PG_AUTH_LOCAL");
    cfg->auth_host  = method_from_env("MYDB_PG_AUTH_HOST");
}
