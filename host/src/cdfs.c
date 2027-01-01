/* host/src/cdfs.c */
/*
 * CDFS redirection for kostool.
 *
 * Serves the console's GD-ROM sector reads from a disc image on the host:
 * either a flat ISO9660 file or a DiscJuggler CDI.
 */

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>

#include <kosload/file_compat.h>
#include <kostool/cdfs.h>
#include <kostool/cdi.h>

/* Frame address of LBA 0: the two-second lead-in every disc starts with. */
#define FAD_LBA0 150u

int cdfs_open(kostool_context_t *ctx) {
    if(ctx->cdfs_fd >= 0)
        return 0;
    if(!ctx->iso_filename)
        return -1;

    if(cdi_filename_matches(ctx->iso_filename)) {
        cdi_image_t *img = malloc(sizeof(*img));
        if(!img || cdi_open(ctx->iso_filename, img) != 0) {
            free(img);
            return -1;
        }
        if(img->boot_track < 0) {
            fprintf(stderr, "%s: no Dreamcast data track (IP.BIN) found\n", ctx->iso_filename);
            cdi_close(img);
            free(img);
            return -1;
        }
        ctx->cdfs_cdi = img;
        ctx->cdfs_fd = img->fd;
        printf("Opened CDI image %s for CDFS redirection (data track at LBA %u)\n", ctx->iso_filename,
               img->tracks[img->boot_track].lba);
        return 0;
    }

    int fd = open(ctx->iso_filename, O_RDONLY | O_BINARY);
    if(fd < 0) {
        perror(ctx->iso_filename);
        return -1;
    }

    ctx->cdfs_fd = fd;
    printf("Opened ISO image %s for CDFS redirection\n", ctx->iso_filename);
    return 0;
}

void cdfs_close(kostool_context_t *ctx) {
    if(ctx->cdfs_cdi) {
        cdi_close(ctx->cdfs_cdi);
        free(ctx->cdfs_cdi);
        ctx->cdfs_cdi = NULL;
    } else if(ctx->cdfs_fd >= 0) {
        close(ctx->cdfs_fd);
    }
    ctx->cdfs_fd = -1;
}

void cdfs_read_sectors(kostool_context_t *ctx, uint32_t fad, uint32_t count, uint8_t *buffer) {
    size_t bytes = (size_t)count * 2048;

    memset(buffer, 0, bytes);
    if(ctx->cdfs_fd < 0 || fad < FAD_LBA0)
        return;

    uint32_t lba = fad - FAD_LBA0;

    if(ctx->cdfs_cdi) {
        const cdi_image_t *img = ctx->cdfs_cdi;
        uint32_t           base = img->tracks[img->boot_track].lba;

        /* A loader that never asks for the image's TOC reports a
         * single-track disc starting at LBA 0, so a program that locates
         * the volume descriptor from the TOC asks for it relative to
         * that.  The image's own directory records hold real disc LBAs,
         * all at or above the data track; anything lower is a
         * TOC-relative request. */
        if(lba < base && !ctx->cdfs_toc_served)
            lba += base;

        if(cdi_read_sectors(img, lba, count, buffer) != 0)
            memset(buffer, 0, bytes);
        return;
    }

    if(lseek(ctx->cdfs_fd, (off_t)lba * 2048, SEEK_SET) == (off_t)-1)
        return;

    /* A read past the end of the image leaves the zero fill in place. */
    size_t total = 0;
    while(total < bytes) {
        ssize_t got = read(ctx->cdfs_fd, buffer + total, bytes - total);
        if(got <= 0)
            break;
        total += (size_t)got;
    }
}

/* One TOC word: control and ADR in the top byte, then a 24-bit value. */
static void put_toc(uint8_t *toc, unsigned index, uint32_t ctrl, uint32_t value) {
    uint32_t word = (ctrl << 28) | (1u << 24) | (value & 0xffffffu);

    toc[index * 4 + 0] = (uint8_t)word;
    toc[index * 4 + 1] = (uint8_t)(word >> 8);
    toc[index * 4 + 2] = (uint8_t)(word >> 16);
    toc[index * 4 + 3] = (uint8_t)(word >> 24);
}

#define TOC_TRACKS  99
#define TOC_FIRST   99
#define TOC_LAST    100
#define TOC_LEADOUT 101
#define TOC_BYTES   (102 * 4)

int cdfs_read_info(kostool_context_t *ctx, uint32_t fad, uint8_t *buffer, size_t bytes) {
    /* A flat ISO is one data track at LBA 0. */
    cdi_track_t        iso_track = { .mode = 1 };
    const cdi_image_t *img = ctx->cdfs_cdi;
    const cdi_track_t *tracks = img ? img->tracks : &iso_track;
    uint32_t           count = img ? img->track_count : 1;
    uint8_t            info[TOC_BYTES];

    if(fad != CDFS_FAD_TOC)
        return 0;

    if(!img && ctx->cdfs_fd >= 0) {
        off_t end = lseek(ctx->cdfs_fd, 0, SEEK_END);
        if(end > 0)
            iso_track.length = (uint32_t)(end / 2048);
    }

    const cdi_track_t *last = &tracks[count - 1];
    uint32_t           leadout = last->lba + last->length + 150;

    memset(info, 0xff, sizeof(info));
    for(uint32_t i = 0; i < count && i < TOC_TRACKS; i++)
        put_toc(info, i, tracks[i].mode ? 4 : 0, tracks[i].lba + 150);
    put_toc(info, TOC_FIRST, tracks[0].mode ? 4 : 0, 1u << 16);
    put_toc(info, TOC_LAST, last->mode ? 4 : 0, count << 16);
    put_toc(info, TOC_LEADOUT, last->mode ? 4 : 0, leadout);
    ctx->cdfs_toc_served = 1;

    memset(buffer, 0, bytes);
    memcpy(buffer, info, sizeof(info) < bytes ? sizeof(info) : bytes);
    return 1;
}
