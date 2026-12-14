# The daemon binary, a thin main over the module libraries.  There is no
# MyDB client binary: clients connect with the PostgreSQL wire protocol
# (psql, or any PostgreSQL driver).

# mydbd — the daemon.  Links the engine and the server library.
add_executable(mydbd mydbd.c)
target_link_libraries(mydbd PRIVATE engine mydb_server)
target_compile_options(mydbd PRIVATE -Wall -Wextra -Wpedantic)
