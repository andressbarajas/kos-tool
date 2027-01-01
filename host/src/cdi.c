/* host/src/cdi.c - DiscJuggler (.cdi) image reader */
#include <ctype.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <kosload/file_compat.h>
#include <kostool/cdi.h>

#define CDI_V2  0x80000004u
#define CDI_V3  0x80000005u
#define CDI_V35 0x80000006u

/* The descriptor block is a few hundred bytes per track. */
#define CDI_MAX_DESCRIPTOR (1024 * 1024)

#define IP_BIN_MAGIC     "SEGA SEGAKATANA "
#define IP_BIN_MAGIC_LEN 16
#define IP_BIN_BOOT_NAME 0x60

/* A root directory or boot file larger than this is a corrupt image. */
#define ISO_MAX_DIR_BYTES  (4u * 1024u * 1024u)
#define ISO_MAX_BOOT_BYTES (16u * 1024u * 1024u)

/* off_t is 32 bits on MinGW, and a CDI can pass 2 GiB. */
static int64_t seek64(int fd, int64_t pos, int whence) {
#ifdef _WIN32
    return _lseeki64(fd, pos, whence);
#else
    return (int64_t)lseek(fd, (off_t)pos, whence);
#endif
}

/* Read exactly n bytes at pos; bytes past the end of the file read as zero. */
static int read_at(int fd, int64_t pos, uint8_t *buf, size_t n) {
    if(pos < 0 || seek64(fd, pos, SEEK_SET) < 0)
        return -1;

    size_t total = 0;
    while(total < n) {
        ssize_t got = read(fd, buf + total, n - total);
        if(got < 0)
            return -1;
        if(got == 0)
            break;
        total += (size_t)got;
    }
    memset(buf + total, 0, n - total);
    return 0;
}

static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

int cdi_filename_matches(const char *path) {
    size_t len = path ? strlen(path) : 0;
    if(len < 4)
        return 0;

    const char *ext = path + len - 4;
    return ext[0] == '.' && tolower((unsigned char)ext[1]) == 'c' && tolower((unsigned char)ext[2]) == 'd' &&
           tolower((unsigned char)ext[3]) == 'i';
}

/* Bounds-checked cursor over the descriptor block. */
typedef struct {
    const uint8_t *data;
    size_t         size;
    size_t         pos;
    int            overrun;
} cursor_t;

static void cur_skip(cursor_t *c, size_t n) {
    if(n > c->size - c->pos) {
        c->overrun = 1;
        c->pos = c->size;
    } else {
        c->pos += n;
    }
}

static uint32_t cur_get(cursor_t *c, size_t n) {
    uint8_t raw[4] = { 0 };
    if(n > c->size - c->pos) {
        c->overrun = 1;
        c->pos = c->size;
        return 0;
    }
    memcpy(raw, c->data + c->pos, n);
    c->pos += n;
    return le32(raw);
}

static int parse_track(cursor_t *c, uint32_t version, int64_t *file_pos, cdi_track_t *track) {
    if(cur_get(c, 4) != 0)
        cur_skip(c, 8);
    cur_skip(c, 20 + 4);              /* two track-start marks, 4 unknown bytes */
    cur_skip(c, cur_get(c, 1));       /* source file name */
    cur_skip(c, 11 + 4 + 4);
    if(cur_get(c, 4) == 0x80000000u)
        cur_skip(c, 8);               /* DiscJuggler 4 */
    cur_skip(c, 2);
    uint32_t pregap = cur_get(c, 4);
    uint32_t length = cur_get(c, 4);
    cur_skip(c, 6);
    uint32_t mode = cur_get(c, 4);
    cur_skip(c, 12);
    uint32_t lba = cur_get(c, 4);
    uint32_t total = cur_get(c, 4);   /* pregap + length, as stored in the file */
    cur_skip(c, 16);
    uint32_t size_id = cur_get(c, 4);
    cur_skip(c, 29);
    if(version != CDI_V2) {
        cur_skip(c, 5);
        if(cur_get(c, 4) == 0xffffffffu)
            cur_skip(c, 78);          /* DiscJuggler 3.00.780 and later */
    }
    if(c->overrun)
        return -1;

    static const uint32_t sector_sizes[] = { 2048, 2336, 2352 };
    if(size_id > 2 || mode > 2 || pregap > total || length > total - pregap)
        return -1;

    track->mode = mode;
    track->lba = lba;
    track->length = length;
    track->sector_size = sector_sizes[size_id];
    track->offset = *file_pos + (int64_t)pregap * track->sector_size;

    /* Where the 2048 user bytes sit: a 2336-byte sector is a mode 2
     * sector without its 16-byte sync+header, leaving the 8-byte XA
     * subheader in front. */
    if(track->sector_size == 2048)
        track->user_off = 0;
    else if(track->sector_size == 2336)
        track->user_off = 8;
    else
        track->user_off = (mode == 2) ? 24 : 16;

    *file_pos += (int64_t)total * track->sector_size;
    return 0;
}

