#include "btree.h"
#include <string.h>
#include <stdlib.h>

/* ================================================================== */
/*  Key encode / decode / compare                                     */
/* ================================================================== */

/*
 * For correct sort order in a byte-comparison index, signed integers
 * need the sign bit flipped before storing big-endian.
 * e.g.  -1 (0x80000001 after flip? No: -1 = 0xFFFFFFFF, flip → 0x7FFFFFFF)
 *        0 (0x00000000, flip → 0x80000000)
 *       +1 (0x00000001, flip → 0x80000001)
 * This gives correct byte-lexicographic order for signed integers.
 */

static void put_be32(uint8_t *dst, uint32_t v) {
    dst[0]=(uint8_t)(v>>24); dst[1]=(uint8_t)(v>>16);
    dst[2]=(uint8_t)(v>>8);  dst[3]=(uint8_t)v;
}
static void put_be64(uint8_t *dst, uint64_t v) {
    put_be32(dst,(uint32_t)(v>>32)); put_be32(dst+4,(uint32_t)v);
}
static uint32_t get_be32(const uint8_t *src) {
    return ((uint32_t)src[0]<<24)|((uint32_t)src[1]<<16)|((uint32_t)src[2]<<8)|src[3];
}
static uint64_t get_be64(const uint8_t *src) {
    return ((uint64_t)get_be32(src)<<32)|get_be32(src+4);
}

uint16_t btree_key_encode(const Value *v, uint8_t *out)
{
    switch (v->type) {
    case TYPE_INT: {
        /* Flip sign bit for correct sort order */
        uint32_t u = (uint32_t)v->v.int_val ^ 0x80000000u;
        put_be32(out, u);
        return 4;
    }
    case TYPE_DECIMAL: {
        uint64_t u = (uint64_t)v->v.decimal_val ^ 0x8000000000000000ull;
        put_be64(out, u);
        return 8;
    }
    case TYPE_VARCHAR: {
        /* 2-byte length prefix + raw bytes */
        uint16_t len = v->v.varchar_val.len;
        out[0] = (uint8_t)(len >> 8);
        out[1] = (uint8_t)len;
        memcpy(out + 2, v->v.varchar_val.data, len);
        return (uint16_t)(2 + len);
    }
    case TYPE_BOOL:
        out[0] = v->v.bool_val;
        return 1;
    case TYPE_ENUM:
        out[0] = v->v.enum_val;
        return 1;
    case TYPE_DATE: {
        uint32_t u = (uint32_t)v->v.date_val ^ 0x80000000u;
        put_be32(out, u);
        return 4;
    }
    case TYPE_DATETIME: {
        uint64_t u = (uint64_t)v->v.datetime_val ^ 0x8000000000000000ull;
        put_be64(out, u);
        return 8;
    }
    }
    return 0;
}

void btree_key_decode(const uint8_t *data, uint16_t len, DataType type, Value *out)
{
    out->type    = type;
    out->is_null = 0;
    switch (type) {
    case TYPE_INT:
        out->v.int_val = (int32_t)(get_be32(data) ^ 0x80000000u);
        break;
    case TYPE_DECIMAL:
        out->v.decimal_val = (int64_t)(get_be64(data) ^ 0x8000000000000000ull);
        break;
    case TYPE_VARCHAR: {
        uint16_t slen = ((uint16_t)data[0] << 8) | data[1];
        out->v.varchar_val.len = slen;
        memcpy(out->v.varchar_val.data, data + 2, slen);
        /* Buffer is exactly MAX_VARCHAR_LEN bytes; only NUL-terminate if
         * there is room. Callers must rely on .len for length, not strlen. */
        if (slen < MAX_VARCHAR_LEN)
            out->v.varchar_val.data[slen] = '\0';
        break;
    }
    case TYPE_BOOL:
        out->v.bool_val = data[0];
        break;
    case TYPE_ENUM:
        out->v.enum_val = data[0];
        break;
    case TYPE_DATE:
        out->v.date_val = (int32_t)(get_be32(data) ^ 0x80000000u);
        break;
    case TYPE_DATETIME:
        out->v.datetime_val = (int64_t)(get_be64(data) ^ 0x8000000000000000ull);
        break;
    }
    (void)len;
}

uint16_t btree_key_field_len(const uint8_t *enc, DataType type)
{
    switch (type) {
    case TYPE_INT:
    case TYPE_DATE:     return 4;
    case TYPE_DECIMAL:
    case TYPE_DATETIME: return 8;
    case TYPE_BOOL:
    case TYPE_ENUM:     return 1;
    case TYPE_VARCHAR:  return (uint16_t)(2 + (((uint16_t)enc[0] << 8) | enc[1]));
    }
    return 0;
}

int btree_key_compare(const uint8_t *a, uint16_t alen,
                      const uint8_t *b, uint16_t blen,
                      DataType type)
{
    /* For fixed-size types, a straight byte comparison works because we
       encoded with the sign bit flipped and big-endian byte order.       */
    if (type != TYPE_VARCHAR) {
        uint16_t clen = alen < blen ? alen : blen;
        int r = memcmp(a, b, clen);
        if (r != 0) return r;
        return (int)alen - (int)blen;
    }

    /* VARCHAR: compare by content first, then by length */
    uint16_t la = ((uint16_t)a[0] << 8) | a[1];
    uint16_t lb = ((uint16_t)b[0] << 8) | b[1];
    uint16_t clen = la < lb ? la : lb;
    int r = memcmp(a + 2, b + 2, clen);
    if (r != 0) return r;
    return (int)la - (int)lb;
}

