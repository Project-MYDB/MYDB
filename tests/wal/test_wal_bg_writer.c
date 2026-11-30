#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "common.h"
#include "wal_bg_writer.h"
#include "wal_frame_state.h"
#include "wal_group_commit_lock.h"
#include "wal_manager.h"
#include "wal_page.h"
#include "wal_segment_pool.h"

/*
 * test_wal_bg_writer — the background writer on a real WalManager, fed by
 * a stand-in copier. Runs among committing sessions are in test_wal_flush
 * and test_wal_insert.
 */

#define TEST_WAL_DIR "/tmp/mydb_test_wal_bg_writer"

static int tests_run    = 0;
static int tests_passed = 0;

#define CHECK(cond, msg) do { \
    tests_run++; \
    if (cond) { tests_passed++; printf("  PASS: %s\n", msg); } \
    else       { printf("  FAIL: %s (line %d)\n", msg, __LINE__); } \
} while(0)

static void cleanup(void)
{
    DIR *d = opendir(TEST_WAL_DIR);
    if (d) {
        struct dirent *ent;
        char path[400];
        while ((ent = readdir(d)) != NULL) {
            if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
            snprintf(path, sizeof(path), "%s/%s", TEST_WAL_DIR, ent->d_name);
            unlink(path);
        }
        closedir(d);
    }
    rmdir(TEST_WAL_DIR);
}

/* A fresh directory and a WalManager on it, the writer running. */
static bool fresh(WalManager *wm)
{
    cleanup();
    memset(wm, 0, sizeof(*wm));
    return wal_manager_init(wm, TEST_WAL_DIR, 1) == MYDB_OK;
}

static void done(WalManager *wm)
{
    wal_manager_shutdown(wm);
    cleanup();
}

/* The byte the stand-in copier puts at lsn. */
static uint8_t pat(uint64_t lsn)
{
    return (uint8_t)((lsn * 7) ^ (lsn >> 12) ^ (lsn >> 22) ^ 0x5A);
}

/* Stand-in copier: reserves up to to (a page end, or offset >= 24), then
 * puts bytes [from, to) into the ring, each block's share added to its
 * counter with release. Reserve first, as wal_insert does: the writer
 * scans meanwhile, and a counter ahead of current_pos breaks its scan. */
static void copy_in(WalManager *wm, uint64_t from, uint64_t to)
{
    uint64_t pos = wal_lsn_offset(to) == 0 ? (to >> WAL_PAGE_SHIFT) * WAL_PAGE_USABLE
                                           : wal_lsn_to_byte(to);
    atomic_store(&wm->current_pos, pos);

    uint64_t mask = ((uint64_t)wm->ring_buf_size << WAL_PAGE_SHIFT) - 1;
    for (uint64_t lsn = from; lsn < to; lsn++) wm->ring_buf[lsn & mask] = pat(lsn);
    for (uint64_t b = from; b < to; ) {
        uint64_t block_end = (b | (WAL_BLOCK_SIZE - 1)) + 1;
        uint64_t n = (block_end < to ? block_end : to) - b;
        atomic_fetch_add_explicit(wal_block_counter(wm->fs_counters, wm->ctr_mask, b),
                                  (uint16_t)n, memory_order_release);
        b += n;
    }
}

/* Does slot's file hold pat() for every LSN in [from, to)? One segment. */
static bool disk_matches(WalManager *wm, uint32_t slot, uint64_t from, uint64_t to)
{
    uint8_t page[WAL_PAGE_SIZE];
    for (uint64_t lsn = from; lsn < to; ) {
        if (wal_segment_pool_read_page(&wm->pool, slot, wal_lsn_page(lsn) + 1, page) != MYDB_OK)
            return false;
        uint64_t page_end = (lsn | (WAL_PAGE_SIZE - 1)) + 1;
        for (; lsn < to && lsn < page_end; lsn++)
            if (page[wal_lsn_offset(lsn)] != pat(lsn)) return false;
    }
    return true;
}

/* Polls *v until it reaches want, for up to 2 s. */
static bool reaches(_Atomic uint64_t *v, uint64_t want)
{
    for (int i = 0; i < 2000; i++) {
        if (atomic_load(v) >= want) return true;
        usleep(1000);
    }
    return atomic_load(v) >= want;
}

static void test_start_stop(void)
{
    printf("\n[test_start_stop]\n");
    WalManager wm;
    CHECK(fresh(&wm) && wm.bg_writer.started, "init starts the writer");
    CHECK(wal_bg_writer_stop(&wm) == MYDB_OK && !wm.bg_writer.started, "stop succeeds and clears started");
    CHECK(wal_bg_writer_stop(&wm) == MYDB_OK, "a second stop is a no-op");
    CHECK(wal_bg_writer_start(&wm) == MYDB_OK && wm.bg_writer.started, "it can be started again");
    CHECK(wal_manager_shutdown(&wm) == MYDB_OK && !wm.bg_writer.started, "shutdown stops it");
    cleanup();
}