static int track_is_data(const cdi_track_t *t) {
    return t->mode != 0;
}

/* The boot track is the data track whose first sector is IP.BIN; on a
 * multi-session disc that is the one in the last session. */
static int find_boot_track(const cdi_image_t *img) {
    for(int i = (int)img->track_count - 1; i >= 0; i--) {
        const cdi_track_t *t = &img->tracks[i];
        uint8_t            sector[CDI_SECTOR_BYTES];

        if(!track_is_data(t) || t->length < 17)
            continue;
        if(cdi_read_sectors(img, t->lba, 1, sector) != 0)
            continue;
        if(memcmp(sector, IP_BIN_MAGIC, IP_BIN_MAGIC_LEN) == 0)
            return i;
    }
    return -1;
}

int cdi_open(const char *path, cdi_image_t *img) {
    uint8_t  trailer[8];
    uint8_t *desc = NULL;

    memset(img, 0, sizeof(*img));
    img->boot_track = -1;

    img->fd = open(path, O_RDONLY | O_BINARY);
    if(img->fd < 0) {
        perror(path);
        return -1;
    }

    int64_t file_size = seek64(img->fd, 0, SEEK_END);
    if(file_size < 8 || read_at(img->fd, file_size - 8, trailer, 8) != 0)
        goto bad_image;

    uint32_t version = le32(trailer);
    uint32_t header = le32(trailer + 4);
    if(version != CDI_V2 && version != CDI_V3 && version != CDI_V35)
        goto bad_image;

    /* v3.5 stores the descriptor's distance from the end of the file;
     * earlier versions store its absolute offset. */
    int64_t desc_pos = (version == CDI_V35) ? file_size - (int64_t)header : (int64_t)header;
    if(header == 0 || desc_pos < 0 || desc_pos > file_size - 8)
        goto bad_image;

    size_t desc_size = (size_t)(file_size - desc_pos);
    if(desc_size > CDI_MAX_DESCRIPTOR)
        desc_size = CDI_MAX_DESCRIPTOR;
    desc = malloc(desc_size);
    if(!desc || read_at(img->fd, desc_pos, desc, desc_size) != 0)
        goto bad_image;

    cursor_t c = { .data = desc, .size = desc_size };
    int64_t  file_pos = 0;

    uint32_t sessions = cur_get(&c, 2);
    for(uint32_t s = 0; s < sessions; s++) {
        uint32_t tracks = cur_get(&c, 2);
        for(uint32_t t = 0; t < tracks; t++) {
            if(img->track_count >= CDI_MAX_TRACKS)
                goto bad_image;
            if(parse_track(&c, version, &file_pos, &img->tracks[img->track_count]) != 0)
                goto bad_image;
            img->track_count++;
        }
        cur_skip(&c, 4 + 8);
        if(version != CDI_V2)
            cur_skip(&c, 1);
    }

    /* The track data ends exactly where the descriptor begins. */
    if(c.overrun || img->track_count == 0 || file_pos > desc_pos)
        goto bad_image;

    free(desc);
    img->boot_track = find_boot_track(img);
    return 0;

bad_image:
    fprintf(stderr, "%s: not a valid CDI image\n", path);
    free(desc);
    close(img->fd);
    img->fd = -1;
    return -1;
}

void cdi_close(cdi_image_t *img) {
    if(img && img->fd >= 0) {
        close(img->fd);
        img->fd = -1;
    }
}

static const cdi_track_t *data_track_at(const cdi_image_t *img, uint32_t lba) {
    for(uint32_t i = 0; i < img->track_count; i++) {
        const cdi_track_t *t = &img->tracks[i];
        if(track_is_data(t) && lba >= t->lba && lba - t->lba < t->length)
            return t;
    }
    return NULL;
}

int cdi_read_sectors(const cdi_image_t *img, uint32_t lba, uint32_t count, uint8_t *buffer) {
    for(uint32_t i = 0; i < count; i++, buffer += CDI_SECTOR_BYTES) {
        const cdi_track_t *t = data_track_at(img, lba + i);
        if(!t) {
            memset(buffer, 0, CDI_SECTOR_BYTES);
            continue;
        }

        int64_t pos = t->offset + (int64_t)(lba + i - t->lba) * t->sector_size + t->user_off;
        if(read_at(img->fd, pos, buffer, CDI_SECTOR_BYTES) != 0)
            return -1;
    }
    return 0;
}