/* ================================================================== */
/*  On-disk record helpers                                            */
/*                                                                    */
/*  Clustered leaf record layout:                                     */
/*    [key_len:2B][key_bytes:key_len][val_len:2B][val_bytes:val_len]  */
/*                                                                    */
/*  Internal node record layout:                                      */
/*    [key_len:2B][key_bytes:key_len][child_page_no:4B]               */
/*                                                                    */
/*  Secondary leaf record layout:                                     */
/*    [key_len:2B][col_key_bytes][pk_bytes]  key_len covers both      */
/*  (T-033, T-036). A secondary tree's key is (column key, PK), so    */
/*  its internal records hold that pair as the separator.             */
/* ================================================================== */

/* Extract the encoded key from a record stored in a page. */
static void record_get_key(const uint8_t *rec, uint8_t *key_out, uint16_t *key_len)
{
    *key_len = ((uint16_t)rec[0] << 8) | rec[1];
    memcpy(key_out, rec + 2, *key_len);
}

/* For internal nodes: get the child page number at the end of the record. */
static uint32_t record_get_child(const uint8_t *rec)
{
    uint16_t klen = ((uint16_t)rec[0] << 8) | rec[1];
    return get_be32(rec + 2 + klen);
}

/* Build an internal-node record: [key_len:2][key][child:4] */
static uint16_t build_internal_record(const uint8_t *key, uint16_t klen,
                                       uint32_t child, uint8_t *out)
{
    out[0] = (uint8_t)(klen >> 8);
    out[1] = (uint8_t)klen;
    memcpy(out + 2, key, klen);
    put_be32(out + 2 + klen, child);
    return (uint16_t)(2 + klen + 4);
}

/* ================================================================== */
/*  BTree initialise                                                  */
/* ================================================================== */

void btree_init(BTree *bt, BufferPool *bp,
                int table_id, uint32_t root_page_no,
                DataType key_type, DataType pk_type, uint8_t is_secondary)
{
    bt->bp           = bp;
    bt->table_id     = table_id;
    bt->root_page_no = root_page_no;
    bt->key_type     = key_type;
    bt->pk_type      = pk_type;
    bt->is_secondary = is_secondary;
}

/* ================================================================== */
/*  Tree traversal helpers                                            */
/* ================================================================== */

/*
 * Compare two keys of this tree.
 *
 * Clustered tree: one key (the PK).
 * Secondary tree: [column key][PK] (T-036, as InnoDB). The column keys
 * are compared first, the PKs only when the column keys are equal, so two
 * rows with the same column value still have different entries. A search
 * key may hold the column key only (a lookup or scan by value): then it
 * is equal to every entry with that value, because only the parts both
 * sides have are compared (InnoDB compares a search tuple with fewer
 * fields the same way).
 */
static int tree_key_compare(const BTree *bt,
                            const uint8_t *a, uint16_t alen,
                            const uint8_t *b, uint16_t blen)
{
    if (!bt->is_secondary)
        return btree_key_compare(a, alen, b, blen, bt->key_type);

    uint16_t la = btree_key_field_len(a, bt->key_type);
    uint16_t lb = btree_key_field_len(b, bt->key_type);
    int r = btree_key_compare(a, la, b, lb, bt->key_type);
    if (r != 0) return r;
    if (alen == la || blen == lb) return 0;   /* one side has no PK part */
    return btree_key_compare(a + la, (uint16_t)(alen - la),
                             b + lb, (uint16_t)(blen - lb), bt->pk_type);
}

/* Compare the key of the record in directory slot i with `key`.
 * The key is compared where it sits in the page ([key_len:2][key]),
 * not copied out first with record_get_key. */
static int slot_key_compare(const BTree *bt, const uint8_t *page, uint16_t i,
                            const uint8_t *key, uint16_t klen)
{
    const uint8_t *rec   = page + page_dir_get(page, i);
    uint16_t       rklen = ((uint16_t)rec[0] << 8) | rec[1];

    return tree_key_compare(bt, rec + 2, rklen, key, klen);
}

/*
 * Binary search of the page directory. The directory is in key order
 * and holds only live records (page_delete_record removes the slot), so
 * halving the range each step is safe.
 *
 *   include_equal = 1: first slot whose key >= key
 *   include_equal = 0: first slot whose key >  key
 *
 * Returns num_dir_slots if no slot qualifies. With a search key that
 * matches several entries (a column value only, in a secondary tree),
 * include_equal = 1 gives the FIRST of them.
 */
static uint16_t directory_search(const BTree *bt, const uint8_t *page,
                                    const uint8_t *key, uint16_t klen,
                                    int include_equal)
{
    uint16_t lo = 0, hi = page_dir_count(page);   /* answer is in [lo, hi] */
    while (lo < hi) {
        uint16_t mid = (uint16_t)(lo + (hi - lo) / 2);
        int cmp = slot_key_compare(bt, page, mid, key, klen);
        if (cmp < 0 || (cmp == 0 && !include_equal))
            lo = (uint16_t)(mid + 1);   /* slot mid is too small: answer is right of it */
        else
            hi = mid;                   /* slot mid qualifies: answer is mid or left of it */
    }
    return lo;
}

/*
 * Search a leaf page for an encoded key.
 *
 * The directory is maintained in key order, so this is a binary search
 * (directory_search) instead of the old straight scan.
 *
 *   found_out = 1, slot_out = matching slot           — exact match
 *   found_out = 0, slot_out = first slot whose key > key (insertion point);
 *                  num_dir_slots if all slots' keys are < key
 */
static void leaf_search(const BTree *bt, const uint8_t *page,
                        const uint8_t *key, uint16_t klen,
                        uint16_t *slot_out, uint8_t *found_out)
{
    uint16_t n    = page_dir_count(page);
    uint16_t slot = directory_search(bt, page, key, klen, 1);

    *slot_out  = slot;
    *found_out = (slot < n &&
                  slot_key_compare(bt, page, slot, key, klen) == 0);
}

/*
 * Find the slot index in a leaf or internal page where a record with
 * the given key should be inserted (first slot whose key >= search key,
 * or num_dir_slots if all are <). Binary search, see directory_search.
 */
