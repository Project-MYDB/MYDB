#include "disk_manager.h"

#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <unistd.h>
#include <string.h>
#include <stdio.h>

/* ------------------------------------------------------------------ */
/*  Internal helpers                                                    */
/* ------------------------------------------------------------------ */

/*
 * Write exactly n bytes to fd at offset. Returns MYDB_OK on success.
 * pwrite may move fewer bytes than asked (a signal, a disk filling up
 * partway), so it is called again from where it stopped, and again on
 * EINTR (review finding 14). Any other error, or a call that moves
 * nothing, is MYDB_ERR.
 */
static int pwrite_all(int fd, const void *buf, size_t n, off_t offset)
{
    const uint8_t *p = buf;
    while (n > 0) {
        ssize_t written = pwrite(fd, p, n, offset);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) return MYDB_ERR;
        p      += written;
        n      -= (size_t)written;
        offset += written;
    }
    return MYDB_OK;
}

/*
 * Read exactly n bytes from fd at offset. Returns MYDB_OK on success.
 * Like pwrite_all: a short read is continued, EINTR is retried. A read
 * that returns 0 means the file ends before n bytes: MYDB_ERR.
 */
static int pread_all(int fd, void *buf, size_t n, off_t offset)
{
    uint8_t *p = buf;
    while (n > 0) {
        ssize_t got = pread(fd, p, n, offset);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return MYDB_ERR;
        p      += got;
        n      -= (size_t)got;
        offset += got;
    }
    return MYDB_OK;
}

/* ------------------------------------------------------------------ */
/*  Public API                                                          */
/* ------------------------------------------------------------------ */

int disk_create(DiskManager *dm, const char *path)
{
    if (!dm || !path) return MYDB_ERR;

    /* O_EXCL ensures we fail if the file already exists */
    int fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0644);
    if (fd < 0) return MYDB_ERR;

    /* Build the file header — sizeof(FileHeader) == PAGE_SIZE due to _pad */
    FileHeader fh;
    memset(&fh, 0, sizeof(fh));
    file_header_write_id(&fh, FILETYPE_RELATION);
    fh.num_pages = 1;   /* only page 0 exists right now */
    fh.table_id  = 0;   /* caller stamps the real persistent id via disk_write_header */
    fh.flags     = 0;   /* caller sets FILEHDR_FLAG_AUTO_INCREMENT if applicable */

    if (pwrite_all(fd, &fh, sizeof(fh), 0) != MYDB_OK) {
        close(fd);
        return MYDB_ERR;
    }

    snprintf(dm->path, sizeof(dm->path), "%s", path);
    dm->fd        = fd;
    dm->num_pages = 1;
    return MYDB_OK;
}

int disk_open(DiskManager *dm, const char *path)
{
    if (!dm || !path) return MYDB_ERR;

    int fd = open(path, O_RDWR);
    if (fd < 0) return MYDB_ERR;

    /* Read page 0 to verify the file and get the current page count */
    FileHeader fh;
    if (pread_all(fd, &fh, sizeof(fh), 0) != MYDB_OK) {
        close(fd);
        return MYDB_ERR;
    }

    int idrc = file_header_check_id(&fh, FILETYPE_RELATION);
    if (idrc != MYDB_OK) {
        close(fd);
        return idrc;
    }

    snprintf(dm->path, sizeof(dm->path), "%s", path);
    dm->fd        = fd;
    dm->num_pages = fh.num_pages;
    return MYDB_OK;
}

int disk_close(DiskManager *dm)
{
    if (!dm || dm->fd < 0) return MYDB_ERR;
    close(dm->fd);
    dm->fd = -1;
    return MYDB_OK;
}

int disk_read_page(DiskManager *dm, uint32_t page_no, uint8_t *buf)
{
    if (!dm || !buf) return MYDB_ERR;
    if (page_no >= dm->num_pages) return MYDB_ERR;

    off_t offset = (off_t)page_no * PAGE_SIZE;
    return pread_all(dm->fd, buf, PAGE_SIZE, offset);
}

int disk_write_page(DiskManager *dm, uint32_t page_no, const uint8_t *buf)
{
    if (!dm || !buf) return MYDB_ERR;
    if (page_no >= dm->num_pages) return MYDB_ERR;

    off_t offset = (off_t)page_no * PAGE_SIZE;
    return pwrite_all(dm->fd, buf, PAGE_SIZE, offset);
}

int disk_alloc_page(DiskManager *dm, uint32_t *new_page_no)
{
    if (!dm || !new_page_no) return MYDB_ERR;

    uint32_t pno       = dm->num_pages;
    uint32_t new_count = pno + 1;
    off_t    offset    = (off_t)pno * PAGE_SIZE;

    /* Extend the file with a zeroed page */
    uint8_t zero[PAGE_SIZE];
    memset(zero, 0, PAGE_SIZE);
    if (pwrite_all(dm->fd, zero, PAGE_SIZE, offset) != MYDB_OK)
        return MYDB_ERR;

    /*
     * Persist updated page count in the file header: only its 4-byte
     * num_pages field, not the whole 16 KB header page (review finding
     * 17). The header has no checksum, so one field can change alone.
     */
    if (pwrite_all(dm->fd, &new_count, sizeof(new_count),
                   (off_t)offsetof(FileHeader, num_pages)) != MYDB_OK)
        return MYDB_ERR;

    /* only after both writes, so a failure leaves the count as it was */
    dm->num_pages = new_count;
    *new_page_no  = pno;
    return MYDB_OK;
}

int disk_read_header(DiskManager *dm, FileHeader *fh)
{
    if (!dm || !fh) return MYDB_ERR;
    return pread_all(dm->fd, fh, sizeof(FileHeader), 0);
}

int disk_write_header(DiskManager *dm, const FileHeader *fh)
{
    if (!dm || !fh) return MYDB_ERR;
    dm->num_pages = fh->num_pages;  /* keep cache in sync */
    return pwrite_all(dm->fd, fh, sizeof(FileHeader), 0);
}

int disk_destroy(const char *path)
{
    if (!path) return MYDB_ERR;
    return (unlink(path) == 0) ? MYDB_OK : MYDB_ERR;
}
