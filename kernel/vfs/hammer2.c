/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026, ASD Project Contributors
 *
 * ASD HAMMER2 — copy-on-write, checksummed root filesystem.
 *
 * On-disk layout (16 KiB blocks):
 *   block 0            reserved
 *   block 1            volume header (primary)
 *   block 2            volume header (backup)
 *   imap_start..       inode allocation bitmap
 *   bmap_start..       block allocation bitmap
 *   itbl_start..       inode table (64 inodes per block)
 *   data_start..       file/directory data blocks
 *
 * Every reference to a block carries its logical size and a CRC32C
 * checksum.  File data is written to a freshly allocated block and the
 * old block is released only after the inode has been committed, which
 * gives copy-on-write semantics for ordinary file updates.
 */

#include "hammer2.h"
#include "vfs.h"
#include "../block/block.h"
#include "../mm/mm.h"
#include <stddef.h>
#include <string.h>

#define H2_MAGIC            0x32414D48U   /* "HAM2" */
#define H2_INODE_MAGIC      0x324E4948U   /* "HIN2" */
#define H2_VERSION          1U
#define H2_BLOCK_SIZE       16384U
#define H2_INODE_SIZE       256U
#define H2_INODES_PER_BLK   (H2_BLOCK_SIZE / H2_INODE_SIZE)
#define H2_DIRECT_REFS      10U
#define H2_INDIRECT_REFS    (H2_BLOCK_SIZE / 16U)
#define H2_MAX_FILE_BLOCKS  (H2_DIRECT_REFS + H2_INDIRECT_REFS)
#define H2_ROOT_INO         1U
#define H2_IFDIR            0040000U
#define H2_IFREG            0100000U
#define H2_DIRENT_HDR       12U
#define H2_LABEL_LEN        32U

typedef struct {
    uint64_t off;      /* block number on the volume                  */
    uint32_t size;     /* valid bytes in the block (<= 16384)         */
    uint32_t crc;      /* CRC32C of the full 16 KiB block             */
} __attribute__((packed)) h2_bref_t;

typedef struct {
    uint32_t   magic;
    uint16_t   mode;
    uint16_t   nlink;
    uint32_t   uid;
    uint32_t   gid;
    uint64_t   size;
    uint64_t   atime;
    uint64_t   mtime;
    uint64_t   ctime;
    h2_bref_t  refs[H2_DIRECT_REFS];
    h2_bref_t  indirect;   /* block of H2_INDIRECT_REFS blockrefs      */
    uint32_t   flags;
    uint32_t   crc;        /* CRC32C over the preceding fields          */
    uint8_t    pad[24];
} __attribute__((packed)) h2_inode_t;

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t block_size;
    uint32_t inode_size;
    uint64_t total_blocks;
    uint64_t free_blocks;
    uint32_t inode_count;
    uint32_t free_inodes;
    uint32_t imap_start;
    uint32_t imap_blocks;
    uint32_t bmap_start;
    uint32_t bmap_blocks;
    uint32_t itbl_start;
    uint32_t data_start;
    uint32_t root_ino;
    uint32_t flags;
    uint64_t fsid;
    char     label[H2_LABEL_LEN];
    uint32_t crc;
    uint32_t reserved[8];
} __attribute__((packed)) h2_sb_t;

typedef struct {
    uint32_t hash;
    uint32_t ino;
    uint16_t rec_len;
    uint8_t  name_len;
    uint8_t  type;      /* 1 = file, 2 = directory */
} __attribute__((packed)) h2_dirent_t;

_Static_assert(sizeof(h2_bref_t) == 16, "bad blockref size");
_Static_assert(sizeof(h2_inode_t) == H2_INODE_SIZE, "bad inode size");
_Static_assert(sizeof(h2_dirent_t) == H2_DIRENT_HDR, "bad dirent size");

typedef struct {
    block_dev_t *dev;
    uint64_t     first_lba;
    uint64_t     sectors;
    uint32_t     blocks_per_sector;
    uint32_t     total_blocks;
    h2_sb_t      sb;
    uint8_t     *imap;
    uint8_t     *bmap;
    uint32_t     imap_bytes;
    uint32_t     bmap_bytes;
    uint32_t     alloc_hint;
} h2_vol_t;

typedef struct {
    h2_vol_t  *vol;
    uint32_t   ino;
    h2_inode_t inode;
    uint64_t   offset;
} h2_ctx_t;

static h2_vol_t g_h2;
static int      g_h2_mounted;

/* ------------------------------------------------------------------ */
/* CRC32C (Castagnoli)                                                */
/* ------------------------------------------------------------------ */

static uint32_t g_h2_crc_table[256];
static int      g_h2_crc_ready;

static void h2_crc_init(void) {
    if (g_h2_crc_ready) return;
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++)
            c = (c & 1U) ? (0x82F63B78U ^ (c >> 1)) : (c >> 1);
        g_h2_crc_table[i] = c;
    }
    g_h2_crc_ready = 1;
}

static uint32_t h2_crc32c(const void *buf, size_t len) {
    h2_crc_init();
    const uint8_t *p = (const uint8_t *)buf;
    uint32_t c = 0xFFFFFFFFU;
    for (size_t i = 0; i < len; i++)
        c = g_h2_crc_table[(c ^ p[i]) & 0xFFU] ^ (c >> 8);
    return c ^ 0xFFFFFFFFU;
}

/* ------------------------------------------------------------------ */
/* Block I/O                                                          */
/* ------------------------------------------------------------------ */

static int h2_read_blk(h2_vol_t *v, uint64_t blk, void *buf) {
    if (blk >= v->total_blocks) return -1;
    uint64_t lba = v->first_lba + blk * v->blocks_per_sector;
    return v->dev->read(v->dev, lba, v->blocks_per_sector, buf);
}

static int h2_write_blk(h2_vol_t *v, uint64_t blk, const void *buf) {
    if (blk >= v->total_blocks) return -1;
    uint64_t lba = v->first_lba + blk * v->blocks_per_sector;
    return v->dev->write(v->dev, lba, v->blocks_per_sector, buf);
}

static int h2_bit_get(const uint8_t *map, uint32_t bit) {
    return (map[bit >> 3] >> (bit & 7)) & 1;
}