static uint16_t find_insertion_slot(const BTree *bt, const uint8_t *page,
                                    const uint8_t *key, uint16_t klen)
{
    return directory_search(bt, page, key, klen, 1);
}

/*
 * Search an internal page for the child page to follow for a given key.
 * Internal records are ordered by separator key in the directory; we
 * follow the rightmost separator <= search key, or the leftmost child
 * (stored in prev_page) if all separators are > key.
 *
 * Binary search: find the first separator > key; the one before it is
 * the rightmost separator <= key.
 *
 * first_equal = 1 is the other rule, for a search that must reach the
 * FIRST of several equal entries (a secondary tree searched by column
 * value only, T-036): follow the rightmost separator < key, i.e. the
 * child before the first separator >= key. With rows sharing a value,
 * a separator can equal the value while the child to its left still
 * holds entries with that value; the default rule would skip them.
 * InnoDB does the same: a PAGE_CUR_GE search uses PAGE_CUR_L on the
 * non-leaf levels (btr_cur_search_to_nth_level).
 */
static uint32_t internal_search(const BTree *bt, const uint8_t *page,
                                  const uint8_t *key, uint16_t klen,
                                  int first_equal)
{
    uint16_t first_above = directory_search(bt, page, key, klen, first_equal);

    if (first_above == 0) {
        PageHeader hdr;
        page_read_header(page, &hdr);
        return hdr.prev_page; /* leftmost child page */
    }
    uint16_t doff = page_dir_get(page, (uint16_t)(first_above - 1));
    return record_get_child(page + doff);
}

/* ================================================================== */
/*  btree_search                                                      */
/* ================================================================== */

/*
 * Search for an encoded key. first_equal picks the descent rule (see
 * internal_search). With first_equal = 1 the first entry >= key can be
 * the first entry of a later leaf (every entry of the leaf reached is
 * < key), so the search then moves right along the leaf chain, past any
 * empty leaves, to the next entry.
 */
static int search_encoded(BTree *bt, const uint8_t *enc_key, uint16_t enc_len,
                          int first_equal, BTreeSearchResult *result)
{
    result->found = 0;

    if (bt->root_page_no == INVALID_PAGE) {
        result->page_no = INVALID_PAGE;
        result->slot_no = 0;
        return MYDB_OK;
    }

    uint32_t cur_pno = bt->root_page_no;

    /* Descend from root to leaf */
    while (1) {
        int fi_page;
        uint8_t *page = bp_fetch_page(bt->bp, bt->table_id, cur_pno, BP_LATCH_S, BP_FETCH_READ, &fi_page);
        if (!page) return MYDB_ERR;

        PageHeader hdr;
        page_read_header(page, &hdr);

        if (hdr.page_type != PAGE_TYPE_INTERNAL) {
            /* Leaf page — do the final search */
            uint16_t slot;
            uint8_t  found;
            leaf_search(bt, page, enc_key, enc_len, &slot, &found);

            while (first_equal && slot == page_dir_count(page) &&
                   hdr.next_page != INVALID_PAGE) {
                uint32_t next = hdr.next_page;
                bp_release_page(bt->bp, fi_page, BP_LATCH_S, 0);
                cur_pno = next;
                page = bp_fetch_page(bt->bp, bt->table_id, cur_pno, BP_LATCH_S, BP_FETCH_READ, &fi_page);
                if (!page) return MYDB_ERR;
                page_read_header(page, &hdr);
                slot  = 0;
                found = (page_dir_count(page) > 0 &&
                         slot_key_compare(bt, page, 0, enc_key, enc_len) == 0);
            }
            bp_release_page(bt->bp, fi_page, BP_LATCH_S, 0);

            result->page_no = cur_pno;
            result->slot_no = slot;
            result->found   = found;
            return MYDB_OK;
        }

        /* Internal page — find child to follow */
        uint32_t child = internal_search(bt, page, enc_key, enc_len, first_equal);
        bp_release_page(bt->bp, fi_page, BP_LATCH_S, 0);
        cur_pno = child;
    }
}

int btree_search(BTree *bt, const Value *key, BTreeSearchResult *result)
{
    uint8_t  enc_key[MAX_VARCHAR_LEN + 2];
    uint16_t enc_len = btree_key_encode(key, enc_key);

    /* A secondary tree is searched by column value only, which can match
     * several entries: go to the first of them (T-036). */
    return search_encoded(bt, enc_key, enc_len, bt->is_secondary != 0, result);
}

/* ================================================================== */
/*  Split helpers                                                     */
/*                                                                    */
/*  When a leaf is full we:                                           */
/*    1. Allocate a new right page                                    */
/*    2. Move the upper half of records to the new page               */
/*    3. Return the separator key (first key of new right page) and   */
/*       the new right page number to the caller so it can insert     */
/*       the separator into the parent.                               */
/* ================================================================== */

/*
 * Split leaf page `left_pno`. Records are split at the median.
 * Returns the separator key + new right page number.
 * The caller is responsible for updating the parent.
 */
