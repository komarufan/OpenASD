/*
 * ASD HAMMER2 — copy-on-write, checksummed filesystem
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * A HAMMER2-style filesystem for the ASD root partition.  Design goals
 * follow DragonFly HAMMER2 (16 KiB block granularity, block references,
 * CRC32C checksums, copy-on-write data updates), but the
 * on-disk layout is ASD-specific and is NOT wire-compatible with the
 * DragonFly BSD HAMMER2 implementation.  The boot partition stays FAT32.
 */

#ifndef ASD_HAMMER2_H
#define ASD_HAMMER2_H

#include "vfs.h"
#include "../block/block.h"
#include <stdint.h>

/* Format a partition range as a fresh HAMMER2 volume. Returns 0 on success. */
int hammer2_format(block_dev_t *dev, uint64_t first_lba, uint64_t sector_count);

/* Mount a HAMMER2 volume at mount_pt. Returns VFS backend id, 0 on failure. */
uint32_t hammer2_mount_dev(const char *mount_pt, block_dev_t *dev,
                           uint64_t first_lba, uint64_t sector_count);

#endif /* ASD_HAMMER2_H */
