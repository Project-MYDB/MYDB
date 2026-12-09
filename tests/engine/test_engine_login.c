/* PostgreSQL-protocol logins: engine_login_trusted, engine_login_password,
 * engine_use_schema. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "engine.h"

#define ROOT  "/tmp/mydb_test_engine_login"
#define USER  "root"
#define PASS  "s3cret"

static int tests_run    = 0;
static int tests_passed = 0;

#define CHECK(cond, msg) do { \
    tests_run++; \
    if (cond) { tests_passed++; printf("  PASS: %s\n", msg); } \
    else       { printf("  FAIL: %s (line %d)\n", msg, __LINE__); } \
} while(0)

static EngineState eng;

static void set_active(int on)
{
    UserSlot u;
    users_find_by_name(&eng.system_schema.users, USER, &u);
    u.is_active = (uint8_t)on;
    users_update(&eng.system_schema.users, &u);
}

static int run(int conn, const char *sql)
{
    char out[4096];
    return engine_execute_sql(&eng, conn, sql, out, sizeof(out));
}

static void test_password(void)
{
    printf("\n[engine_login_password]\n");
    int id = 99;
    CHECK(engine_login_password(&eng, USER, PASS, &id) == MYDB_OK && id >= 0,
          "right password opens a session");
    CHECK(eng.conn_pool.conns[id].logged_in &&
          strcmp(eng.conn_pool.conns[id].username, USER) == 0,
          "the connection is set up");
    engine_logout(&eng, id);

    CHECK(engine_login_password(&eng, USER, "wrong", &id) == MYDB_ERR_PERM &&
          id == -1, "wrong password");
    CHECK(engine_login_password(&eng, USER, "s3cre", &id) == MYDB_ERR_PERM,
          "a prefix of the password");
    CHECK(engine_login_password(&eng, "nobody", PASS, &id) == MYDB_ERR_NOT_FOUND &&
          id == -1, "unknown user");
    CHECK(engine_login_password(&eng, USER, "", &id) == MYDB_ERR_PERM,
          "empty password");

    char big[ENGINE_MAX_PASSWORD_LEN + 2];
    memset(big, 'x', sizeof(big) - 1);
    big[sizeof(big) - 1] = '\0';
    CHECK(engine_login_password(&eng, USER, big, &id) == MYDB_ERR_PERM,
          "password over the length limit");

    set_active(0);
    CHECK(engine_login_password(&eng, USER, PASS, &id) == MYDB_ERR_PERM &&
          id == -1, "inactive user, right password");
    set_active(1);

    CHECK(engine_login_password(NULL, USER, PASS, &id) == MYDB_ERR &&
          engine_login_password(&eng, USER, PASS, NULL) == MYDB_ERR,
          "bad arguments");
    CHECK(eng.conn_pool.n_active == 0, "no session left open by failures");
}

static void test_trusted(void)
{
    printf("\n[engine_login_trusted]\n");
    int id = 99;
    CHECK(engine_login_trusted(&eng, USER, &id) == MYDB_OK && id >= 0,
          "known user opens a session");
    engine_logout(&eng, id);
    CHECK(engine_login_trusted(&eng, "nobody", &id) == MYDB_ERR_NOT_FOUND &&
          id == -1, "unknown user");
    set_active(0);
    CHECK(engine_login_trusted(&eng, USER, &id) == MYDB_ERR_PERM, "inactive user");
    set_active(1);
}

static void test_pool_full(void)
{
    printf("\n[connection pool]\n");
    int ids[MAX_CONNECTIONS], id = 0, ok = 1;
    for (int i = 0; i < MAX_CONNECTIONS; i++)
        if (engine_login_password(&eng, USER, PASS, &ids[i]) != MYDB_OK) ok = 0;
    CHECK(ok, "the pool fills up");
    CHECK(engine_login_password(&eng, USER, PASS, &id) == MYDB_ERR_FULL && id == -1,
          "one more: MYDB_ERR_FULL (password)");
    CHECK(engine_login_trusted(&eng, USER, &id) == MYDB_ERR_FULL,
          "one more: MYDB_ERR_FULL (trusted)");
    engine_logout(&eng, ids[5]);
    CHECK(engine_login_password(&eng, USER, PASS, &id) == MYDB_OK && id == ids[5],
          "a freed slot is reused");
    engine_logout(&eng, id);
    for (int i = 0; i < MAX_CONNECTIONS; i++)
        if (i != 5) engine_logout(&eng, ids[i]);
    CHECK(eng.conn_pool.n_active == 0, "all sessions closed");
}

static void test_use_schema_for(void)
{
    printf("\n[engine_use_schema]\n");
    int a = -1, b = -1;
    engine_login_password(&eng, USER, PASS, &a);
    engine_login_password(&eng, USER, PASS, &b);
    CHECK(a == 0 && b == 1, "two sessions, slots 0 and 1");
    run(a, "CREATE DATABASE shop;");

    CHECK(engine_use_schema(&eng, b, "shop") == MYDB_OK, "USE for session b");
    CHECK(eng.conn_pool.conns[b].schema_active &&
          strcmp(eng.conn_pool.conns[b].current_schema_name, "shop") == 0,
          "session b has the schema");
    CHECK(!eng.conn_pool.conns[a].schema_active,
          "session 0 is left alone");
    CHECK(engine_use_schema(&eng, b, "nope") == MYDB_ERR_NOT_FOUND,
          "unknown schema");
    CHECK(engine_use_schema(&eng, 7, "shop") == MYDB_ERR_PERM &&
          engine_use_schema(&eng, -1, "shop") == MYDB_ERR_PERM &&
          engine_use_schema(&eng, MAX_CONNECTIONS, "shop") == MYDB_ERR_PERM,
          "not a logged-in session");
    CHECK(eng.active_conn == -1, "active connection restored");

    engine_logout(&eng, a);
    engine_logout(&eng, b);
}

/* Every engine_* function that takes a conn_id acts on that session, whatever
 * eng->active_conn says. */