static int leaf_split(BTree *bt, uint32_t left_pno,
                      uint8_t *sep_key_out, uint16_t *sep_klen_out,
                      uint32_t *right_pno_out)
{
    int fi_left;
    uint8_t *left = bp_fetch_page(bt->bp, bt->table_id, left_pno, BP_LATCH_X, BP_FETCH_READ, &fi_left);
    if (!left) return MYDB_ERR;

    /*
     * Collect all live records into a scratch buffer BEFORE we call
     * page_init (which zeroes the page and would invalidate any pointer
     * we kept into it).
     *
     * We store: [rec_size:2B][rec_bytes...] sequentially in scratch[].
     */
    uint8_t  scratch[PAGE_SIZE];
    uint16_t scratch_off = 0;
    uint16_t rec_off[2048];   /* offset of each record inside scratch */
    uint16_t rec_sz[2048];
    uint16_t live_count = 0;

    uint16_t n = page_dir_count(left);
    for (uint16_t i = 0; i < n && live_count < 2048; i++) {
        uint16_t doff, dsz;
        if (page_get_record(left, i, &doff, &dsz) == MYDB_OK) {
            rec_off[live_count]  = scratch_off;
            rec_sz[live_count]   = dsz;
            memcpy(scratch + scratch_off, left + doff, dsz);
            scratch_off = (uint16_t)(scratch_off + dsz);
            live_count++;
        }
    }

    uint16_t mid = live_count / 2;

    /* Save prev_page before page_init zeros everything */
    PageHeader lhdr_saved;
    page_read_header(left, &lhdr_saved);
    uint32_t orig_prev = lhdr_saved.prev_page;
    uint32_t orig_next = lhdr_saved.next_page;

    /* Allocate new right page */
    uint32_t right_pno;
    int fi_right;
    uint8_t *right = NULL;
    if (bp_alloc_page(bt->bp, bt->table_id, &right_pno) == MYDB_OK)
        right = bp_fetch_page(bt->bp, bt->table_id, right_pno, BP_LATCH_X,
                               BP_FETCH_NEW, &fi_right);
    if (!right) { bp_release_page(bt->bp, fi_left, BP_LATCH_X, 0); return MYDB_ERR; }
    PageType leaf_type = bt->is_secondary ? PAGE_TYPE_INDEX : PAGE_TYPE_DATA;
    page_init(right, right_pno, leaf_type);

    /* Re-initialise left (this zeroes it; that is fine — we have copies in scratch) */
    page_init(left, left_pno, leaf_type);

    /* Restore leaf-chain pointers:  orig_prev ← left ↔ right → orig_next */
    PageHeader lhdr, rhdr;
    page_read_header(left, &lhdr);
    page_read_header(right, &rhdr);
    lhdr.prev_page = orig_prev;
    lhdr.next_page = right_pno;
    rhdr.prev_page = left_pno;
    rhdr.next_page = orig_next;
    page_write_header(left,  &lhdr);
    page_write_header(right, &rhdr);

    /* Update the old right neighbour's prev pointer if it exists */
    if (orig_next != INVALID_PAGE) {
        int fi_nbr;
        uint8_t *nbr = bp_fetch_page(bt->bp, bt->table_id, orig_next, BP_LATCH_X, BP_FETCH_READ, &fi_nbr);
        if (nbr) {
            PageHeader nhdr; page_read_header(nbr, &nhdr);
            nhdr.prev_page = right_pno;
            page_write_header(nbr, &nhdr);
            bp_release_page(bt->bp, fi_nbr, BP_LATCH_X, 1);
        }
    }

    /* Re-insert lower half into left (records already in key order in scratch) */
    for (uint16_t i = 0; i < mid; i++) {
        page_insert_record(left, scratch + rec_off[i], rec_sz[i], i);
    }

    /* Insert upper half into right */
    for (uint16_t i = mid; i < live_count; i++) {
        page_insert_record(right, scratch + rec_off[i], rec_sz[i], (uint16_t)(i - mid));
    }

    /* Separator = first key of the new right page (copy-up for leaf nodes) */
    uint16_t rdoff = page_dir_get(right, 0);
    record_get_key(right + rdoff, sep_key_out, sep_klen_out);

    bp_release_page(bt->bp, fi_left, BP_LATCH_X, 1);
    bp_release_page(bt->bp, fi_right, BP_LATCH_X, 1);

    *right_pno_out = right_pno;
    return MYDB_OK;
}

/*
 * Split an internal page at `int_pno`. Similar to leaf split but
 * the middle key is pushed up (not copied up) — it is removed from
 * both children.
 */
static int internal_split(BTree *bt, uint32_t int_pno,
                           uint8_t *sep_key_out, uint16_t *sep_klen_out,
                           uint32_t *right_pno_out)
{
    int fi_page;
    uint8_t *page = bp_fetch_page(bt->bp, bt->table_id, int_pno, BP_LATCH_X, BP_FETCH_READ, &fi_page);
    if (!page) return MYDB_ERR;

    /* Copy all records into scratch before page_init zeroes the page */
    uint8_t  scratch[PAGE_SIZE];
    uint16_t scratch_off = 0;
    uint16_t rec_off[2048];
    uint16_t rec_sz[2048];
    uint16_t cnt = 0;

    uint16_t n = page_dir_count(page);
    for (uint16_t i = 0; i < n && cnt < 2048; i++) {
        uint16_t doff, dsz;
        if (page_get_record(page, i, &doff, &dsz) == MYDB_OK) {
            rec_off[cnt] = scratch_off;
            rec_sz[cnt]  = dsz;
            memcpy(scratch + scratch_off, page + doff, dsz);
            scratch_off = (uint16_t)(scratch_off + dsz);
            cnt++;
        }
    }

    PageHeader hdr;
    page_read_header(page, &hdr);
    uint32_t leftmost_child = hdr.prev_page;

    uint16_t mid = cnt / 2;

    /* Copy the separator key from scratch (push-up: mid key goes to parent) */
    record_get_key(scratch + rec_off[mid], sep_key_out, sep_klen_out);
    uint32_t mid_child = record_get_child(scratch + rec_off[mid]);

    /* Allocate new right internal page */
    uint32_t right_pno;
    int fi_right;
    uint8_t *right = NULL;
    if (bp_alloc_page(bt->bp, bt->table_id, &right_pno) == MYDB_OK)
        right = bp_fetch_page(bt->bp, bt->table_id, right_pno, BP_LATCH_X,
                               BP_FETCH_NEW, &fi_right);
    if (!right) { bp_release_page(bt->bp, fi_page, BP_LATCH_X, 0); return MYDB_ERR; }
    page_init(right, right_pno, PAGE_TYPE_INTERNAL);

    /* Right page's leftmost child = mid_child */
    PageHeader rhdr;
    page_read_header(right, &rhdr);
    rhdr.prev_page = mid_child;
    page_write_header(right, &rhdr);

    /* Insert upper half (after mid) into right */
    for (uint16_t i = mid + 1; i < cnt; i++) {
        page_insert_record(right, scratch + rec_off[i], rec_sz[i], (uint16_t)(i - mid - 1));
    }

    /* Rebuild left with lower half (before mid) */
    page_init(page, int_pno, PAGE_TYPE_INTERNAL);
    PageHeader lhdr;
    page_read_header(page, &lhdr);
    lhdr.prev_page = leftmost_child;
    page_write_header(page, &lhdr);

    for (uint16_t i = 0; i < mid; i++) {
        page_insert_record(page, scratch + rec_off[i], rec_sz[i], i);
    }

    bp_release_page(bt->bp, fi_page, BP_LATCH_X, 1);
    bp_release_page(bt->bp, fi_right, BP_LATCH_X, 1);

    *right_pno_out = right_pno;
    return MYDB_OK;
}

