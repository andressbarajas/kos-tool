/* host/include/kostool/cdi.h */
#ifndef KOSTOOL_CDI_H
#define KOSTOOL_CDI_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/*
 * DiscJuggler (.cdi) image support.
 *
 * A CDI stores every track as raw sectors, back to back, followed by a
 * descriptor block that lists the sessions and tracks.  cdi_open() reads
 * that descriptor, so the image's real layout (sector size, pregap, start
 * LBA) is known rather than guessed.
 */

#define CDI_MAX_TRACKS   99
#define CDI_SECTOR_BYTES 2048u

typedef struct {
    uint32_t mode;        /* 0 = audio, 1 = mode 1, 2 = mode 2 */
    uint32_t lba;         /* disc LBA of the first sector after the pregap */
    uint32_t length;      /* sectors, pregap excluded */
    uint32_t sector_size; /* bytes per sector in the file: 2048, 2336 or 2352 */
    uint32_t user_off;    /* offset of the 2048 user bytes within a sector */
    int64_t  offset;      /* file offset of the sector at `lba` */
} cdi_track_t;

typedef struct {
    int         fd;
    uint32_t    track_count;
    cdi_track_t tracks[CDI_MAX_TRACKS];
    int         boot_track; /* index of the track holding IP.BIN, or -1 */
} cdi_image_t;

/* Returns 1 if path ends in ".cdi" (case-insensitive). */
int cdi_filename_matches(const char *path);

/* Open path and parse its track table.  Returns 0, or -1 with a diagnostic
 * on stderr. */
int cdi_open(const char *path, cdi_image_t *img);

void cdi_close(cdi_image_t *img);

/*
 * Read `count` 2048-byte user sectors starting at disc LBA `lba`.  Sectors
 * that fall outside every data track are zero-filled.  Returns 0, or -1 on
 * an I/O error.
 */
int cdi_read_sectors(const cdi_image_t *img, uint32_t lba, uint32_t count, uint8_t *buffer);

/*
 * Extract the boot executable named by IP.BIN (normally 1ST_READ.BIN) from
 * the boot track's ISO9660 root directory.  The bytes are returned exactly
 * as stored on the disc; see dc_looks_scrambled().  *out_data is malloc'd.
 * `name` receives the NUL-terminated file name.
 */
int cdi_extract_boot_file(const cdi_image_t *img, uint8_t **out_data, size_t *out_size, char name[17]);

#endif /* KOSTOOL_CDI_H */