static void h2_bit_set(uint8_t *map, uint32_t bit) {
    map[bit >> 3] |= (uint8_t)(1U << (bit & 7));
}

static void h2_bit_clear(uint8_t *map, uint32_t bit) {
    map[bit >> 3] &= (uint8_t)~(1U << (bit & 7));
}

/* ------------------------------------------------------------------ */
/* Superblock                                                         */
/* ------------------------------------------------------------------ */

static int h2_sb_geometry_ok(const h2_sb_t *sb) {
    if (sb->magic != H2_MAGIC || sb->version != H2_VERSION) return 0;
    if (sb->block_size != H2_BLOCK_SIZE || sb->inode_size != H2_INODE_SIZE)
        return 0;
    if (sb->total_blocks < 64 || sb->inode_count < 2) return 0;
    if (sb->inode_count > 65536) return 0;
    if (sb->imap_blocks == 0 || sb->bmap_blocks == 0) return 0;
    if (sb->imap_start < 3) return 0;
    if (sb->bmap_start < sb->imap_start + sb->imap_blocks) return 0;
    if (sb->itbl_start < sb->bmap_start + sb->bmap_blocks) return 0;
    if (sb->data_start <= sb->itbl_start) return 0;
    if (sb->data_start >= sb->total_blocks) return 0;
    if (sb->root_ino == 0 || sb->root_ino >= sb->inode_count) return 0;
    return 1;
}

static int h2_sb_try(h2_vol_t *v, uint64_t blk, h2_sb_t *out) {
    static uint8_t buf[H2_BLOCK_SIZE];
    if (h2_read_blk(v, blk, buf) != 0) return -1;
    memcpy(out, buf, sizeof(*out));
    if (out->magic != H2_MAGIC) return -1;
    uint32_t stored = out->crc;
    out->crc = 0;
    uint32_t calc = h2_crc32c(out, offsetof(h2_sb_t, crc));
    out->crc = stored;
    if (stored != calc) return -1;
    if (!h2_sb_geometry_ok(out)) return -1;
    return 0;
}

static int h2_sb_load(h2_vol_t *v) {
    static h2_sb_t sb;
    if (h2_sb_try(v, 1, &sb) != 0 && h2_sb_try(v, 2, &sb) != 0)
        return -1;
    v->sb = sb;
    v->total_blocks = (uint32_t)sb.total_blocks;
    return 0;
}

static int h2_sb_store(h2_vol_t *v) {
    h2_sb_t sb = v->sb;
    sb.crc = 0;
    sb.crc = h2_crc32c(&sb, offsetof(h2_sb_t, crc));
    v->sb.crc = sb.crc;
    static uint8_t buf[H2_BLOCK_SIZE];
    memset(buf, 0, sizeof(buf));
    memcpy(buf, &sb, sizeof(sb));
    if (h2_write_blk(v, 1, buf) != 0) return -1;
    if (h2_write_blk(v, 2, buf) != 0) return -1;
    return 0;
}

static int h2_flush_maps(h2_vol_t *v) {
    for (uint32_t i = 0; i < v->sb.imap_blocks; i++)
        if (h2_write_blk(v, v->sb.imap_start + i,
                         v->imap + (size_t)i * H2_BLOCK_SIZE) != 0)
            return -1;
    for (uint32_t i = 0; i < v->sb.bmap_blocks; i++)
        if (h2_write_blk(v, v->sb.bmap_start + i,
                         v->bmap + (size_t)i * H2_BLOCK_SIZE) != 0)
            return -1;
    return 0;
}

static int h2_sync(h2_vol_t *v) {
    if (h2_flush_maps(v) != 0) return -1;
    return h2_sb_store(v);
}

/* ------------------------------------------------------------------ */
/* Inodes                                                             */
/* ------------------------------------------------------------------ */

static int h2_read_inode(h2_vol_t *v, uint32_t ino, h2_inode_t *out) {
    if (ino == 0 || ino >= v->sb.inode_count) return -1;
    static uint8_t ibuf[H2_BLOCK_SIZE];
    uint32_t blk = v->sb.itbl_start + ino / H2_INODES_PER_BLK;
    if (h2_read_blk(v, blk, ibuf) != 0) return -1;
    const h2_inode_t *ip = (const h2_inode_t *)
        (ibuf + (ino % H2_INODES_PER_BLK) * H2_INODE_SIZE);
    if (ip->magic != H2_INODE_MAGIC) return -1;
    uint32_t stored = ip->crc;
    h2_inode_t tmp = *ip;
    tmp.crc = 0;
    if (stored != h2_crc32c(&tmp, offsetof(h2_inode_t, crc))) return -1;
    *out = *ip;
    return 0;
}

static int h2_write_inode(h2_vol_t *v, uint32_t ino, const h2_inode_t *in) {
    if (ino == 0 || ino >= v->sb.inode_count) return -1;
    static uint8_t ibuf[H2_BLOCK_SIZE];
    uint32_t blk = v->sb.itbl_start + ino / H2_INODES_PER_BLK;
    if (h2_read_blk(v, blk, ibuf) != 0) return -1;
    h2_inode_t *ip = (h2_inode_t *)
        (ibuf + (ino % H2_INODES_PER_BLK) * H2_INODE_SIZE);
    *ip = *in;
    ip->magic = H2_INODE_MAGIC;
    ip->crc = 0;
    ip->crc = h2_crc32c(ip, offsetof(h2_inode_t, crc));
    return h2_write_blk(v, blk, ibuf);
}

static uint32_t h2_alloc_inode(h2_vol_t *v) {
    if (v->sb.free_inodes == 0) return 0;
    for (uint32_t i = 2; i < v->sb.inode_count; i++) {
        if (!h2_bit_get(v->imap, i)) {
            h2_bit_set(v->imap, i);
            v->sb.free_inodes--;
            return i;
        }
    }
    return 0;
}

static void h2_free_inode(h2_vol_t *v, uint32_t ino) {
    if (ino < 2 || ino >= v->sb.inode_count) return;
    if (h2_bit_get(v->imap, ino)) {
        h2_bit_clear(v->imap, ino);
        v->sb.free_inodes++;
    }
}

/* ------------------------------------------------------------------ */
/* Block allocation and block references                              */
/* ------------------------------------------------------------------ */

