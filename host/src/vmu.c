/* host/src/vmu.c */
/*
 * Install games on a VMU, and back it up.
 *
 * The loader only passes Maple packets on to the VMU.  Everything about the
 * card's file system happens here, on a copy of the whole card.
 */
#include <ctype.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <kosload/file_compat.h>
#include <kosload/protocol.h>
#include <kostool/platform.h>
#include <kostool/transport.h>
#include <kostool/vmu.h>

#define BLOCK_SIZE      512
#define CARD_BLOCKS     256
#define CARD_SIZE       (CARD_BLOCKS * BLOCK_SIZE)
#define ROOT_BLOCK      255
#define MAX_GAME_BLOCKS 128

#define FAT_FREE 0xFFFC
#define FAT_END  0xFFFA

#define TYPE_SAVE 0x33
#define TYPE_GAME 0xCC

#define ENTRY_SIZE 32
#define NAME_SIZE  12

/* Maple commands and the answers to them */
#define MAPLE_DEVICE_INFO 1
#define MAPLE_BLOCK_READ  11
#define MAPLE_BLOCK_WRITE 12
#define MAPLE_BLOCK_SYNC  13
#define MAPLE_IS_INFO     5
#define MAPLE_IS_OK       7
#define MAPLE_IS_DATA     8

#define MAPLE_FUNC_STORAGE 2
#define WRITE_PHASES       4
#define PHASE_SIZE         (BLOCK_SIZE / WRITE_PHASES)

#define READ_TRIES       4
#define WRITE_TRIES      6
#define WRITE_PAUSE_USEC 10000 /* the VMU needs time after every packet of a write */

typedef struct {
    kostool_context_t *ctx;
    const char *slot;
    uint8_t port;
    uint8_t unit;
} vmu_t;

/* Where things are on the card, from its root block */
typedef struct {
    int fat;
    int directory; /* first directory block; the others lie below it */
    int directory_blocks;
    int user_blocks; /* blocks for saves and games */
} layout_t;

static int get16(const uint8_t *p) {
    return p[0] | (p[1] << 8);
}

