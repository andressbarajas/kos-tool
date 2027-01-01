/* host/include/kostool/cdfs.h */
#ifndef KOSTOOL_CDFS_H
#define KOSTOOL_CDFS_H

#include <stddef.h>
#include <stdint.h>
#include "context.h"

/*
 * Open ctx->iso_filename for CDFS redirection: a flat ISO9660 image, or a
 * CDI when the name ends in .cdi.  Does nothing if it is already open.
 * Returns 0, or -1 with a diagnostic on stderr.
 */
int cdfs_open(kostool_context_t *ctx);

void cdfs_close(kostool_context_t *ctx);

/*
 * Fill buffer with `count` 2048-byte sectors starting at frame address
 * `fad` (LBA + 150), as the console requests them.  Sectors the image does
 * not hold read as zero.
 */
void cdfs_read_sectors(kostool_context_t *ctx, uint32_t fad, uint32_t count, uint8_t *buffer);

/*
 * No real disc is big enough to have this frame address, so the loader uses it
 * to ask for the disc's track list (TOC) instead of a sector.  cdfs_read_info()
 * answers that: it returns 1 and fills buffer (zero padded to `bytes`) when fad
 * is this address, 0 otherwise.
 */
#define CDFS_FAD_TOC 0xffffffffu /* 408-byte GD-ROM TOC */

int cdfs_read_info(kostool_context_t *ctx, uint32_t fad, uint8_t *buffer, size_t bytes);

#endif /* KOSTOOL_CDFS_H */