static uint32_t h2_alloc_block(h2_vol_t *v) {
    if (v->sb.free_blocks == 0) return 0;
    uint32_t hint = v->alloc_hint;
    if (hint < v->sb.data_start || hint >= v->total_blocks)
        hint = v->sb.data_start;
    for (uint32_t n = 0; n < v->total_blocks; n++) {
        uint32_t b = hint;
        hint++;
        if (hint >= v->total_blocks) hint = v->sb.data_start;
        if (b < v->sb.data_start) continue;
        if (!h2_bit_get(v->bmap, b)) {
            h2_bit_set(v->bmap, b);
            v->sb.free_blocks--;
            v->alloc_hint = hint;
            return b;
        }
    }
    return 0;
}

static void h2_free_block(h2_vol_t *v, uint32_t blk) {
    if (blk < v->sb.data_start || blk >= v->total_blocks) return;
    if (h2_bit_get(v->bmap, blk)) {
        h2_bit_clear(v->bmap, blk);
        v->sb.free_blocks++;
        if (blk < v->alloc_hint) v->alloc_hint = blk;
    }
}

static int h2_ref_get(h2_vol_t *v, const h2_inode_t *in, uint32_t idx,
                      h2_bref_t *out) {
    if (idx < H2_DIRECT_REFS) {
        *out = in->refs[idx];
        return 0;
    }
    idx -= H2_DIRECT_REFS;
    if (idx >= H2_INDIRECT_REFS || in->indirect.off == 0) return -1;
    static uint8_t ind[H2_BLOCK_SIZE];
    if (h2_read_blk(v, in->indirect.off, ind) != 0) return -1;
    if (h2_crc32c(ind, H2_BLOCK_SIZE) != in->indirect.crc) return -1;
    memcpy(out, ind + (size_t)idx * 16, 16);
    return 0;
}

static int h2_ref_set(h2_vol_t *v, h2_inode_t *in, uint32_t idx,
                      const h2_bref_t *ref) {
    if (idx < H2_DIRECT_REFS) {
        in->refs[idx] = *ref;
        return 0;
    }
    idx -= H2_DIRECT_REFS;
    if (idx >= H2_INDIRECT_REFS) return -1;

    static uint8_t ind[H2_BLOCK_SIZE];
    if (in->indirect.off == 0) {
        uint32_t blk = h2_alloc_block(v);
        if (blk == 0) return -1;
        memset(ind, 0, H2_BLOCK_SIZE);
        if (h2_write_blk(v, blk, ind) != 0) {
            h2_free_block(v, blk);
            return -1;
        }
        in->indirect.off  = blk;
        in->indirect.size = H2_BLOCK_SIZE;
        in->indirect.crc  = h2_crc32c(ind, H2_BLOCK_SIZE);
    }
    if (h2_read_blk(v, in->indirect.off, ind) != 0) return -1;
    memcpy(ind + (size_t)idx * 16, ref, 16);
    if (h2_write_blk(v, in->indirect.off, ind) != 0) return -1;
    in->indirect.crc = h2_crc32c(ind, H2_BLOCK_SIZE);
    return 0;
}

static void h2_free_inode_blocks(h2_vol_t *v, h2_inode_t *in) {
    for (uint32_t i = 0; i < H2_DIRECT_REFS; i++) {
        if (in->refs[i].off) {
            h2_free_block(v, (uint32_t)in->refs[i].off);
            memset(&in->refs[i], 0, sizeof(in->refs[i]));
        }
    }
    if (in->indirect.off) {
        static uint8_t ind[H2_BLOCK_SIZE];
        if (h2_read_blk(v, in->indirect.off, ind) == 0) {
            const h2_bref_t *refs = (const h2_bref_t *)ind;
            for (uint32_t i = 0; i < H2_INDIRECT_REFS; i++)
                if (refs[i].off) h2_free_block(v, (uint32_t)refs[i].off);
        }
        h2_free_block(v, (uint32_t)in->indirect.off);
        memset(&in->indirect, 0, sizeof(in->indirect));
    }
    in->size = 0;
}

/* ------------------------------------------------------------------ */
/* Directories                                                        */
/* ------------------------------------------------------------------ */

static uint32_t h2_name_hash(const char *name, uint32_t len) {
    uint32_t h = 2166136261U;
    for (uint32_t i = 0; i < len; i++) {
        h ^= (uint8_t)name[i];
        h *= 16777619U;
    }
    h ^= len;
    return h ? h : 1;
}

static uint32_t h2_dirent_len(uint32_t name_len) {
    return (H2_DIRENT_HDR + name_len + 7U) & ~7U;
}

static uint32_t h2_dir_lookup(h2_vol_t *v, const h2_inode_t *dir,
                              const char *name) {
    uint32_t nlen = (uint32_t)strlen(name);
    if (nlen == 0 || nlen > 255) return 0;
    uint32_t hash = h2_name_hash(name, nlen);
    uint32_t nblks = (uint32_t)((dir->size + H2_BLOCK_SIZE - 1) /
                                H2_BLOCK_SIZE);
    static uint8_t dbuf[H2_BLOCK_SIZE];
    for (uint32_t bi = 0; bi < nblks; bi++) {
        h2_bref_t ref;
        if (h2_ref_get(v, dir, bi, &ref) != 0 || ref.off == 0) continue;
        if (h2_read_blk(v, ref.off, dbuf) != 0) continue;
        uint32_t off = 0;
        while (off + H2_DIRENT_HDR <= H2_BLOCK_SIZE) {
            const h2_dirent_t *de = (const h2_dirent_t *)(dbuf + off);
            if (de->rec_len < H2_DIRENT_HDR ||
                off + de->rec_len > H2_BLOCK_SIZE)
                break;
            if (de->ino != 0 && de->name_len == nlen && de->hash == hash &&
                memcmp((const uint8_t *)de + H2_DIRENT_HDR, name, nlen) == 0)
                return de->ino;
            off += de->rec_len;
        }
    }
    return 0;
}

