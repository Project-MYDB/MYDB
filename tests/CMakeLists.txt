# common_utils modules (common.h, file_header, checksum) — extracted out
# of storage_engine in WAL Phase 1 since they're system-wide, not
# storage-specific. mydb_lru_list / mydb_hash_table followed later (they
# were lru_list / bp_page_hash in storage_engine).
set(COMMON_UTILS_TEST_MODULES file_header checksum mydb_lru_list mydb_hash_table)

foreach(mod ${COMMON_UTILS_TEST_MODULES})
    add_executable(test_${mod} common_utils/test_${mod}.c)
    target_link_libraries(test_${mod} PRIVATE common_utils)
    add_test(NAME test_${mod} COMMAND test_${mod})
endforeach()

# Pure storage_engine modules (stateless I/O layer).
set(STORAGE_ONLY_TEST_MODULES
    disk_manager page buffer_pool bp_latch bp_hash_lock btree relation_def storage_null_index storage_secondary_pk
    storage_delete storage_insert open_table_cache)

foreach(mod ${STORAGE_ONLY_TEST_MODULES})
    add_executable(test_${mod} storage_engine/test_${mod}.c)
    target_link_libraries(test_${mod} PRIVATE storage_engine)
    add_test(NAME test_${mod} COMMAND test_${mod})
endforeach()

# WAL: record, page and segment header formats and checksums.
add_executable(test_wal_types wal/test_wal_types.c)
target_link_libraries(test_wal_types PRIVATE wal)
add_test(NAME test_wal_types COMMAND test_wal_types)

# wal_segment_pool: the segment files, claiming, I/O, finding and cutting
# the end of the log. Real files under /tmp.
add_executable(test_wal_segment_pool wal/test_wal_segment_pool.c)
target_link_libraries(test_wal_segment_pool PRIVATE wal)
add_test(NAME test_wal_segment_pool COMMAND test_wal_segment_pool)

# wal_bg_writer: the background thread that writes the ring to the files.
add_executable(test_wal_bg_writer wal/test_wal_bg_writer.c)
target_link_libraries(test_wal_bg_writer PRIVATE wal)
add_test(NAME test_wal_bg_writer COMMAND test_wal_bg_writer)

# wal_insert: block counters, planning and copying pieces, wal_insert,
# the space check where it passes, and the completeness scan.
add_executable(test_wal_insert wal/test_wal_insert.c)
target_link_libraries(test_wal_insert PRIVATE wal)
add_test(NAME test_wal_insert COMMAND test_wal_insert)

# wal_flush: the write step on real files, the hole wait, the space
# waiter, log_flush, and concurrent sessions. TIMEOUT: a lost
# wake-up or a stuck hole would hang.
add_executable(test_wal_flush wal/test_wal_flush.c)
target_link_libraries(test_wal_flush PRIVATE wal)
add_test(NAME test_wal_flush COMMAND test_wal_flush)
set_tests_properties(test_wal_flush PROPERTIES TIMEOUT 180)

# wal_group_commit_lock (after MariaDB's group_commit_lock). TIMEOUT: a
# lost wake-up would hang.
add_executable(test_wal_group_commit_lock wal/test_wal_group_commit_lock.c)
target_link_libraries(test_wal_group_commit_lock PRIVATE wal)
add_test(NAME test_wal_group_commit_lock COMMAND test_wal_group_commit_lock)
set_tests_properties(test_wal_group_commit_lock PROPERTIES TIMEOUT 60)

# wal_manager: init, shutdown, and resuming at the end of the log.
add_executable(test_wal_manager wal/test_wal_manager.c)
target_link_libraries(test_wal_manager PRIVATE wal)
add_test(NAME test_wal_manager COMMAND test_wal_manager)

# Session-state modules that moved to partition_manager in v3.
# Their test files still live under tests/storage_engine/ (moved with git mv
# would need an update here — for now keep the path, link partition_manager).
set(PARTITION_MGR_TEST_MODULES
    transaction partition schema_file pm_api partition_buffer)

foreach(mod ${PARTITION_MGR_TEST_MODULES})
    add_executable(test_${mod} storage_engine/test_${mod}.c)
    target_link_libraries(test_${mod} PRIVATE partition_manager)
    add_test(NAME test_${mod} COMMAND test_${mod})
endforeach()

# system_schema tests link the system_schema library (transitively
# pulls storage_engine).
add_executable(test_system_schema system_schema/test_system_schema.c)
target_link_libraries(test_system_schema PRIVATE system_schema)
add_test(NAME test_system_schema COMMAND test_system_schema)

# engine tests link `engine` (transitively pulls storage_engine +
# system_schema).
#
# v3 NOTE: test_engine, test_storage, test_integration and test_exec_engine
# were written against the pre-v3 stateful storage / EngineState layout and
# were removed when storage became stateless and session state moved into
# Connection / PartitionCtx (2026-06-01).  They are pending rewrite against
# the new pm_* / ExecContext / pctx_* API (see project-progress memory).
# test_storage in particular must be re-conceived — the old stateful storage
# API it exercised no longer exists.
set(ENGINE_TEST_MODULES database_file crypto engine_login)
foreach(mod ${ENGINE_TEST_MODULES})
    add_executable(test_${mod} engine/test_${mod}.c)
    target_link_libraries(test_${mod} PRIVATE engine)
    add_test(NAME test_${mod} COMMAND test_${mod})