/* ================================================================== */
/*  btree_insert                                                        */
/*                                                                      */
/*  Uses a path stack to track parent pages during descent so we can   */
/*  propagate splits back up without a second traversal.               */
/* ================================================================== */

#define MAX_TREE_HEIGHT 16

int btree_insert(BTree *bt, const Value *key,
                 const uint8_t *record, uint16_t record_len,
                 RID *out_rid)
{
    /*
     * The key that places the record. Clustered tree: the PK. Secondary
     * tree: (column key, PK), which is the key part of the record itself
     * (T-036), so it is read from the record.
     */
    uint8_t  enc_key[BTREE_MAX_KEY];
    uint16_t enc_len;
    if (bt->is_secondary) {
        enc_len = ((uint16_t)record[0] << 8) | record[1];
        memcpy(enc_key, record + 2, enc_len);
    } else {
        enc_len = btree_key_encode(key, enc_key);
    }

    /* Unique secondary: no other entry may have this column value. The
     * entry keys all differ (they include the PK), so this is a search by
     * the value alone. */
    if (bt->is_secondary == 1) {
        BTreeSearchResult r;
        if (btree_search(bt, key, &r) != MYDB_OK) return MYDB_ERR;
        if (r.found) return MYDB_ERR_DUPLICATE;
    }

    /* --- Empty tree: create the first root leaf page --- */
    if (bt->root_page_no == INVALID_PAGE) {
        uint32_t root_pno;
        int fi_root;
        uint8_t *root = NULL;
        if (bp_alloc_page(bt->bp, bt->table_id, &root_pno) == MYDB_OK)
            root = bp_fetch_page(bt->bp, bt->table_id, root_pno, BP_LATCH_X,
                                  BP_FETCH_NEW, &fi_root);
        if (!root) return MYDB_ERR;
        page_init(root, root_pno, bt->is_secondary ? PAGE_TYPE_INDEX : PAGE_TYPE_DATA);

        int rc = page_insert_record(root, record, record_len, 0);
        bp_release_page(bt->bp, fi_root, BP_LATCH_X, 1);
        if (rc != MYDB_OK) return rc;

        bt->root_page_no = root_pno;

        /* Root page lives in __schema.mydb (RelationDef.root_page_no), not
         * in this file's own FileHeader — nothing here reads it back. */

        if (out_rid) { out_rid->page_no = root_pno; out_rid->slot_no = 0; }
        return MYDB_OK;
    }

    /* --- Path stack: store page numbers from root to leaf --- */
    uint32_t path[MAX_TREE_HEIGHT];
    int      depth = 0;

    /* Descend to the correct leaf, recording the path */
    uint32_t cur_pno = bt->root_page_no;
    while (1) {
        int fi_page;
        uint8_t *page = bp_fetch_page(bt->bp, bt->table_id, cur_pno, BP_LATCH_S, BP_FETCH_READ, &fi_page);
        if (!page) return MYDB_ERR;

        PageHeader hdr;
        page_read_header(page, &hdr);

        if (hdr.page_type != PAGE_TYPE_INTERNAL) {
            /* Leaf found — check for duplicate key */
            uint16_t slot; uint8_t found;
            leaf_search(bt, page, enc_key, enc_len, &slot, &found);
            bp_release_page(bt->bp, fi_page, BP_LATCH_S, 0);

            /* Clustered: the PK exists. Secondary: this exact (key, PK)
             * entry exists. Rows sharing a column value in a non-unique
             * index have different PKs, so they never get here: they sit
             * next to each other in PK order (T-036). */
            if (found) return MYDB_ERR_DUPLICATE;
            path[depth++] = cur_pno;
            break;
        }

        /* Internal page */
        uint32_t child = internal_search(bt, page, enc_key, enc_len, 0);
        bp_release_page(bt->bp, fi_page, BP_LATCH_S, 0);
        path[depth++] = cur_pno;
        cur_pno = child;
    }

    /* `cur_pno` is now the leaf page. Try to insert directly. */
    int fi_leaf;
    uint8_t *leaf = bp_fetch_page(bt->bp, bt->table_id, cur_pno, BP_LATCH_X, BP_FETCH_READ, &fi_leaf);
    if (!leaf) return MYDB_ERR;

    uint16_t at = find_insertion_slot(bt, leaf, enc_key, enc_len);
    int rc = page_insert_record(leaf, record, record_len, at);

    if (rc == MYDB_OK) {
        /* Simple case: record fit without a split */
        if (out_rid) { out_rid->page_no = cur_pno; out_rid->slot_no = at; }
        bp_release_page(bt->bp, fi_leaf, BP_LATCH_X, 1);
        return MYDB_OK;
    }

    /*
     * Split at the end (T-018, the PostgreSQL rule): the leaf is the last
     * leaf of the tree and the new key is bigger than every key in it.
     * That is the ascending-key pattern (AUTO_INCREMENT, timestamps).
     * A middle split would leave the left half half-empty forever, since
     * every later key is bigger and goes right. Instead the full leaf is
     * left as it is and the new key starts a new, empty last leaf. Any
     * other split (random keys, an UPDATE re-inserting an old key) stays
     * a middle split.
     */
    PageHeader leaf_hdr;
    page_read_header(leaf, &leaf_hdr);
    int split_at_end = (at == page_dir_count(leaf) &&
                        leaf_hdr.next_page == INVALID_PAGE);

    bp_release_page(bt->bp, fi_leaf, BP_LATCH_X, 0);

    /* Only a full page should drive us into a split. Any other error
     * (bad args, invalid slot) is a real bug — propagate it. */
    if (rc != MYDB_ERR_FULL) return rc;

    /* --- Leaf is full: split and propagate up the path --- */
    uint8_t  sep_key[BTREE_MAX_KEY];
    uint16_t sep_klen;
    uint32_t right_pno;

    if (split_at_end) {
        /* New empty last leaf after the full one; the separator is the
         * new key, so the insert below puts the record there. */
        int fi_right;
        uint8_t *right = NULL;
        if (bp_alloc_page(bt->bp, bt->table_id, &right_pno) == MYDB_OK)
            right = bp_fetch_page(bt->bp, bt->table_id, right_pno, BP_LATCH_X,
                                   BP_FETCH_NEW, &fi_right);
        if (!right) return MYDB_ERR;
        page_init(right, right_pno, bt->is_secondary ? PAGE_TYPE_INDEX : PAGE_TYPE_DATA);
        PageHeader rhdr;
        page_read_header(right, &rhdr);
        rhdr.prev_page = cur_pno;
        rhdr.next_page = INVALID_PAGE;
        page_write_header(right, &rhdr);
        bp_release_page(bt->bp, fi_right, BP_LATCH_X, 1);

        int fi_left;
        uint8_t *left = bp_fetch_page(bt->bp, bt->table_id, cur_pno, BP_LATCH_X, BP_FETCH_READ, &fi_left);
        if (!left) return MYDB_ERR;
        PageHeader lhdr;
        page_read_header(left, &lhdr);
        lhdr.next_page = right_pno;
        page_write_header(left, &lhdr);
        bp_release_page(bt->bp, fi_left, BP_LATCH_X, 1);

        memcpy(sep_key, enc_key, enc_len);
        sep_klen = enc_len;
    } else if (leaf_split(bt, cur_pno, sep_key, &sep_klen, &right_pno) != MYDB_OK) {
        return MYDB_ERR;
    }

    /* Now insert the original record into the correct half */
    int cmp = tree_key_compare(bt, enc_key, enc_len, sep_key, sep_klen);
    uint32_t insert_pno = (cmp < 0) ? cur_pno : right_pno;

    int fi_ins_page;
    uint8_t *ins_page = bp_fetch_page(bt->bp, bt->table_id, insert_pno, BP_LATCH_X, BP_FETCH_READ, &fi_ins_page);
    if (!ins_page) return MYDB_ERR;

    uint16_t ins_at = find_insertion_slot(bt, ins_page, enc_key, enc_len);
    page_insert_record(ins_page, record, record_len, ins_at);
    if (out_rid) { out_rid->page_no = insert_pno; out_rid->slot_no = ins_at; }
    bp_release_page(bt->bp, fi_ins_page, BP_LATCH_X, 1);

    /* --- Propagate split up the path (internal node insertions) ---
     *
     * We work from depth-2 (parent of leaf) up to the root.
     * Each time we insert (sep_key → right_pno) into the parent.
     * If the parent is also full, we split it and continue.
     */
    for (int level = depth - 2; level >= 0; level--) {
        uint32_t parent_pno = path[level];
        int fi_parent;
        uint8_t *parent = bp_fetch_page(bt->bp, bt->table_id, parent_pno, BP_LATCH_X, BP_FETCH_READ, &fi_parent);
        if (!parent) return MYDB_ERR;

        /* Build internal record: [sep_key_len:2][sep_key][right_pno:4] */
        uint8_t  int_rec[BTREE_MAX_KEY + 2 + 4];
        uint16_t int_rec_len = build_internal_record(sep_key, sep_klen, right_pno, int_rec);

        uint16_t pat = find_insertion_slot(bt, parent, sep_key, sep_klen);
        rc = page_insert_record(parent, int_rec, int_rec_len, pat);
        if (rc == MYDB_OK) {
            bp_release_page(bt->bp, fi_parent, BP_LATCH_X, 1);
            return MYDB_OK; /* no more splits needed */
        }

        /* The split started at the end of the last leaf, so every parent
         * on the path is the last page on its level; if the separator also
         * goes at the end, split this parent at the end too (T-018). */
        split_at_end = split_at_end && (pat == page_dir_count(parent));

        bp_release_page(bt->bp, fi_parent, BP_LATCH_X, 0);

        /* Only split on a genuinely full parent — propagate other errors. */
        if (rc != MYDB_ERR_FULL) return rc;

        if (split_at_end) {
            /*
             * The full parent is left as it is. A new internal page with
             * no records takes right_pno as its leftmost child (prev_page),
             * and sep_key is pushed up unchanged to point at it: keys
             * >= sep_key go to the new page and on to right_pno, smaller
             * keys stay on the old parent.
             */
            uint32_t new_int_pno;
            int fi_new_int;
            uint8_t *new_int = NULL;
            if (bp_alloc_page(bt->bp, bt->table_id, &new_int_pno) == MYDB_OK)
                new_int = bp_fetch_page(bt->bp, bt->table_id, new_int_pno, BP_LATCH_X,
                                         BP_FETCH_NEW, &fi_new_int);
            if (!new_int) return MYDB_ERR;
            page_init(new_int, new_int_pno, PAGE_TYPE_INTERNAL);
            PageHeader nhdr;
            page_read_header(new_int, &nhdr);
            nhdr.prev_page = right_pno;   /* leftmost child */
            page_write_header(new_int, &nhdr);
            bp_release_page(bt->bp, fi_new_int, BP_LATCH_X, 1);

            right_pno = new_int_pno;      /* sep_key stays the same */
            continue;
        }

        /* Parent is full — split it too */
        uint8_t  new_sep[BTREE_MAX_KEY];
        uint16_t new_sep_len;
        uint32_t new_right_pno;
        if (internal_split(bt, parent_pno, new_sep, &new_sep_len, &new_right_pno) != MYDB_OK)
            return MYDB_ERR;

        /* Insert the int_rec into the correct half of the split parent */
        cmp = tree_key_compare(bt, sep_key, sep_klen, new_sep, new_sep_len);
        uint32_t ins_pno = (cmp < 0) ? parent_pno : new_right_pno;
        int fi_ins_par;
        uint8_t *ins_par = bp_fetch_page(bt->bp, bt->table_id, ins_pno, BP_LATCH_X, BP_FETCH_READ, &fi_ins_par);
        if (ins_par) {
            uint16_t at2 = find_insertion_slot(bt, ins_par, sep_key, sep_klen);
            page_insert_record(ins_par, int_rec, int_rec_len, at2);
            bp_release_page(bt->bp, fi_ins_par, BP_LATCH_X, 1);
        }

        sep_klen  = new_sep_len;
        memcpy(sep_key, new_sep, new_sep_len);
        right_pno = new_right_pno;
    }

    /*
     * --- Root split: the root page keeps its number ---
     *
     * The root has split into itself (left half) and right_pno. Instead
     * of making a new page the root, the left half moves out to a new
     * page and the root page becomes the parent of both halves (as InnoDB
     * does, btr_root_raise_and_insert):
     *
     *   before:  root [left half]  →  right_pno [right half]
     *   after:   root [→ new_left | sep_key → right_pno]
     *
     * So bt->root_page_no never changes after the tree is created, and
     * nothing outside the tree (RelationDef.root_page_no) has to follow a
     * root split. The rows in the left half get new page numbers; a RID
     * is only a hint (deletes go by PK) and secondary entries hold the
     * PK, so nothing points at them by page.
     */
    uint32_t root_pno = bt->root_page_no;

    /* 1. Copy the root's contents (the left half) to a new page. */
    uint32_t new_left_pno;
    int fi_new_left;
    uint8_t *new_left = NULL;
    if (bp_alloc_page(bt->bp, bt->table_id, &new_left_pno) == MYDB_OK)
        new_left = bp_fetch_page(bt->bp, bt->table_id, new_left_pno, BP_LATCH_X,
                                  BP_FETCH_NEW, &fi_new_left);
    if (!new_left) return MYDB_ERR;
    int fi_root;
    uint8_t *root = bp_fetch_page(bt->bp, bt->table_id, root_pno, BP_LATCH_X, BP_FETCH_READ, &fi_root);
    if (!root) { bp_release_page(bt->bp, fi_new_left, BP_LATCH_X, 0); return MYDB_ERR; }
    memcpy(new_left, root, PAGE_SIZE);

    PageHeader nl_hdr;
    page_read_header(new_left, &nl_hdr);
    nl_hdr.page_no = new_left_pno;
    page_write_header(new_left, &nl_hdr);
    int root_was_leaf = (nl_hdr.page_type != PAGE_TYPE_INTERNAL);
    bp_release_page(bt->bp, fi_new_left, BP_LATCH_X, 1);

    /* 2. A leaf root: the right half's prev_page pointed at the root; it
     *    now points at the new left page (whose next_page, copied, is
     *    already right_pno). An internal page's prev_page is its leftmost
     *    child, which is right as it is. */
    if (root_was_leaf) {
        int fi_right;
        uint8_t *right = bp_fetch_page(bt->bp, bt->table_id, right_pno, BP_LATCH_X, BP_FETCH_READ, &fi_right);
        if (!right) { bp_release_page(bt->bp, fi_root, BP_LATCH_X, 0); return MYDB_ERR; }
        PageHeader r_hdr;
        page_read_header(right, &r_hdr);
        r_hdr.prev_page = new_left_pno;
        page_write_header(right, &r_hdr);
        bp_release_page(bt->bp, fi_right, BP_LATCH_X, 1);
    }

    /* 3. This insert's record may have landed in the left half. */
    if (out_rid && out_rid->page_no == root_pno) out_rid->page_no = new_left_pno;

    /* 4. The root page becomes the parent: leftmost child = the new left
     *    page, one record sep_key → right_pno. */
    page_init(root, root_pno, PAGE_TYPE_INTERNAL);
    PageHeader nr_hdr;
    page_read_header(root, &nr_hdr);
    nr_hdr.prev_page = new_left_pno; /* leftmost child */
    page_write_header(root, &nr_hdr);

    uint8_t  int_rec[BTREE_MAX_KEY + 2 + 4];
    uint16_t int_rec_len = build_internal_record(sep_key, sep_klen, right_pno, int_rec);
    page_insert_record(root, int_rec, int_rec_len, 0);
    bp_release_page(bt->bp, fi_root, BP_LATCH_X, 1);

    /* bt->root_page_no is unchanged: the root page lives in
     * __schema.mydb (RelationDef.root_page_no), written once when the
     * tree is created, and a root split no longer changes it. Nothing
     * here reads FileHeader back. */

    return MYDB_OK;
}