static int h2_dir_add(h2_vol_t *v, uint32_t dir_ino, h2_inode_t *dir,
                      const char *name, uint32_t ino, uint8_t type) {
    (void)dir_ino;
    uint32_t nlen = (uint32_t)strlen(name);
    if (nlen == 0 || nlen > 255) return -1;
    uint32_t need = h2_dirent_len(nlen);
    uint32_t hash = h2_name_hash(name, nlen);
    uint32_t nblks = (uint32_t)((dir->size + H2_BLOCK_SIZE - 1) /
                                H2_BLOCK_SIZE);
    static uint8_t dbuf[H2_BLOCK_SIZE];

    for (uint32_t bi = 0; bi < nblks; bi++) {
        h2_bref_t ref;
        if (h2_ref_get(v, dir, bi, &ref) != 0 || ref.off == 0) continue;
        if (h2_read_blk(v, ref.off, dbuf) != 0) continue;
        uint32_t off = 0;
        while (off + H2_DIRENT_HDR <= H2_BLOCK_SIZE) {
            h2_dirent_t *de = (h2_dirent_t *)(dbuf + off);
            uint16_t rl = de->rec_len;
            if (rl == 0) {
                if (H2_BLOCK_SIZE - off < need) break;
                de->hash = hash;
                de->ino = ino;
                de->rec_len = (uint16_t)(H2_BLOCK_SIZE - off);
                de->name_len = (uint8_t)nlen;
                de->type = type;
                memcpy((uint8_t *)de + H2_DIRENT_HDR, name, nlen);
                goto commit;
            }
            if (rl < H2_DIRENT_HDR || off + rl > H2_BLOCK_SIZE) break;
            if (de->ino == 0) {
                if (rl >= need) {
                    de->hash = hash;
                    de->ino = ino;
                    de->name_len = (uint8_t)nlen;
                    de->type = type;
                    memcpy((uint8_t *)de + H2_DIRENT_HDR, name, nlen);
                    goto commit;
                }
            } else {
                uint32_t actual = h2_dirent_len(de->name_len);
                if (actual <= rl && actual + need <= rl) {
                    de->rec_len = (uint16_t)actual;
                    h2_dirent_t *ne = (h2_dirent_t *)(dbuf + off + actual);
                    ne->hash = hash;
                    ne->ino = ino;
                    ne->rec_len = (uint16_t)(rl - actual);
                    ne->name_len = (uint8_t)nlen;
                    ne->type = type;
                    memcpy((uint8_t *)ne + H2_DIRENT_HDR, name, nlen);
                    goto commit;
                }
            }
            off += rl;
        }
        continue;
commit:
        {
            uint32_t sz = ref.size;
            if (h2_write_blk(v, ref.off, dbuf) != 0) return -1;
            ref.crc = h2_crc32c(dbuf, H2_BLOCK_SIZE);
            ref.size = sz ? sz : H2_BLOCK_SIZE;
            return h2_ref_set(v, dir, bi, &ref);
        }
    }

    /* No space in existing blocks — append a fresh directory block. */
    uint32_t blk = h2_alloc_block(v);
    if (blk == 0) return -1;
    memset(dbuf, 0, H2_BLOCK_SIZE);
    h2_dirent_t *de = (h2_dirent_t *)dbuf;
    de->hash = hash;
    de->ino = ino;
    de->rec_len = (uint16_t)H2_BLOCK_SIZE;
    de->name_len = (uint8_t)nlen;
    de->type = type;
    memcpy((uint8_t *)de + H2_DIRENT_HDR, name, nlen);
    if (h2_write_blk(v, blk, dbuf) != 0) {
        h2_free_block(v, blk);
        return -1;
    }
    h2_bref_t ref;
    ref.off  = blk;
    ref.size = H2_BLOCK_SIZE;
    ref.crc  = h2_crc32c(dbuf, H2_BLOCK_SIZE);
    if (h2_ref_set(v, dir, nblks, &ref) != 0) {
        h2_free_block(v, blk);
        return -1;
    }
    dir->size += H2_BLOCK_SIZE;
    return 0;
}

static int h2_dir_remove(h2_vol_t *v, h2_inode_t *dir, const char *name) {
    uint32_t nlen = (uint32_t)strlen(name);
    uint32_t hash = h2_name_hash(name, nlen);
    uint32_t nblks = (uint32_t)((dir->size + H2_BLOCK_SIZE - 1) /
                                H2_BLOCK_SIZE);
    static uint8_t dbuf[H2_BLOCK_SIZE];
    for (uint32_t bi = 0; bi < nblks; bi++) {
        h2_bref_t ref;
        if (h2_ref_get(v, dir, bi, &ref) != 0 || ref.off == 0) continue;
        if (h2_read_blk(v, ref.off, dbuf) != 0) continue;
        uint32_t off = 0;
        while (off + H2_DIRENT_HDR <= H2_BLOCK_SIZE) {
            h2_dirent_t *de = (h2_dirent_t *)(dbuf + off);
            if (de->rec_len < H2_DIRENT_HDR ||
                off + de->rec_len > H2_BLOCK_SIZE)
                break;
            if (de->ino != 0 && de->hash == hash && de->name_len == nlen &&
                memcmp((uint8_t *)de + H2_DIRENT_HDR, name, nlen) == 0) {
                de->ino = 0;
                de->hash = 0;
                if (h2_write_blk(v, ref.off, dbuf) != 0) return -1;
                ref.crc = h2_crc32c(dbuf, H2_BLOCK_SIZE);
                return h2_ref_set(v, dir, bi, &ref);
            }
            off += de->rec_len;
        }
    }
    return -1;
}

static const char *h2_base_name(const char *path) {
    const char *slash = path;
    const char *p = path;
    while (*p) { if (*p == '/') slash = p; p++; }
    return (*slash == '/') ? slash + 1 : path;
}

static uint32_t h2_path_lookup(h2_vol_t *v, const char *path,
                               uint32_t *parent_out) {
    if (parent_out) *parent_out = 0;
    if (!path || !path[0]) return 0;
    const char *p = path;
    while (*p == '/') p++;
    if (!*p) return H2_ROOT_INO;

    uint32_t cur = H2_ROOT_INO;
    uint32_t parent = 0;
    char comp[256];
    while (*p) {
        size_t len = 0;
        while (*p && *p != '/') {
            if (len + 1 >= sizeof(comp)) return 0;
            comp[len++] = *p++;
        }
        comp[len] = '\0';
        while (*p == '/') p++;

        h2_inode_t dir;
        if (h2_read_inode(v, cur, &dir) != 0) return 0;
        if (!(dir.mode & H2_IFDIR)) return 0;
        uint32_t child = h2_dir_lookup(v, &dir, comp);
        if (child == 0) {
            if (parent_out && *p == '\0') *parent_out = cur;
            return 0;
        }
        parent = cur;
        cur = child;
    }
    if (parent_out) *parent_out = parent;
    return cur;
}