/* Copied bytes reach the file with no commit, and nothing is synced. */
static void test_writes_without_commit(void)
{
    printf("\n[test_writes_without_commit]\n");
    WalManager wm;
    CHECK(fresh(&wm), "fresh log, the writer running");

    copy_in(&wm, 0, 100000);
    CHECK(reaches(&wm.write_lsn, 100000), "write_lsn reaches the copied end with no commit");
    copy_in(&wm, 100000, 300000);
    CHECK(reaches(&wm.write_lsn, 300000), "and follows the next copies");

    CHECK(wal_bg_writer_stop(&wm) == MYDB_OK, "stop succeeds");
    CHECK(atomic_load(&wm.write_lsn) == 300000 && disk_matches(&wm, wm.curr_slot, 0, 300000),
          "the file holds every byte the copier put in the ring");
    CHECK(atomic_load(&wm.flushed_lsn) == 0, "it never fsyncs: flushed_lsn still 0");
    done(&wm);
}

/* While a leader holds write_lock the writer skips its turns; once the
 * lock is free it writes. */
static void test_skips_while_leader_holds(void)
{
    printf("\n[test_skips_while_leader_holds]\n");
    WalManager wm;
    CHECK(fresh(&wm), "fresh log, the writer running");

    CHECK(wal_gcl_try_acquire(&wm.write_lock, 1) == WAL_GCL_ACQUIRED, "the test holds write_lock, as a leader");
    copy_in(&wm, 0, 5000);
    usleep(20000);   /* 40 intervals */
    CHECK(atomic_load(&wm.write_lsn) == 0, "the writer does not write while the leader holds the lock");

    wal_gcl_release(&wm.write_lock, 0);   /* the leader wrote nothing */
    CHECK(reaches(&wm.write_lsn, 5000), "with the lock free, the writer writes it");
    done(&wm);
}

/* A new bg_writer_us takes effect at the writer's next sleep. */
static void test_interval_change(void)
{
    printf("\n[test_interval_change]\n");
    WalManager wm;
    CHECK(fresh(&wm), "fresh log, the writer running");

    /* A first write proves the thread is in its loop on the old interval. */
    copy_in(&wm, 0, 5000);
    CHECK(reaches(&wm.write_lsn, 5000), "it writes on the default interval first");

    atomic_store(&wm.bg_writer_us, 300000);   /* 300 ms */
    usleep(20000);                            /* its 500 us sleep ends, the next is 300 ms */
    copy_in(&wm, 5000, 10000);
    usleep(50000);
    CHECK(atomic_load(&wm.write_lsn) == 5000, "with a 300 ms interval, nothing more is written 50 ms later");
    CHECK(reaches(&wm.write_lsn, 10000), "it is written at the end of that interval");

    atomic_store(&wm.bg_writer_us, WAL_BG_WRITER_US);
    done(&wm);
}

/* A failed write in the writer's step aborts the process. The writer is a
 * thread, so the whole manager is set up inside the child. */
static void test_failed_write_aborts(void)
{
    printf("\n[test_failed_write_aborts]\n");
    fflush(stdout);   /* else the child repeats buffered output */
    pid_t pid = fork();
    if (pid == 0) {
        prctl(PR_SET_DUMPABLE, 0);                     /* no core dump */
        int null_fd = open("/dev/null", O_WRONLY);     /* hide the message */
        if (null_fd >= 0) dup2(null_fd, STDERR_FILENO);

        WalManager wm;
        if (!fresh(&wm)) _exit(1);
        /* Under write_lock, so the writer's step cannot be reading the fd. */
        if (wal_gcl_try_acquire(&wm.write_lock, 1) != WAL_GCL_ACQUIRED) _exit(1);
        wm.pool.slots[wm.curr_slot].fd = -1;           /* every pwrite fails: EBADF */
        copy_in(&wm, 0, 5000);
        wal_gcl_release(&wm.write_lock, 0);
        sleep(2);                                      /* the writer aborts long before */
        _exit(0);
    }
    int status;
    CHECK(pid > 0 && waitpid(pid, &status, 0) == pid &&
          WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT,
          "the writer's failed pwrite aborts the process");
    cleanup();
}

int main(void)
{
    printf("=== test_wal_bg_writer ===\n");
    test_start_stop();
    test_writes_without_commit();
    test_skips_while_leader_holds();
    test_interval_change();
    test_failed_write_aborts();
    printf("\n=== %d/%d passed ===\n", tests_passed, tests_run);
    return tests_passed == tests_run ? 0 : 1;
}
