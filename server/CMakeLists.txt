# mydb_server — server-side library (listeners, sessions, event loop).
# Linked into the mydbd binary alongside the engine.  Clients speak the
# PostgreSQL wire protocol, which mydb_pgwire implements.
add_library(mydb_server STATIC
    src/listener.c
    src/tcp_listener.c
    src/session.c
    src/server.c
)
target_include_directories(mydb_server PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
# The server calls engine_logout and hands each connection to mydb_pgwire.
target_link_libraries(mydb_server PUBLIC engine common_utils mydb_pgwire)

target_compile_options(mydb_server PRIVATE -Wall -Wextra -Wpedantic)

# mydb_pgwire — PostgreSQL wire protocol support.  It logs clients in
# through the engine and must not depend on mydb_server, which links it.
add_library(mydb_pgwire STATIC
    pg/src/pg_auth.c
    pg/src/pg_buf.c
    pg/src/pg_conn.c
    pg/src/pg_config.c
    pg/src/pg_io.c
    pg/src/pg_msg.c
    pg/src/pg_query.c
    pg/src/pg_result_sink.c
    pg/src/pg_startup.c
)
target_include_directories(mydb_pgwire PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/pg/include
)
target_link_libraries(mydb_pgwire PUBLIC engine common_utils)
target_compile_options(mydb_pgwire PRIVATE -Wall -Wextra -Wpedantic)
