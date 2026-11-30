#include "wal_bg_writer.h"

#include <time.h>
#include "wal_flush.h"
#include "wal_manager.h"

/* Sleep (interval re-read each time), then one write step if write_lock
 * is free. Exits when stopped or after a failed step. */
static void *bg_writer_main(void *arg)
{
    WalManager  *wm = arg;
    WalBgWriter *bw = &wm->bg_writer;

    while (!atomic_load_explicit(&bw->stop, memory_order_acquire)) {
        uint32_t us = atomic_load_explicit(&wm->bg_writer_us, memory_order_relaxed);
        nanosleep(&(struct timespec){ .tv_sec  = us / 1000000u,
                                      .tv_nsec = (long)(us % 1000000u) * 1000L }, NULL);

        uint64_t w = atomic_load_explicit(&wm->write_lsn, memory_order_acquire);
        if (wal_gcl_try_acquire(&wm->write_lock, w + 1) != WAL_GCL_ACQUIRED) continue;

        WalScanResult r;
        int rc = wal_flush_write_chunk(wm, &r);
        wal_gcl_release(&wm->write_lock, atomic_load_explicit(&wm->write_lsn, memory_order_relaxed));
        if (rc != MYDB_OK) {
            atomic_store_explicit(&bw->io_error, true, memory_order_release);
            break;
        }
    }
    return NULL;
}

int wal_bg_writer_start(WalManager *wm)
{
    if (!wm) return MYDB_ERR;
    WalBgWriter *bw = &wm->bg_writer;
    atomic_init(&bw->stop, false);
    atomic_init(&bw->io_error, false);
    if (pthread_create(&bw->thread, NULL, bg_writer_main, wm) != 0) return MYDB_ERR;
    bw->started = true;
    return MYDB_OK;
}

int wal_bg_writer_stop(WalManager *wm)
{
    if (!wm || !wm->bg_writer.started) return MYDB_OK;
    WalBgWriter *bw = &wm->bg_writer;
    atomic_store_explicit(&bw->stop, true, memory_order_release);
    pthread_join(bw->thread, NULL);
    bw->started = false;
    return atomic_load_explicit(&bw->io_error, memory_order_acquire) ? MYDB_ERR : MYDB_OK;
}