/* ------------------------------------------------------------------ */
/* VFS operations                                                     */
/* ------------------------------------------------------------------ */

static vfs_bctx_t h2_vfs_open(vfs_backend_t *be, const char *path, int flags) {
    h2_vol_t *v = (h2_vol_t *)be->ctx;
    if (!v || !path) return NULL;

    uint32_t parent = 0;
    uint32_t ino = h2_path_lookup(v, path, &parent);
    if (ino == 0) {
        if (!(flags & VFS_O_CREAT) || parent == 0) return NULL;
        const char *fname = h2_base_name(path);
        if (!fname[0]) return NULL;

        ino = h2_alloc_inode(v);
        if (ino == 0) return NULL;
        h2_inode_t ni;
        memset(&ni, 0, sizeof(ni));
        ni.magic = H2_INODE_MAGIC;
        ni.mode  = H2_IFREG | 0644u;
        ni.nlink = 1;
        if (h2_write_inode(v, ino, &ni) != 0) {
            h2_free_inode(v, ino);
            return NULL;
        }
        h2_inode_t pdir;
        if (h2_read_inode(v, parent, &pdir) != 0) {
            h2_free_inode(v, ino);
            return NULL;
        }
        if (h2_dir_add(v, parent, &pdir, fname, ino, 1) != 0) {
            h2_free_inode(v, ino);
            return NULL;
        }
        h2_write_inode(v, parent, &pdir);
    }

    h2_inode_t inode;
    if (h2_read_inode(v, ino, &inode) != 0) return NULL;
    if ((inode.mode & H2_IFDIR) && !(flags & VFS_O_DIR)) return NULL;
    if (!(inode.mode & H2_IFDIR) && (flags & VFS_O_DIR)) return NULL;

    if ((flags & VFS_O_TRUNC) && (inode.mode & H2_IFREG)) {
        h2_free_inode_blocks(v, &inode);
        h2_write_inode(v, ino, &inode);
        h2_sync(v);
    }

    h2_ctx_t *ctx = (h2_ctx_t *)kmalloc(sizeof(*ctx));
    if (!ctx) return NULL;
    ctx->vol    = v;
    ctx->ino    = ino;
    ctx->inode  = inode;
    ctx->offset = 0;
    return (vfs_bctx_t)ctx;
}

static void h2_vfs_close(vfs_backend_t *be, vfs_bctx_t bctx) {
    (void)be;
    if (bctx) kfree(bctx);
}

static int h2_vfs_read(vfs_backend_t *be, vfs_bctx_t bctx,
                       void *buf, size_t n, size_t *got) {
    (void)be;
    h2_ctx_t *ctx = (h2_ctx_t *)bctx;
    if (!ctx || !buf) return VFS_EINVAL;
    if (ctx->inode.mode & H2_IFDIR) return VFS_EISDIR;
    if (ctx->offset >= ctx->inode.size) {
        if (got) *got = 0;
        return 0;
    }
    size_t avail = (size_t)(ctx->inode.size - ctx->offset);
    if (n > avail) n = avail;

    size_t done = 0;
    static uint8_t rbuf[H2_BLOCK_SIZE];
    while (done < n) {
        uint32_t blk_idx = (uint32_t)((ctx->offset + done) / H2_BLOCK_SIZE);
        uint32_t blk_off = (uint32_t)((ctx->offset + done) % H2_BLOCK_SIZE);
        h2_bref_t ref;
        if (h2_ref_get(ctx->vol, &ctx->inode, blk_idx, &ref) != 0 ||
            ref.off == 0)
            break;
        if (h2_read_blk(ctx->vol, ref.off, rbuf) != 0) break;
        if (h2_crc32c(rbuf, H2_BLOCK_SIZE) != ref.crc) break;
        size_t chunk = H2_BLOCK_SIZE - blk_off;
        if (chunk > n - done) chunk = n - done;
        if (blk_off + chunk > ref.size) chunk = ref.size - blk_off;
        if ((int64_t)chunk <= 0) break;
        memcpy((uint8_t *)buf + done, rbuf + blk_off, chunk);
        done += chunk;
    }
    ctx->offset += done;
    if (got) *got = done;
    return 0;
}

static int h2_vfs_write(vfs_backend_t *be, vfs_bctx_t bctx,
                        const void *buf, size_t n) {
    (void)be;
    h2_ctx_t *ctx = (h2_ctx_t *)bctx;
    if (!ctx || !buf || n == 0) return VFS_EINVAL;
    if (ctx->inode.mode & H2_IFDIR) return VFS_EISDIR;

    uint32_t old_cap = (uint32_t)(n / H2_BLOCK_SIZE) + 2;
    uint32_t *old_blocks = (uint32_t *)kmalloc(old_cap * sizeof(uint32_t));
    uint32_t nold = 0;

    size_t done = 0;
    static uint8_t wbuf[H2_BLOCK_SIZE];
    while (done < n) {
        uint64_t abs = ctx->offset + done;
        uint32_t blk_idx = (uint32_t)(abs / H2_BLOCK_SIZE);
        uint32_t blk_off = (uint32_t)(abs % H2_BLOCK_SIZE);
        if (blk_idx >= H2_MAX_FILE_BLOCKS) break;

        h2_bref_t old;
        int have = (h2_ref_get(ctx->vol, &ctx->inode, blk_idx, &old) == 0 &&
                    old.off != 0);
        memset(wbuf, 0, H2_BLOCK_SIZE);
        if (have) {
            if (h2_read_blk(ctx->vol, old.off, wbuf) != 0) break;
            if (h2_crc32c(wbuf, H2_BLOCK_SIZE) != old.crc) break;
        }

        size_t chunk = H2_BLOCK_SIZE - blk_off;
        if (chunk > n - done) chunk = n - done;
        memcpy(wbuf + blk_off, (const uint8_t *)buf + done, chunk);

        uint32_t blk = h2_alloc_block(ctx->vol);
        if (blk == 0) break;
        if (h2_write_blk(ctx->vol, blk, wbuf) != 0) {
            h2_free_block(ctx->vol, blk);
            break;
        }
        h2_bref_t nref;
        nref.off  = blk;
        nref.size = (uint32_t)(blk_off + chunk);
        if (have && old.size > nref.size) nref.size = old.size;
        nref.crc  = h2_crc32c(wbuf, H2_BLOCK_SIZE);
        if (h2_ref_set(ctx->vol, &ctx->inode, blk_idx, &nref) != 0) {
            h2_free_block(ctx->vol, blk);
            break;
        }
        if (have && old_blocks && nold < old_cap)
            old_blocks[nold++] = (uint32_t)old.off;
        done += chunk;
    }

    ctx->offset += done;
    if (ctx->offset > ctx->inode.size) ctx->inode.size = ctx->offset;
    h2_write_inode(ctx->vol, ctx->ino, &ctx->inode);
    h2_sync(ctx->vol);

    for (uint32_t i = 0; i < nold; i++)
        h2_free_block(ctx->vol, old_blocks[i]);
    if (nold) h2_sync(ctx->vol);
    if (old_blocks) kfree(old_blocks);
    return (done == n) ? 0 : VFS_ENOSPC;
}

