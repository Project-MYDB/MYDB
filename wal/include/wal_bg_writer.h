#ifndef WAL_BG_WRITER_H
#define WAL_BG_WRITER_H

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include "common.h"

/*
 * wal_bg_writer.h — the WAL's background writer, started and stopped with
 * the WalManager. Every wm->bg_writer_us it tries write_lock once and, if
 * free, runs one write step, so copiers find ring space and commits find
 * less to write. It never waits for the lock and never fsyncs (a rollover
 * in its step still syncs the old segment, as in any write step).
 */

/* Default for wm->bg_writer_us. */
#define WAL_BG_WRITER_US 500u

struct WalManager;

typedef struct {
    pthread_t     thread;
    bool          started;
    _Atomic bool  stop;
    _Atomic bool  io_error;   /* a write step failed; the thread exited */
} WalBgWriter;

/* Starts the thread; wm's ring, locks and pool must be up. */
int wal_bg_writer_start(struct WalManager *wm);

/* Stops and joins the thread (waits up to one interval). A no-op if not
 * started. Returns MYDB_ERR if a write step failed; a failed step is not
 * retried. */
int wal_bg_writer_stop(struct WalManager *wm);

#endif /* WAL_BG_WRITER_H */