/* ================================================================== */
/*  btree_delete                                                      */
/* ================================================================== */

int btree_delete(BTree *bt, const Value *key, const Value *pk)
{
    /* Clustered: the PK. Secondary: (column key, PK), so only this row's
     * entry matches, not another row's entry with the same value (T-036). */
    uint8_t  enc_key[BTREE_MAX_KEY];
    uint16_t enc_len = btree_key_encode(key, enc_key);
    if (bt->is_secondary) {
        if (!pk) return MYDB_ERR;
        enc_len = (uint16_t)(enc_len + btree_key_encode(pk, enc_key + enc_len));
    }

    BTreeSearchResult res;
    if (search_encoded(bt, enc_key, enc_len, 0, &res) != MYDB_OK) return MYDB_ERR;
    if (!res.found) return MYDB_ERR_NOT_FOUND;

    int fi_page;
    uint8_t *page = bp_fetch_page(bt->bp, bt->table_id, res.page_no, BP_LATCH_X, BP_FETCH_READ, &fi_page);
    if (!page) return MYDB_ERR;

    int rc = page_delete_record(page, res.slot_no);
    bp_release_page(bt->bp, fi_page, BP_LATCH_X, (rc == MYDB_OK) ? 1 : 0);
    return rc;
}

/* ================================================================== */
/*  Cursor                                                            */
/* ================================================================== */