endforeach()

# query_parser tests — links query_parser (headers exposed via its PUBLIC
# include dirs, so #include "Parser.hpp" / "Lexer.hpp" resolve correctly).
add_executable(test_parser query_parser/test_parser.cpp)
target_link_libraries(test_parser PRIVATE query_parser)
add_test(NAME test_parser COMMAND test_parser)

# planner unit tests — exercise planner_plan_join_order and
# planner_choose_join_algo with in-memory fixtures (no engine bootstrap).
add_executable(test_join_order planner/test_join_order.c)
target_link_libraries(test_join_order PRIVATE planner)
add_test(NAME test_join_order COMMAND test_join_order)

# execution_engine functional tests — drive the full engine via
# engine_execute_sql().  Link `engine`, which transitively pulls the
# execution_engine, planner, partition_manager, query_parser and storage
# libraries needed to run SQL end-to-end.
add_executable(test_joins execution_engine/test_joins.cpp)
target_link_libraries(test_joins PRIVATE engine)
add_test(NAME test_joins COMMAND test_joins)

# DELETE: range, secondary index, full scan, point, FK cascade/SET NULL/
# RESTRICT, on tables of several pages (rows are deleted by PK, a cursor's
# matches are collected before deleting; review finding 1, 2026-12-01).
add_executable(test_delete execution_engine/test_delete.cpp)
target_link_libraries(test_delete PRIVATE engine)
add_test(NAME test_delete COMMAND test_delete)

# INSERT: a UNIQUE or PK duplicate leaves nothing behind, also inside
# BEGIN ... COMMIT (review finding 2, 2026-12-01).
add_executable(test_insert execution_engine/test_insert.cpp)
target_link_libraries(test_insert PRIVATE engine)
add_test(NAME test_insert COMMAND test_insert)

# The MyDB client's text output, byte for byte (recorded before the
# executor was changed to send results to a ResultSink).
add_executable(test_text_golden execution_engine/test_text_golden.cpp)
target_link_libraries(test_text_golden PRIVATE engine)
target_compile_definitions(test_text_golden PRIVATE
    GOLDEN_FILE="${CMAKE_CURRENT_SOURCE_DIR}/execution_engine/golden/text_output.txt")
add_test(NAME test_text_golden COMMAND test_text_golden)

# TextSink: sink callbacks to the MyDB client's text.
add_executable(test_text_sink execution_engine/test_text_sink.cpp)
target_link_libraries(test_text_sink PRIVATE engine)
add_test(NAME test_text_sink COMMAND test_text_sink)

# What the executor sends to a ResultSink: columns, types, rows, tags.
add_executable(test_result_sink execution_engine/test_result_sink.cpp)
target_link_libraries(test_result_sink PRIVATE engine)
add_test(NAME test_result_sink COMMAND test_result_sink)

# Quota: used_bytes and num_pages follow the table file's real size,
# also after a restart and on CREATE INDEX (review finding 4, 2026-12-01).
add_executable(test_quota execution_engine/test_quota.cpp)
target_link_libraries(test_quota PRIVATE engine)
add_test(NAME test_quota COMMAND test_quota)

# pgwire: the PostgreSQL message builder.
add_executable(test_pg_buf pgwire/test_pg_buf.c)
target_link_libraries(test_pg_buf PRIVATE mydb_pgwire)
add_test(NAME test_pg_buf COMMAND test_pg_buf)

# server: the Unix and TCP listeners.
add_executable(test_listener server/test_listener.c)
target_link_libraries(test_listener PRIVATE mydb_server)
add_test(NAME test_listener COMMAND test_listener)

# server: the event loop's PostgreSQL listeners and routing.
add_executable(test_server server/test_server.c)
target_link_libraries(test_server PRIVATE mydb_server)
add_test(NAME test_server COMMAND test_server)
set_tests_properties(test_server PROPERTIES TIMEOUT 30)

# pgwire: the first packets of a connection (SSL/GSS/Cancel/Startup).
add_executable(test_pg_startup pgwire/test_pg_startup.c)
target_link_libraries(test_pg_startup PRIVATE mydb_pgwire)
add_test(NAME test_pg_startup COMMAND test_pg_startup)
set_tests_properties(test_pg_startup PROPERTIES TIMEOUT 30)

# pgwire: logging in over a socketpair against a real engine.
add_executable(test_pg_auth pgwire/test_pg_auth.c)
target_link_libraries(test_pg_auth PRIVATE mydb_pgwire)
add_test(NAME test_pg_auth COMMAND test_pg_auth)
set_tests_properties(test_pg_auth PROPERTIES TIMEOUT 60)

# pgwire: PgSink writes RowDescription / DataRow / CommandComplete.
add_executable(test_pg_sink pgwire/test_pg_sink.c)
target_link_libraries(test_pg_sink PRIVATE mydb_pgwire)
add_test(NAME test_pg_sink COMMAND test_pg_sink)
set_tests_properties(test_pg_sink PROPERTIES TIMEOUT 120)

# pgwire: the Simple Query flow (text bridge) against a real engine.
add_executable(test_pg_query pgwire/test_pg_query.c)
target_link_libraries(test_pg_query PRIVATE mydb_pgwire)
add_test(NAME test_pg_query COMMAND test_pg_query)
set_tests_properties(test_pg_query PROPERTIES TIMEOUT 60)
