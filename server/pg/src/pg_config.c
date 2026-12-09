#include "pg_config.h"

#include <stdlib.h>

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
}