/*
 * Walk down the leftmost path to find the leftmost leaf page.
 * The leftmost child at each internal level is in hdr.prev_page.
 */
static uint32_t find_leftmost_leaf(BTree *bt)
{
    if (bt->root_page_no == INVALID_PAGE) return INVALID_PAGE;

    uint32_t pno = bt->root_page_no;
    while (1) {
        int fi_page;
        uint8_t *page = bp_fetch_page(bt->bp, bt->table_id, pno, BP_LATCH_S, BP_FETCH_READ, &fi_page);
        if (!page) return INVALID_PAGE;

        PageHeader hdr;
        page_read_header(page, &hdr);

        if (hdr.page_type != PAGE_TYPE_INTERNAL) {
            bp_release_page(bt->bp, fi_page, BP_LATCH_S, 0);
            return pno;
        }

        uint32_t next = hdr.prev_page; /* leftmost child */
        bp_release_page(bt->bp, fi_page, BP_LATCH_S, 0);
        pno = next;
    }
}

uint8_t btree_compute_height(BTree *bt)
{
    if (bt->root_page_no == INVALID_PAGE) return 0;

    uint8_t  h   = 0;
    uint32_t pno = bt->root_page_no;

    while (1) {
        int fi_page;
        uint8_t *page = bp_fetch_page(bt->bp, bt->table_id, pno, BP_LATCH_S, BP_FETCH_READ, &fi_page);
        if (!page) return h;   /* best-effort on I/O error */
        h++;

        PageHeader hdr;
        page_read_header(page, &hdr);

        if (hdr.page_type != PAGE_TYPE_INTERNAL) {
            bp_release_page(bt->bp, fi_page, BP_LATCH_S, 0);
            return h;
        }

        uint32_t next = hdr.prev_page;  /* leftmost child */
        bp_release_page(bt->bp, fi_page, BP_LATCH_S, 0);
        pno = next;
    }
}