/* ISO9660 names are upper case with a ";1" version suffix; IP.BIN pads the
 * boot file name with spaces. */
static int iso_name_matches(const uint8_t *id, size_t id_len, const char *name) {
    size_t name_len = strlen(name);

    if(id_len < name_len)
        return 0;
    for(size_t i = 0; i < name_len; i++) {
        if(toupper(id[i]) != toupper((unsigned char)name[i]))
            return 0;
    }
    return id_len == name_len || id[name_len] == ';' || (id[name_len] == '.' && id_len == name_len + 1);
}

int cdi_extract_boot_file(const cdi_image_t *img, uint8_t **out_data, size_t *out_size, char name[17]) {
    uint8_t  sector[CDI_SECTOR_BYTES];
    uint8_t *dir = NULL;
    uint8_t *file = NULL;

    *out_data = NULL;
    *out_size = 0;

    if(img->boot_track < 0) {
        fprintf(stderr, "cdi: no Dreamcast boot track (IP.BIN) in this image\n");
        return -1;
    }
    const cdi_track_t *track = &img->tracks[img->boot_track];

    /* IP.BIN names the boot file, space padded to 16 characters. */
    if(cdi_read_sectors(img, track->lba, 1, sector) != 0)
        return -1;
    memcpy(name, sector + IP_BIN_BOOT_NAME, 16);
    name[16] = '\0';
    for(int i = 15; i >= 0 && (name[i] == ' ' || name[i] == '\0'); i--)
        name[i] = '\0';
    if(!name[0])
        strcpy(name, "1ST_READ.BIN");

    /* Primary volume descriptor, then its root directory. */
    if(cdi_read_sectors(img, track->lba + 16, 1, sector) != 0)
        return -1;
    if(sector[0] != 1 || memcmp(sector + 1, "CD001", 5) != 0) {
        fprintf(stderr, "cdi: no ISO9660 volume descriptor at LBA %u\n", track->lba + 16);
        return -1;
    }

    uint32_t dir_lba = le32(sector + 156 + 2);
    uint32_t dir_size = le32(sector + 156 + 10);
    if(dir_size == 0 || dir_size > ISO_MAX_DIR_BYTES) {
        fprintf(stderr, "cdi: implausible root directory size %u\n", dir_size);
        return -1;
    }

    uint32_t dir_sectors = (dir_size + CDI_SECTOR_BYTES - 1) / CDI_SECTOR_BYTES;
    dir = malloc((size_t)dir_sectors * CDI_SECTOR_BYTES);
    if(!dir || cdi_read_sectors(img, dir_lba, dir_sectors, dir) != 0)
        goto fail;

    uint32_t file_lba = 0;
    uint32_t file_size = 0;
    int      found = 0;

    for(uint32_t pos = 0; pos + 34 <= dir_size;) {
        uint32_t len = dir[pos];
        if(len == 0) {
            /* Records never span sectors; the rest of this one is padding. */
            pos = (pos / CDI_SECTOR_BYTES + 1) * CDI_SECTOR_BYTES;
            continue;
        }
        if(len < 34 || pos + len > dir_size || 33u + dir[pos + 32] > len)
            break;

        if(!(dir[pos + 25] & 0x02) && iso_name_matches(dir + pos + 33, dir[pos + 32], name)) {
            file_lba = le32(dir + pos + 2);
            file_size = le32(dir + pos + 10);
            found = 1;
            break;
        }
        pos += len;
    }

    if(!found) {
        fprintf(stderr, "cdi: boot file %s not found in the root directory\n", name);
        goto fail;
    }
    if(file_size == 0 || file_size > ISO_MAX_BOOT_BYTES) {
        fprintf(stderr, "cdi: implausible size %u for %s\n", file_size, name);
        goto fail;
    }

    uint32_t file_sectors = (file_size + CDI_SECTOR_BYTES - 1) / CDI_SECTOR_BYTES;
    file = malloc((size_t)file_sectors * CDI_SECTOR_BYTES);
    if(!file || cdi_read_sectors(img, file_lba, file_sectors, file) != 0)
        goto fail;

    free(dir);
    *out_data = file;
    *out_size = file_size;
    return 0;

fail:
    free(dir);
    free(file);
    return -1;
}