static void test_explicit_connection(void)
{
    printf("\n[explicit conn_id]\n");
    int a = -1, b = -1;
    engine_login_password(&eng, USER, PASS, &a);
    engine_login_password(&eng, USER, PASS, &b);
    engine_use_schema(&eng, b, "shop");           /* only b has a schema */

    /* Point the "active connection" at a, the session we are NOT asking about. */
    eng.active_conn = a;
    CHECK(engine_check_access(&eng, b, 1) == MYDB_OK,
          "check_access: b has a schema, though active_conn is a");
    CHECK(engine_check_access(&eng, a, 1) == MYDB_ERR_PERM,
          "check_access: a has none, though it is the active connection");
    CHECK(engine_use_schema(&eng, a, "shop") == MYDB_OK &&
          eng.conn_pool.conns[a].schema_active && eng.active_conn == a,
          "use_schema leaves active_conn alone");

    eng.active_conn = b;
    CHECK(engine_deactivate_schema(&eng, a) == MYDB_OK &&
          !eng.conn_pool.conns[a].schema_active &&
          eng.conn_pool.conns[b].schema_active,
          "deactivate_schema: a cleared, b untouched");
    CHECK(engine_find_relation(&eng, a, "t") == NULL &&
          engine_find_relation(&eng, b, "no_such_table") == NULL,
          "find_relation: none for a (no schema), none for a missing table");

    /* A session that is not logged in is refused everywhere, not mapped to 0. */
    int bad[] = { -1, 7, MAX_CONNECTIONS };
    int refused = 1;
    for (int i = 0; i < 3; i++) {
        eng.active_conn = a;
        refused &= engine_use_schema(&eng, bad[i], "shop") == MYDB_ERR_PERM;
        refused &= engine_deactivate_schema(&eng, bad[i]) == MYDB_ERR_PERM;
        refused &= engine_check_access(&eng, bad[i], 0) == MYDB_ERR_PERM;
        refused &= engine_find_relation(&eng, bad[i], "t") == NULL;
        refused &= engine_create_user(&eng, bad[i], "x", "y", NULL, 0) == MYDB_ERR_PERM;
        refused &= engine_drop_user(&eng, bad[i], "x") == MYDB_ERR_PERM;
        refused &= engine_alter_user_password(&eng, bad[i], USER, "y") == MYDB_ERR_PERM;
        refused &= engine_alter_user_quota(&eng, bad[i], USER, 200ULL << 20) == MYDB_ERR_PERM;
    }
    CHECK(refused, "a bad conn_id is refused by every function");

    /* User management uses the identity of the session it is given. */
    eng.active_conn = a;                           /* a is root */
    CHECK(engine_create_user(&eng, b, "bob", "bobpw", NULL, 0) == MYDB_OK,
          "root session b creates a user");
    int c = -1;
    engine_login_password(&eng, "bob", "bobpw", &c);
    CHECK(c >= 0 && engine_create_user(&eng, c, "eve", "x", NULL, 0) == MYDB_ERR_PERM,
          "bob's session may not create users, though active_conn is root's");
    CHECK(engine_drop_user(&eng, c, USER) == MYDB_ERR_PERM, "bob may not drop users");
    engine_logout(&eng, c);
    CHECK(engine_drop_user(&eng, b, "bob") == MYDB_OK, "root session b drops bob");

    eng.active_conn = -1;
    engine_logout(&eng, a);
    engine_logout(&eng, b);
}

int main(void)
{
    printf("=== test_engine_login ===\n");
    (void)!system("rm -rf " ROOT);
    if (engine_bootstrap(ROOT, USER, PASS) != MYDB_OK ||
        engine_init(ROOT, &eng) != MYDB_OK) {
        printf("  FATAL: cannot set up the engine\n");
        return 1;
    }

    test_password();
    test_trusted();
    test_pool_full();
    test_use_schema_for();
    test_explicit_connection();

    engine_close(&eng);
    (void)!system("rm -rf " ROOT);
    printf("\n%d/%d tests passed\n", tests_passed, tests_run);
    return tests_passed == tests_run ? 0 : 1;
}