int btree_cursor_open(BTree *bt, Cursor *cur)
{
    cur->tree      = bt;
    cur->done      = 0;
    cur->page_no   = find_leftmost_leaf(bt);
    cur->next_slot = 0;

    if (cur->page_no == INVALID_PAGE) {
        cur->done = 1;
    }
    return MYDB_OK;
}

int btree_cursor_open_at(BTree *bt, const Value *lo, Cursor *cur)
{
    cur->tree      = bt;
    cur->done      = 0;
    cur->next_slot = 0;
    cur->page_no   = INVALID_PAGE;

    BTreeSearchResult res;
    if (btree_search(bt, lo, &res) != MYDB_OK) return MYDB_ERR;

    if (res.page_no == INVALID_PAGE) {
        cur->done = 1;
        return MYDB_OK;
    }

    cur->page_no   = res.page_no;
    cur->next_slot = res.slot_no;
    return MYDB_OK;
}

int btree_cursor_next(Cursor *cur, uint8_t *data_out, uint16_t *len)
{
    if (cur->done) return MYDB_ERR_NOT_FOUND;

    while (!cur->done) {
        int fi_page;
        uint8_t *page = bp_fetch_page(cur->tree->bp, cur->tree->table_id,
                                       cur->page_no, BP_LATCH_S, BP_FETCH_READ, &fi_page);
        if (!page) return MYDB_ERR;

        PageHeader hdr;
        page_read_header(page, &hdr);

        if (cur->next_slot < hdr.num_dir_slots) {
            uint16_t doff, dsz;
            if (page_get_record(page, cur->next_slot, &doff, &dsz) == MYDB_OK) {
                cur->last_page_no = cur->page_no;
                cur->last_slot    = cur->next_slot;
                cur->next_slot++;
                memcpy(data_out, page + doff, dsz);
                *len = dsz;
                bp_release_page(cur->tree->bp, fi_page, BP_LATCH_S, 0);
                return MYDB_OK;
            }
            /* Shouldn't happen: directory only references live records */
            cur->next_slot++;
            bp_release_page(cur->tree->bp, fi_page, BP_LATCH_S, 0);
            continue;
        }

        /* End of this leaf — follow next_page */
        uint32_t next_pno = hdr.next_page;
        bp_release_page(cur->tree->bp, fi_page, BP_LATCH_S, 0);

        if (next_pno == INVALID_PAGE || next_pno == 0) {
            cur->done = 1;
        } else {
            cur->page_no   = next_pno;
            cur->next_slot = 0;
        }
    }

    return MYDB_ERR_NOT_FOUND;
}

void btree_cursor_close(Cursor *cur)
{
    cur->done = 1;
}