static void put16(uint8_t *p, int value) {
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

/* ===== The VMU ===== */

/*
 * Send a Maple packet.  Returns the length of the answer's data and copies it
 * to `reply`, or returns -1 if the answer is not `expected`.
 */
static int maple(const vmu_t *vmu, uint8_t command, const uint8_t *data, size_t size, uint8_t expected,
                 uint8_t *reply, size_t reply_size) {
    kostool_context_t *ctx = vmu->ctx;
    uint8_t packet[4 + 8 + PHASE_SIZE];
    uint8_t answer[4 + 255 * 4];
    size_t answer_size = sizeof(answer);
    size_t length;

    packet[0] = vmu->port;
    packet[1] = vmu->unit;
    packet[2] = command;
    packet[3] = (uint8_t)(size / 4);
    if(size)
        memcpy(packet + 4, data, size);

    if(ctx->transport->maple_command(ctx, packet, 4 + size, answer, &answer_size) != 0 || answer_size < 4 ||
       answer[0] != expected)
        return -1;

    length = answer[3] * 4u;
    if(length > answer_size - 4 || length > reply_size)
        return -1;
    memcpy(reply, answer + 4, length);
    return (int)length;
}

/* The first 8 data bytes of every storage command */
static void storage_address(uint8_t *data, int block, int phase) {
    memset(data, 0, 8);
    data[3] = MAPLE_FUNC_STORAGE;
    data[5] = (uint8_t)phase;
    data[6] = (uint8_t)(block >> 8);
    data[7] = (uint8_t)block;
}

/* A VMU ignores every other command until it was asked who it is.  One that was
 * plugged in while the Dreamcast is on answers only after the controller was
 * asked, too. */
static int find_vmu(const vmu_t *vmu) {
    vmu_t controller = *vmu;
    uint8_t info[255 * 4];
    int size = -1;

    controller.unit = 0;
    for(int i = 0; i < READ_TRIES && size < 16; i++) {
        maple(&controller, MAPLE_DEVICE_INFO, NULL, 0, MAPLE_IS_INFO, info, sizeof(info));
        size = maple(vmu, MAPLE_DEVICE_INFO, NULL, 0, MAPLE_IS_INFO, info, sizeof(info));
    }
    if(size < 16) {
        fprintf(stderr, "No VMU answers in slot %s\n", vmu->slot);
        return -1;
    }

    /* One word of details per function, the highest function first.  For
     * storage: partitions - 1, (bytes per block / 32) - 1, packets per write
     * and read, flags. */
    const uint8_t *details = info + 4;
    for(int bit = 31; bit > 1; bit--) {
        if(info[3 - bit / 8] & (1 << (bit % 8)))
            details += 4;
    }
    if(!(info[3] & MAPLE_FUNC_STORAGE) || details > info + 12) {
        fprintf(stderr, "The device in slot %s is not a memory card\n", vmu->slot);
        return -1;
    }
    if(details[1] != BLOCK_SIZE / 32 - 1 || details[2] != ((WRITE_PHASES << 4) | 1) || (details[3] & 0x40)) {
        fprintf(stderr, "The memory card in slot %s is of an unknown kind\n", vmu->slot);
        return -1;
    }
    return 0;
}

static int read_block(const vmu_t *vmu, int block, uint8_t *data) {
    uint8_t address[8];
    uint8_t reply[8 + BLOCK_SIZE];

    storage_address(address, block, 0);
    for(int i = 0; i < READ_TRIES; i++) {
        if(maple(vmu, MAPLE_BLOCK_READ, address, 8, MAPLE_IS_DATA, reply, sizeof(reply)) == sizeof(reply) &&
           memcmp(reply, address, 8) == 0) {
            memcpy(data, reply + 8, BLOCK_SIZE);
            return 0;
        }
    }
    fprintf(stderr, "\nCannot read block %d of the VMU\n", block);
    return -1;
}

static int write_block(const vmu_t *vmu, int block, const uint8_t *data) {
    const platform_time_ops_t *time_ops = vmu->ctx->time_ops;
    uint8_t packet[8 + PHASE_SIZE];
    uint8_t check[BLOCK_SIZE];

    for(int i = 0; i < WRITE_TRIES; i++) {
        uint32_t pause = WRITE_PAUSE_USEC + (uint32_t)i * (WRITE_PAUSE_USEC / 2);
        int phase;

        for(phase = 0; phase <= WRITE_PHASES; phase++) {
            int rv;

            time_ops->sleep_usec(pause);
            storage_address(packet, block, phase);
            if(phase < WRITE_PHASES) {
                memcpy(packet + 8, data + phase * PHASE_SIZE, PHASE_SIZE);
                rv = maple(vmu, MAPLE_BLOCK_WRITE, packet, sizeof(packet), MAPLE_IS_OK, check, sizeof(check));
            } else {
                rv = maple(vmu, MAPLE_BLOCK_SYNC, packet, 8, MAPLE_IS_OK, check, sizeof(check));
            }
            if(rv < 0)
                break;
        }

        time_ops->sleep_usec(pause);
        if(phase > WRITE_PHASES) {
            if(read_block(vmu, block, check) != 0)
                return -1;
            if(memcmp(check, data, BLOCK_SIZE) == 0)
                return 0;
        }
    }
    fprintf(stderr, "\nCannot write block %d of the VMU\n", block);
    return -1;
}

static void progress(const vmu_t *vmu, const char *what, int done, int total) {
    if(vmu->ctx->quiet_mode || !isatty(2))
        return;
    fprintf(stderr, "\r%s block %d of %d%s", what, done, total, done == total ? "\n" : "");
    fflush(stderr);
}

static int read_card(const vmu_t *vmu, uint8_t *card) {
    for(int block = 0; block < CARD_BLOCKS; block++) {
        if(read_block(vmu, block, card + block * BLOCK_SIZE) != 0)
            return -1;
        progress(vmu, "Reading", block + 1, CARD_BLOCKS);
    }
    return 0;
}

/* ===== Files on the host ===== */

/* Reads at most `max` bytes.  Returns the size of the file, or -1. */
static long read_file(const char *path, uint8_t *data, size_t max) {
    FILE *f = fopen(path, "rb");
    size_t size;
    int more, failed;

    if(!f) {
        perror(path);
        return -1;
    }
    size = fread(data, 1, max, f);
    more = fgetc(f) != EOF;
    failed = ferror(f);
    fclose(f);
    if(failed) {
        fprintf(stderr, "Cannot read <%s>\n", path);
        return -1;
    }
    return (long)size + more;
}

/* Never overwrites a file: it may be an older backup. */
static int save_card(const char *path, const uint8_t *card) {
    int fd = open(path, O_BINARY | O_WRONLY | O_CREAT | O_EXCL, 0644);
    int ok;

    if(fd < 0) {
        perror(path);
        return -1;
    }
    ok = write(fd, card, CARD_SIZE) == CARD_SIZE;
    if(close(fd) != 0 || !ok) {
        fprintf(stderr, "Cannot write <%s>\n", path);
        return -1;
    }
    return 0;
}

static int load_game(const char *path, uint8_t *game) {
    long size = read_file(path, game, MAX_GAME_BLOCKS * BLOCK_SIZE);
    int title = 0;

    if(size < 0)
        return -1;
    if(size > MAX_GAME_BLOCKS * BLOCK_SIZE) {
        fprintf(stderr, "<%s> is too big for a VMU game (at most %d bytes)\n", path,
                MAX_GAME_BLOCKS * BLOCK_SIZE);
        return -1;
    }
    /* A game has its header in the second block, and it starts with a title. */
    if(size >= 0x280) {
        for(int i = 0x200; i < 0x230; i++) {
            if(game[i] != 0 && game[i] < ' ') {
                title = 0;
                break;
            }
            if(game[i] > ' ')
                title = 1;
        }
    }
    if(!title) {
        fprintf(stderr, "<%s> is not a VMU game\n", path);
        return -1;
    }
    return (int)((size + BLOCK_SIZE - 1) / BLOCK_SIZE);
}

/* The game's name on the card: the file's name without its ending */
static void game_name(const char *path, char name[NAME_SIZE]) {
    const char *base = path;
    const char *end;

    for(const char *p = path; *p; p++) {
        if(*p == '/' || *p == '\\')
            base = p + 1;
    }
    end = strrchr(base, '.');
    if(!end || end == base)
        end = base + strlen(base);

    memset(name, ' ', NAME_SIZE);
    for(int i = 0; i < NAME_SIZE && base + i < end; i++)
        name[i] = (char)(isalnum((unsigned char)base[i]) ? toupper((unsigned char)base[i]) : '_');
}

/* ===== The card's file system ===== */

static int get_layout(const uint8_t *card, layout_t *layout) {
    const uint8_t *root = card + ROOT_BLOCK * BLOCK_SIZE;
    int lowest;

    for(int i = 0; i < 16; i++) {
        if(root[i] != 0x55) {
            fprintf(stderr, "The VMU is not formatted\n");
            return -1;
        }
    }

    layout->fat = get16(root + 0x46);
    layout->directory = get16(root + 0x4A);
    layout->directory_blocks = get16(root + 0x4C);
    lowest = layout->directory - layout->directory_blocks + 1;
    if(layout->fat >= ROOT_BLOCK || get16(root + 0x48) != 1 || layout->directory >= layout->fat ||
       layout->directory_blocks == 0 || lowest < 0) {
        fprintf(stderr, "The VMU is formatted in an unknown way\n");
        return -1;
    }

    /* 200 on a stock card, up to 241 */
    layout->user_blocks = get16(root + 0x50);
    if(layout->user_blocks == 0)
        layout->user_blocks = 200;
    if(layout->user_blocks > lowest)
        layout->user_blocks = lowest;
    return 0;
}

/* The length of a name on the card, without the padding */
static int name_length(const void *name) {
    const char *p = name;
    int length = NAME_SIZE;

    while(length > 0 && (p[length - 1] == ' ' || p[length - 1] == '\0'))
        length--;
    return length;
}

static uint8_t *fat_entry(uint8_t *card, const layout_t *layout, int block) {
    return card + layout->fat * BLOCK_SIZE + block * 2;
}

/* Returns the directory entry with this number, or NULL after the last one. */
static uint8_t *directory_entry(uint8_t *card, const layout_t *layout, int number) {
    int per_block = BLOCK_SIZE / ENTRY_SIZE;

    if(number >= layout->directory_blocks * per_block)
        return NULL;
    return card + (layout->directory - number / per_block) * BLOCK_SIZE + (number % per_block) * ENTRY_SIZE;
}

/* Reads only the blocks that describe the files. */
static int list_files(const vmu_t *vmu, uint8_t *card) {
    layout_t layout;
    const uint8_t *entry;
    int free_blocks = 0;

    if(read_block(vmu, ROOT_BLOCK, card + ROOT_BLOCK * BLOCK_SIZE) != 0 || get_layout(card, &layout) != 0 ||
       read_block(vmu, layout.fat, card + layout.fat * BLOCK_SIZE) != 0)
        return -1;
    for(int i = 0; i < layout.directory_blocks; i++) {
        int block = layout.directory - i;

        if(read_block(vmu, block, card + block * BLOCK_SIZE) != 0)
            return -1;
    }

    for(int block = 0; block < layout.user_blocks; block++)
        free_blocks += get16(fat_entry(card, &layout, block)) == FAT_FREE;
    printf("VMU in slot %s: %d of %d blocks free\n", vmu->slot, free_blocks, layout.user_blocks);

    for(int i = 0; (entry = directory_entry(card, &layout, i)) != NULL; i++) {
        if(entry[0] == 0)
            continue;
        printf("  ");
        for(int j = 4; j < 4 + NAME_SIZE; j++)
            putchar(entry[j] == 0 ? ' ' : entry[j] < ' ' || entry[j] > '~' ? '?' : entry[j]);
        printf("  %s  %3d blocks  ", entry[0] == TYPE_GAME ? "game" : entry[0] == TYPE_SAVE ? "save" : "?   ",
               get16(entry + 0x18));

        /* Each half of a byte is one digit.  Some programs write other things. */
        int date_ok = 1;
        for(int j = 16; j < 22; j++)
            date_ok = date_ok && (entry[j] >> 4) <= 9 && (entry[j] & 15) <= 9;
        if(date_ok)
            printf("%02x%02x-%02x-%02x %02x:%02x\n", entry[16], entry[17], entry[18], entry[19], entry[20],
                   entry[21]);
        else
            printf("-\n");
    }
    return 0;
}

/* Put a game on the copy of the card, in place of the one there.  Saves stay
 * where they are. */
static int add_game(uint8_t *card, const layout_t *layout, const uint8_t *game, int blocks,
                    const char name[NAME_SIZE]) {
    uint8_t *entry, *old = NULL, *unused = NULL;
    time_t now = time(NULL);
    const struct tm *tm = localtime(&now);

    for(int i = 0; (entry = directory_entry(card, layout, i)) != NULL; i++) {
        if(entry[0] == 0) {
            if(!unused)
                unused = entry;
        } else if(entry[0] == TYPE_GAME) {
            if(old) {
                fprintf(stderr, "The VMU has more than one game\n");
                return -1;
            }
            old = entry;
        } else {
            char other[NAME_SIZE];

            for(int j = 0; j < NAME_SIZE; j++)
                other[j] = (char)(entry[4 + j] ? entry[4 + j] : ' ');
            if(memcmp(other, name, NAME_SIZE) == 0) {
                fprintf(stderr, "A save on the VMU is already called %.*s; rename the game's file\n",
                        name_length(name), name);
                return -1;
            }
        }
    }

    if(old) {
        int block = get16(old + 2);

        /* A freed block that comes again is not part of a file any more, so
         * this ends even if the chain is a loop. */
        while(block != FAT_END) {
            int next;

            if(block >= layout->user_blocks || (next = get16(fat_entry(card, layout, block))) == FAT_FREE) {
                fprintf(stderr, "The game on the VMU is damaged\n");
                return -1;
            }
            put16(fat_entry(card, layout, block), FAT_FREE);
            block = next;
        }
    }

    /* A game always starts at block 0 and cannot be in pieces. */
    for(int block = 0; block < blocks; block++) {
        if(block >= layout->user_blocks || get16(fat_entry(card, layout, block)) != FAT_FREE) {
            fprintf(stderr, "The game needs blocks 0 to %d, but a save uses block %d\n", blocks - 1, block);
            return -1;
        }
    }
    entry = old ? old : unused;
    if(!entry || !tm) {
        fprintf(stderr, "The VMU has no room for another file name\n");
        return -1;
    }

    if(old)
        printf("Replacing the game %.*s\n", name_length(old + 4), (const char *)old + 4);

    memcpy(card, game, (size_t)blocks * BLOCK_SIZE);
    for(int block = 0; block < blocks; block++)
        put16(fat_entry(card, layout, block), block < blocks - 1 ? block + 1 : FAT_END);

    int date[8] = { (tm->tm_year + 1900) / 100, tm->tm_year % 100, tm->tm_mon + 1, tm->tm_mday,
                    tm->tm_hour,                tm->tm_min,        tm->tm_sec,     (tm->tm_wday + 6) % 7 };
    memset(entry, 0, ENTRY_SIZE);
    entry[0] = TYPE_GAME;
    memcpy(entry + 4, name, NAME_SIZE);
    for(int i = 0; i < 8; i++)
        entry[16 + i] = (uint8_t)((date[i] / 10) << 4 | date[i] % 10);
    put16(entry + 0x18, blocks);
    put16(entry + 0x1A, 1); /* the header is in the second block */
    return 0;
}

/* Returns the n-th block to write: the files first, then what points to them. */
static int write_order(const layout_t *layout, int n) {
    int first_system = layout->directory - layout->directory_blocks + 1;
    int block = n;

    if(block >= first_system)
        block += layout->directory_blocks;
    if(block >= layout->fat)
        block++;
    if(block < ROOT_BLOCK)
        return block;
    n -= ROOT_BLOCK - 1 - layout->directory_blocks;
    return n == 0 ? layout->fat : n <= layout->directory_blocks ? layout->directory - n + 1 : ROOT_BLOCK;
}

/* Save the old card to a file, then write every block that changed. */
static int write_changes(const vmu_t *vmu, const uint8_t *old, const uint8_t *new, const layout_t *layout) {
    char backup[40];
    time_t now = time(NULL);
    const struct tm *tm = localtime(&now);
    int changed = 0, done = 0;

    for(int block = 0; block < CARD_BLOCKS; block++)
        changed += memcmp(old + block * BLOCK_SIZE, new + block * BLOCK_SIZE, BLOCK_SIZE) != 0;
    if(!changed) {
        printf("The VMU already has this content\n");
        return 0;
    }

    if(!tm || !strftime(backup, sizeof(backup), "vmu-backup-%Y%m%d-%H%M%S.bin", tm) ||
       save_card(backup, old) != 0)
        return -1;
    printf("Saved the old content to <%s>\n", backup);

    for(int n = 0; n < CARD_BLOCKS; n++) {
        int block = write_order(layout, n);

        if(memcmp(old + block * BLOCK_SIZE, new + block * BLOCK_SIZE, BLOCK_SIZE) == 0)
            continue;
        if(write_block(vmu, block, new + block * BLOCK_SIZE) != 0) {
            fprintf(stderr, "The VMU is only partly written. Put the old content back with --vmu-restore %s\n",
                    backup);
            return -1;
        }
        progress(vmu, "Writing", ++done, changed);
    }
    printf("Wrote and checked %d blocks\n", changed);
    return 0;
}

/* ===== Commands ===== */

int vmu_command(kostool_context_t *ctx, const char *action, const char *path, const char *slot) {
    static uint8_t old[CARD_SIZE], new[CARD_SIZE], game[MAX_GAME_BLOCKS * BLOCK_SIZE];
    int install = strcmp(action, "install") == 0;
    int restore = strcmp(action, "restore") == 0;
    int backup = strcmp(action, "backup") == 0;
    int blocks = 0;
    layout_t layout;
    vmu_t vmu = { .ctx = ctx, .slot = slot };

    if(toupper((unsigned char)slot[0]) < 'A' || toupper((unsigned char)slot[0]) > 'D' ||
       (slot[1] != '1' && slot[1] != '2') || slot[2] != '\0') {
        fprintf(stderr, "The VMU slot must be A1 to D2, not %s\n", slot);
        return -1;
    }
    vmu.port = (uint8_t)(toupper((unsigned char)slot[0]) - 'A');
    vmu.unit = (uint8_t)(slot[1] - '0');

    if(ctx->console_type != CONSOLE_DC || !transport_can_maple(ctx->transport)) {
        fprintf(stderr, "VMUs need a Dreamcast\n");
        return -1;
    }
    if(!(ctx->remote_capabilities & KOSLOAD_CAP_MAPLE)) {
        fprintf(stderr, "The loader on the Dreamcast is too old for VMUs; update it first\n");
        return -1;
    }

    /* Check the files before touching the card. */
    if(install && (blocks = load_game(path, game)) < 0)
        return -1;
    if(restore) {
        long size = read_file(path, new, CARD_SIZE);

        if(size < 0)
            return -1;
        if(size != CARD_SIZE) {
            fprintf(stderr, "<%s> is not a VMU backup (%d bytes)\n", path, CARD_SIZE);
            return -1;
        }
        if(get_layout(new, &layout) != 0)
            return -1;
    }

    if(find_vmu(&vmu) != 0)
        return -1;
    if(!install && !restore && !backup)
        return list_files(&vmu, old);
    if(read_card(&vmu, old) != 0)
        return -1;

    if(backup) {
        if(read_card(&vmu, new) != 0)
            return -1;
        if(memcmp(old, new, CARD_SIZE) != 0) {
            fprintf(stderr, "Two reads of the VMU differ; nothing was saved\n");
            return -1;
        }
        if(save_card(path, old) != 0)
            return -1;
        printf("Saved the VMU in slot %s to <%s>\n", slot, path);
        return 0;
    }

    if(install) {
        char name[NAME_SIZE];

        if(get_layout(old, &layout) != 0)
            return -1;
        game_name(path, name);
        memcpy(new, old, CARD_SIZE);
        if(add_game(new, &layout, game, blocks, name) != 0)
            return -1;
        printf("Installing %.*s, %d blocks\n", name_length(name), name, blocks);
    }
    return write_changes(&vmu, old, new, &layout);
}