static int64_t h2_vfs_seek(vfs_backend_t *be, vfs_bctx_t bctx,
                           int64_t off, int whence) {
    (void)be;
    h2_ctx_t *ctx = (h2_ctx_t *)bctx;
    if (!ctx) return VFS_EINVAL;
    int64_t base;
    switch (whence) {
    case VFS_SEEK_SET: base = 0; break;
    case VFS_SEEK_CUR: base = (int64_t)ctx->offset; break;
    case VFS_SEEK_END: base = (int64_t)ctx->inode.size; break;
    default: return VFS_EINVAL;
    }
    int64_t noff = base + off;
    if (noff < 0) return VFS_EINVAL;
    ctx->offset = (uint64_t)noff;
    return noff;
}

static int h2_vfs_readdir(vfs_backend_t *be, vfs_bctx_t bctx,
                          vfs_dirent_t *buf, uint32_t cap,
                          uint32_t *n_out) {
    (void)be;
    h2_ctx_t *ctx = (h2_ctx_t *)bctx;
    if (!ctx || !buf || !n_out) return VFS_EINVAL;
    if (!(ctx->inode.mode & H2_IFDIR)) return VFS_ENOTDIR;

    uint32_t count = 0;
    uint32_t nblks = (uint32_t)((ctx->inode.size + H2_BLOCK_SIZE - 1) /
                                H2_BLOCK_SIZE);
    static uint8_t dbuf[H2_BLOCK_SIZE];
    for (uint32_t bi = 0; bi < nblks && count < cap; bi++) {
        h2_bref_t ref;
        if (h2_ref_get(ctx->vol, &ctx->inode, bi, &ref) != 0 ||
            ref.off == 0)
            continue;
        if (h2_read_blk(ctx->vol, ref.off, dbuf) != 0) continue;
        uint32_t off = 0;
        while (off + H2_DIRENT_HDR <= H2_BLOCK_SIZE && count < cap) {
            const h2_dirent_t *de = (const h2_dirent_t *)(dbuf + off);
            if (de->rec_len < H2_DIRENT_HDR ||
                off + de->rec_len > H2_BLOCK_SIZE)
                break;
            if (de->ino != 0) {
                const char *nm = (const char *)de + H2_DIRENT_HDR;
                int is_dot = (de->name_len == 1 && nm[0] == '.');
                int is_dotdot = (de->name_len == 2 &&
                                 nm[0] == '.' && nm[1] == '.');
                if (!is_dot && !is_dotdot) {
                    h2_inode_t child;
                    uint8_t kind = VFS_NODE_FILE;
                    int64_t sz = 0;
                    if (h2_read_inode(ctx->vol, de->ino, &child) == 0) {
                        if (child.mode & H2_IFDIR) kind = VFS_NODE_DIR;
                        else sz = (int64_t)child.size;
                    }
                    memset(&buf[count], 0, sizeof(buf[count]));
                    uint32_t nl = de->name_len < VFS_DIRENT_NAME_LEN - 1
                                  ? de->name_len
                                  : VFS_DIRENT_NAME_LEN - 1;
                    memcpy(buf[count].name,
                           (const uint8_t *)de + H2_DIRENT_HDR, nl);
                    buf[count].kind = kind;
                    buf[count].size = sz;
                    count++;
                }
            }
            off += de->rec_len;
        }
    }
    *n_out = count;
    return 0;
}

static int h2_vfs_stat(vfs_backend_t *be, const char *path,
                       stat_info_t *out) {
    h2_vol_t *v = (h2_vol_t *)be->ctx;
    if (!v || !path || !out) return VFS_EINVAL;
    uint32_t ino = h2_path_lookup(v, path, NULL);
    if (ino == 0) return VFS_ENOENT;
    h2_inode_t inode;
    if (h2_read_inode(v, ino, &inode) != 0) return VFS_ERR;
    memset(out, 0, sizeof(*out));
    out->size = (int64_t)inode.size;
    out->kind = (inode.mode & H2_IFDIR) ? VFS_NODE_DIR : VFS_NODE_FILE;
    out->uid = (uint16_t)inode.uid;
    out->gid = (uint16_t)inode.gid;
    out->mode = (uint16_t)(inode.mode & 0777u);
    out->mtime_ns = inode.mtime;
    const char *base = h2_base_name(path);
    if (!base[0]) base = "/";
    strncpy(out->name, base, VFS_PATH_MAX - 1);
    return 0;
}

static int h2_vfs_mkdir(vfs_backend_t *be, const char *path) {
    h2_vol_t *v = (h2_vol_t *)be->ctx;
    if (!v || !path) return VFS_EINVAL;
    uint32_t parent = 0;
    uint32_t existing = h2_path_lookup(v, path, &parent);
    if (existing) return 0;
    if (parent == 0) return VFS_ENOENT;
    const char *dname = h2_base_name(path);
    if (!dname[0]) return VFS_EINVAL;

    uint32_t ino = h2_alloc_inode(v);
    if (ino == 0) return VFS_ENOSPC;
    h2_inode_t ni;
    memset(&ni, 0, sizeof(ni));
    ni.magic = H2_INODE_MAGIC;
    ni.mode  = H2_IFDIR | 0755u;
    ni.nlink = 2;
    if (h2_dir_add(v, ino, &ni, ".", ino, 2) != 0 ||
        h2_dir_add(v, ino, &ni, "..", parent, 2) != 0) {
        h2_free_inode_blocks(v, &ni);
        h2_free_inode(v, ino);
        return VFS_ENOSPC;
    }
    if (h2_write_inode(v, ino, &ni) != 0) {
        h2_free_inode_blocks(v, &ni);
        h2_free_inode(v, ino);
        return VFS_ERR;
    }
    h2_inode_t pdir;
    if (h2_read_inode(v, parent, &pdir) != 0) {
        h2_free_inode_blocks(v, &ni);
        h2_free_inode(v, ino);
        return VFS_ERR;
    }
    if (h2_dir_add(v, parent, &pdir, dname, ino, 2) != 0) {
        h2_free_inode_blocks(v, &ni);
        h2_free_inode(v, ino);
        return VFS_ENOSPC;
    }
    h2_write_inode(v, parent, &pdir);
    h2_sync(v);
    return 0;
}

static int h2_vfs_unlink(vfs_backend_t *be, const char *path) {
    h2_vol_t *v = (h2_vol_t *)be->ctx;
    if (!v || !path) return VFS_EINVAL;
    uint32_t parent = 0;
    uint32_t ino = h2_path_lookup(v, path, &parent);
    if (ino == 0) return VFS_ENOENT;
    if (parent == 0) return VFS_EPERM;
    h2_inode_t inode;
    if (h2_read_inode(v, ino, &inode) != 0) return VFS_ERR;
    if (inode.mode & H2_IFDIR) return VFS_EISDIR;
    const char *fname = h2_base_name(path);
    h2_inode_t pdir;
    if (h2_read_inode(v, parent, &pdir) != 0) return VFS_ERR;
    if (h2_dir_remove(v, &pdir, fname) != 0) return VFS_ENOENT;
    h2_write_inode(v, parent, &pdir);
    h2_free_inode_blocks(v, &inode);
    h2_free_inode(v, ino);
    h2_sync(v);
    return 0;
}

static const vfs_ops_t g_h2_ops = {
    .open    = h2_vfs_open,
    .close   = h2_vfs_close,
    .read    = h2_vfs_read,
    .write   = h2_vfs_write,
    .seek    = h2_vfs_seek,
    .readdir = h2_vfs_readdir,
    .stat    = h2_vfs_stat,
    .unlink  = h2_vfs_unlink,
    .mkdir   = h2_vfs_mkdir,
};

/* ------------------------------------------------------------------ */
/* Format                                                             */
/* ------------------------------------------------------------------ */

static int h2_zero_range(h2_vol_t *v, uint32_t start, uint32_t count) {
    static uint8_t zbuf[H2_BLOCK_SIZE];
    memset(zbuf, 0, sizeof(zbuf));
    for (uint32_t i = 0; i < count; i++)
        if (h2_write_blk(v, start + i, zbuf) != 0) return -1;
    return 0;
}

int hammer2_format(block_dev_t *dev, uint64_t first_lba,
                   uint64_t sector_count) {
    if (!dev || !dev->read || !dev->write || dev->sector_size == 0)
        return -1;
    if (H2_BLOCK_SIZE % dev->sector_size != 0) return -1;
    uint32_t bps = H2_BLOCK_SIZE / dev->sector_size;
    uint64_t total64 = sector_count / bps;
    if (total64 < 64 || total64 > 0x7FFFFFFFULL) return -1;
    uint32_t total = (uint32_t)total64;

    h2_vol_t v;
    memset(&v, 0, sizeof(v));
    v.dev = dev;
    v.first_lba = first_lba;
    v.sectors = sector_count;
    v.blocks_per_sector = bps;
    v.total_blocks = total;

    uint32_t inode_count = total / 8;
    if (inode_count < 64) inode_count = 64;
    if (inode_count > 16384) inode_count = 16384;
    inode_count = (inode_count + H2_INODES_PER_BLK - 1) &
                  ~(H2_INODES_PER_BLK - 1);
    if (inode_count >= total) return -1;

    uint32_t imap_bytes = (inode_count + 7) / 8;
    uint32_t bmap_bytes = (total + 7) / 8;
    uint32_t imap_blocks = (imap_bytes + H2_BLOCK_SIZE - 1) / H2_BLOCK_SIZE;
    uint32_t bmap_blocks = (bmap_bytes + H2_BLOCK_SIZE - 1) / H2_BLOCK_SIZE;
    uint32_t itbl_blocks = inode_count / H2_INODES_PER_BLK;
    uint32_t imap_start = 3;
    uint32_t bmap_start = imap_start + imap_blocks;
    uint32_t itbl_start = bmap_start + bmap_blocks;
    uint32_t data_start = itbl_start + itbl_blocks;
    if (data_start + 2 >= total) return -1;

    uint8_t *imap = (uint8_t *)kmalloc((size_t)imap_blocks * H2_BLOCK_SIZE);
    uint8_t *bmap = (uint8_t *)kmalloc((size_t)bmap_blocks * H2_BLOCK_SIZE);
    if (!imap || !bmap) {
        if (imap) kfree(imap);
        if (bmap) kfree(bmap);
        return -1;
    }
    memset(imap, 0, (size_t)imap_blocks * H2_BLOCK_SIZE);
    memset(bmap, 0, (size_t)bmap_blocks * H2_BLOCK_SIZE);
    for (uint32_t i = 0; i < data_start + 1; i++) h2_bit_set(bmap, i);
    h2_bit_set(imap, 0);
    h2_bit_set(imap, H2_ROOT_INO);

    v.imap = imap;
    v.bmap = bmap;
    v.imap_bytes = imap_bytes;
    v.bmap_bytes = bmap_bytes;
    v.alloc_hint = data_start + 1;
    v.sb.magic = H2_MAGIC;
    v.sb.version = H2_VERSION;
    v.sb.block_size = H2_BLOCK_SIZE;
    v.sb.inode_size = H2_INODE_SIZE;
    v.sb.total_blocks = total;
    v.sb.inode_count = inode_count;
    v.sb.free_inodes = inode_count - 2;
    v.sb.imap_start = imap_start;
    v.sb.imap_blocks = imap_blocks;
    v.sb.bmap_start = bmap_start;
    v.sb.bmap_blocks = bmap_blocks;
    v.sb.itbl_start = itbl_start;
    v.sb.data_start = data_start;
    v.sb.root_ino = H2_ROOT_INO;
    v.sb.fsid = 0x41534448414D3201ULL;
    memcpy(v.sb.label, "ASDROOT", 8);
    v.sb.free_blocks = total - (data_start + 1);

    int rc = -1;
    if (h2_zero_range(&v, 0, 3) != 0) goto out;
    if (h2_zero_range(&v, imap_start, imap_blocks + bmap_blocks) != 0)
        goto out;
    if (h2_zero_range(&v, itbl_start, itbl_blocks) != 0) goto out;
    if (h2_flush_maps(&v) != 0) goto out;

    /* Root directory data block. */
    static uint8_t dbuf[H2_BLOCK_SIZE];
    memset(dbuf, 0, sizeof(dbuf));
    h2_dirent_t *de = (h2_dirent_t *)dbuf;
    de->hash = h2_name_hash(".", 1);
    de->ino = H2_ROOT_INO;
    de->rec_len = (uint16_t)h2_dirent_len(1);
    de->name_len = 1;
    de->type = 2;
    memcpy((uint8_t *)de + H2_DIRENT_HDR, ".", 1);
    h2_dirent_t *de2 = (h2_dirent_t *)(dbuf + de->rec_len);
    de2->hash = h2_name_hash("..", 2);
    de2->ino = H2_ROOT_INO;
    de2->rec_len = (uint16_t)(H2_BLOCK_SIZE - de->rec_len);
    de2->name_len = 2;
    de2->type = 2;
    memcpy((uint8_t *)de2 + H2_DIRENT_HDR, "..", 2);
    if (h2_write_blk(&v, data_start, dbuf) != 0) goto out;

    /* Root inode. */
    h2_inode_t root;
    memset(&root, 0, sizeof(root));
    root.magic = H2_INODE_MAGIC;
    root.mode = H2_IFDIR | 0755u;
    root.nlink = 2;
    root.size = H2_BLOCK_SIZE;
    root.refs[0].off = data_start;
    root.refs[0].size = H2_BLOCK_SIZE;
    root.refs[0].crc = h2_crc32c(dbuf, H2_BLOCK_SIZE);
    root.crc = 0;
    root.crc = h2_crc32c(&root, offsetof(h2_inode_t, crc));

    static uint8_t ibuf[H2_BLOCK_SIZE];
    memset(ibuf, 0, sizeof(ibuf));
    memcpy(ibuf + H2_ROOT_INO * H2_INODE_SIZE, &root, sizeof(root));
    if (h2_write_blk(&v, itbl_start, ibuf) != 0) goto out;

    if (h2_sync(&v) != 0) goto out;
    rc = 0;
out:
    kfree(imap);
    kfree(bmap);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Mount                                                              */
/* ------------------------------------------------------------------ */

static int h2_vol_init(h2_vol_t *v, block_dev_t *dev, uint64_t first_lba,
                       uint64_t sector_count) {
    if (!dev || !dev->read || !dev->write || dev->sector_size == 0)
        return -1;
    if (H2_BLOCK_SIZE % dev->sector_size != 0) return -1;
    memset(v, 0, sizeof(*v));
    v->dev = dev;
    v->first_lba = first_lba;
    v->sectors = sector_count;
    v->blocks_per_sector = H2_BLOCK_SIZE / dev->sector_size;
    v->total_blocks = (uint32_t)(sector_count / v->blocks_per_sector);
    if (v->total_blocks < 64) return -1;
    if (h2_sb_load(v) != 0) return -1;
    if (v->sb.total_blocks > v->total_blocks) return -1;

    uint32_t imap_blocks = v->sb.imap_blocks;
    uint32_t bmap_blocks = v->sb.bmap_blocks;
    v->imap = (uint8_t *)kmalloc((size_t)imap_blocks * H2_BLOCK_SIZE);
    v->bmap = (uint8_t *)kmalloc((size_t)bmap_blocks * H2_BLOCK_SIZE);
    if (!v->imap || !v->bmap) goto fail;
    for (uint32_t i = 0; i < imap_blocks; i++)
        if (h2_read_blk(v, v->sb.imap_start + i,
                        v->imap + (size_t)i * H2_BLOCK_SIZE) != 0)
            goto fail;
    for (uint32_t i = 0; i < bmap_blocks; i++)
        if (h2_read_blk(v, v->sb.bmap_start + i,
                        v->bmap + (size_t)i * H2_BLOCK_SIZE) != 0)
            goto fail;
    v->imap_bytes = (v->sb.inode_count + 7) / 8;
    v->bmap_bytes = (uint32_t)((v->sb.total_blocks + 7) / 8);
    v->alloc_hint = v->sb.data_start;

    h2_inode_t root;
    if (h2_read_inode(v, v->sb.root_ino, &root) != 0) goto fail;
    if (!(root.mode & H2_IFDIR)) goto fail;
    return 0;
fail:
    if (v->imap) kfree(v->imap);
    if (v->bmap) kfree(v->bmap);
    memset(v, 0, sizeof(*v));
    return -1;
}

uint32_t hammer2_mount_dev(const char *mount_pt, block_dev_t *dev,
                           uint64_t first_lba, uint64_t sector_count) {
    if (!mount_pt || !dev || g_h2_mounted) return 0;
    if (h2_vol_init(&g_h2, dev, first_lba, sector_count) != 0) return 0;
    uint32_t id = vfs_mount(mount_pt, g_h2_ops, &g_h2);
    if (id == 0) {
        if (g_h2.imap) kfree(g_h2.imap);
        if (g_h2.bmap) kfree(g_h2.bmap);
        memset(&g_h2, 0, sizeof(g_h2));
        return 0;
    }
    g_h2_mounted = 1;
    return id;
}

#ifdef H2_TEST
/* Host-test helper: release the single mounted instance so the test can
 * remount the same image and verify on-disk persistence. */
void hammer2_test_unmount(void) {
    if (g_h2.imap) kfree(g_h2.imap);
    if (g_h2.bmap) kfree(g_h2.bmap);
    memset(&g_h2, 0, sizeof(g_h2));
    g_h2_mounted = 0;
}
#endif
