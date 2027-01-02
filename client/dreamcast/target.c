/* client/dreamcast/target.c */
/*
 * Dreamcast target_ops implementation.
 *
 * Connects the target interface to DC-specific hardware functions:
 * video (from video.S/video.c), cache (from disable.S), CDFS
 * (from cdfs_redir.S), exception handler (from exception.S),
 * and execution (from go.S).
 */

#include <stdint.h>
#include <string.h>
#include <kosload/target.h>
#include <kosload/protocol.h>
#include "hardware.h"

#include "video.h"

#ifndef DC_LOADER_BASE
#define DC_LOADER_BASE 0x8c004000 /* fallback; normally -D'd from mk/memory.mk */
#endif

/* From disable.S */
extern void disable_cache(void);

/* From go.S */
extern void go(unsigned int addr);

/* From cdfs_redir.S */
extern void cdfs_redir_save(void);
extern void cdfs_redir_enable(void);
extern void cdfs_redir_disable(void);

/* From scif.c */
extern void scif_init(int bps);

/* From maple.c */
extern void maple_init(void);
extern void *maple_docmd(int port, int unit, int cmd, int datalen, void *data);

/* From cdfs.c */
extern void cdfs_init(void);

/* Holly system-mode register: bits [7:4] = hardware type (retail vs NAOMI),
 * bits [3:0] = region.  Mirrors KOS hardware_sys_mode(). */
int dc_hardware_type(void) {
    uint32_t sysmode = *(volatile uint32_t *)DC_SYSMODE_REG;

    return (int)((sysmode >> 4) & 0x0f);
}

/* Console enabled flag — affects serial transport behavior */
static volatile bool console_enabled = false;

/* Forward declaration (defined in screensaver support section below) */
static void dc_tmu2_start(void);

static int dc_init(void) {
    scif_init(57600);

    maple_init();

    dc_tmu2_start();

    /* Save CDFS BIOS vectors and disable redirection */
    cdfs_init();
    return 0;
}

static void dc_draw_string(int x, int y, const char *str, uint32_t color) {
    dc_video_draw_string(x, y, str, (int)(color & 0xffff));
}

static void dc_clear_screen(uint32_t color) {
    dc_video_clear((int)(color & 0xffff));
}

static void dc_setup_video(uint32_t mode, uint32_t bg_color) {
    dc_video_setup(mode, bg_color);
}

static void dc_execute(uint32_t address) {
    disable_cache();
    go(address);
}

static void dc_disable_cache_op(void) {
    disable_cache();
}

static void dc_reboot(void) {
    /* Jump back to kosload entry point */
    disable_cache();
    void (*entry)(void) = (void (*)(void))DC_LOADER_BASE;
    entry();
}

static void dc_cdfs_redir_save_op(void) {
    cdfs_redir_save();
}

static void dc_cdfs_redir_enable_op(void) {
    cdfs_redir_enable();
}

static void dc_cdfs_redir_disable_op(void) {
    cdfs_redir_disable();
}

static void dc_set_console_enabled(bool enabled) {
    console_enabled = enabled;
    /* Write magic value at firmware base+4 for loaded program to detect.
     * Use P1 (cached) address — with write-through cache (CCR=0x090b),
     * the write reaches physical memory immediately. Matches legacy. */
    if(enabled)
        *(volatile unsigned int *)(DC_LOADER_BASE + 4) = 0xdeadbeef;
    else
        *(volatile unsigned int *)(DC_LOADER_BASE + 4) = 0xfeedface;
}

/* AICA RTC registers (P2 uncached addresses) */
#define AICA_RTC_SECS_H (*(volatile uint32_t *)0xa0710000)
#define AICA_RTC_SECS_L (*(volatile uint32_t *)0xa0710004)
#define AICA_RTC_CTRL   (*(volatile uint32_t *)0xa0710008)
/* Seconds from 1950-01-01 to 1970-01-01 (AICA epoch to Unix epoch) */
#define UNIX_TO_AICA_OFFSET       631152000
#define FLASHROM_BLOCK_SIZE       64
#define FLASHROM_BITMAP_MAX_BYTES 64
#define FLASHROM_OFFSET_CRC       62

/* ===== BIOS flashrom syscalls (vector at 0x8c0000b8) =====
 *
 * The BIOS flashrom handler dispatches on r7 (4th arg in SH4 ABI):
 *   0 = INFO, 1 = READ, 2 = WRITE, 3 = DELETE
 */
typedef int (*bios_flashrom_fn_t)(int, void *, int, int);

static bios_flashrom_fn_t flashrom_fn(void) {
    return (bios_flashrom_fn_t)(*(uint32_t *)0x8c0000b8);
}

static int fr_info(int part, int *start, int *size) {
    int info[2];
    int ret = flashrom_fn()(part, info, 0, 0);
    if(ret < 0)
        return -1;
    *start = info[0];
    *size = info[1];
    return 0;
}

static int fr_read(int pos, void *dest, int n) {
    return flashrom_fn()(pos, dest, n, 1);
}

static int fr_write(int pos, void *src, int n) {
    return flashrom_fn()(pos, src, n, 2);
}

/* CRC-16-CCITT over first 62 bytes of a 64-byte flashrom block */
static uint16_t flashrom_crc(const uint8_t *buf) {
    int n = 0xffff;
    for(int i = 0; i < FLASHROM_OFFSET_CRC; i++) {
        n ^= buf[i] << 8;
        for(int c = 0; c < 8; c++) {
            if(n & 0x8000)
                n = (n << 1) ^ 4129;
            else
                n = (n << 1);
        }
    }
    return (uint16_t)((~n) & 0xffff);
}

/*
 * Update flashrom syscfg date to match the RTC. (Discovered by ATeam)
 *
 * Without this, the BIOS detects a mismatch between the RTC and the
 * "last set time" in flashrom on next boot and prompts the user to
 * re-enter the date/time.
 *
 * Partition 2 uses block allocation: 64-byte blocks with a bitmap at the
 * end of the partition tracking which slots are used (bit=1 unused, 0 used).
 * We find the current syscfg block (block_id=5), update its date field,
 * recalculate the CRC, and write it to a free slot.
 */
#define FLASHROM_PART_SYSCFG     2
#define FLASHROM_BLOCK_ID_SYSCFG 5

static void update_flashrom_syscfg(uint32_t aica_time) {
    int start, size;
    if(fr_info(FLASHROM_PART_SYSCFG, &start, &size) < 0)
        return;

    if(size < FLASHROM_BLOCK_SIZE * 2)
        return;

    int num_blocks = size / FLASHROM_BLOCK_SIZE;

    /* Bitmap size: one bit per block, rounded up to 64-byte boundary.
     * For 16KB partition: 256 blocks → 32 bytes → rounds to 64 bytes. */
    int bmcnt = num_blocks;
    bmcnt = (bmcnt + (64 * 8) - 1) & ~(64 * 8 - 1);
    bmcnt = bmcnt / 8;

    /* Read bitmap from end of partition */
    uint8_t bitmap[FLASHROM_BITMAP_MAX_BYTES];
    if(bmcnt > FLASHROM_BITMAP_MAX_BYTES)
        return; /* Sanity check */

    if(fr_read(start + size - bmcnt, bitmap, bmcnt) < 0)
        return;

    /* Find the newest valid syscfg block by scanning from high to low.
     * Block 0 is the partition magic block, so skip it. */
    uint8_t block[FLASHROM_BLOCK_SIZE];
    int found = 0;
    for(int i = num_blocks - 1; i > 0; i--) {
        if(bitmap[i / 8] & (0x80 >> (i % 8)))
            continue; /* Bit set = unused, skip */

        if(fr_read(start + (i + 1) * FLASHROM_BLOCK_SIZE, block, FLASHROM_BLOCK_SIZE) < 0)
            continue;

        if(((uint16_t)block[0] | ((uint16_t)block[1] << 8)) != FLASHROM_BLOCK_ID_SYSCFG)
            continue;

        if(flashrom_crc(block) != ((uint16_t)block[62] | ((uint16_t)block[63] << 8)))
            continue;

        found = 1;
        break;
    }

    if(!found)
        return; /* No existing syscfg — don't create one from scratch */

    /* Update date field at offset 2 (little-endian, 4 bytes) */
    block[2] = aica_time & 0xff;
    block[3] = (aica_time >> 8) & 0xff;
    block[4] = (aica_time >> 16) & 0xff;
    block[5] = (aica_time >> 24) & 0xff;

    /* Recalculate CRC at offset 62 */
    uint16_t crc = flashrom_crc(block);
    block[FLASHROM_OFFSET_CRC] = crc & 0xff;
    block[FLASHROM_OFFSET_CRC + 1] = (crc >> 8) & 0xff;

    /* Find first unused real slot (bit set = unused), skip bit 0. */
    int free_slot = -1;
    for(int i = 1; i < num_blocks; i++) {
        if(bitmap[i / 8] & (0x80 >> (i % 8))) {
            free_slot = i;
            break;
        }
    }

    if(free_slot < 0)
        return; /* Partition full — BIOS will compact on next boot */

    /* Write bitmap first (mark slot as used: clear the bit).
     * If the block write fails after this, we lose one slot but no corruption.
     */
    uint8_t bm_byte = bitmap[free_slot / 8] & ~(0x80 >> (free_slot % 8));
    if(fr_write(start + size - bmcnt + (free_slot / 8), &bm_byte, 1) < 0)
        return;

    /* Write the updated syscfg block to the reserved slot */
    if(fr_write(start + (free_slot + 1) * FLASHROM_BLOCK_SIZE, block, FLASHROM_BLOCK_SIZE) < 0)
        return;
}

static uint32_t dc_get_rtc(void) {
    uint32_t h1, h2, l;

    /* Read high, low, high again to detect rollover of the low 16 bits */
    do {
        h1 = AICA_RTC_SECS_H & 0xffff;
        l = AICA_RTC_SECS_L & 0xffff;
        h2 = AICA_RTC_SECS_H & 0xffff;
    } while(h1 != h2);

    return ((h1 << 16) | l) - UNIX_TO_AICA_OFFSET;
}

static void dc_set_rtc(uint32_t unix_timestamp) {
    uint32_t aica_time = unix_timestamp + UNIX_TO_AICA_OFFSET;
    int i;

    /* Write low first, then high; writing high locks RTC writes. */
    AICA_RTC_CTRL = 1;
    for(i = 0; i < 3; i++) {
        AICA_RTC_SECS_L = aica_time & 0xffff;
        AICA_RTC_SECS_H = (aica_time >> 16) & 0xffff;

        if((((AICA_RTC_SECS_H & 0xffff) << 16) | (AICA_RTC_SECS_L & 0xffff)) == aica_time)
            break;
    }
    AICA_RTC_CTRL = 0;

    if(i == 3)
        return;

    /* Update flashrom syscfg date to prevent BIOS date/time prompt on next boot
     */
    update_flashrom_syscfg(aica_time);
}

/* ===== Screensaver support: timer, fill_rect, input polling ===== */

/* SH4 Timer Unit channel 2 */
#define TMU_TSTR  (*(volatile unsigned char *)0xffd80004)
#define TMU_TCOR2 (*(volatile unsigned int *)0xffd80020)
#define TMU_TCNT2 (*(volatile unsigned int *)0xffd80024)
#define TMU_TCR2  (*(volatile unsigned short *)0xffd80028)

#define DC_TMU_TICKS_PER_SEC 48828 /* Pclk/1024 = 50MHz/1024 */

static uint64_t dc_ticks_pclk4;  /* Pclk/4 units */
static uint32_t dc_ticks_last_cnt;
static bool dc_ticks_primed;

static void dc_tmu2_start(void) {
    dc_ticks_primed = false; /* the count starts over: not a step to add */
    TMU_TSTR &= ~4; /* Stop TMU2 */
    TMU_TCOR2 = 0xFFFFFFFF;
    TMU_TCNT2 = 0xFFFFFFFF;
    TMU_TCR2 = 4;  /* Pclk/1024, no interrupt */
    TMU_TSTR |= 4; /* Start TMU2 */
}

/* Monotonic ticks at Pclk/1024, accumulated from TMU2 deltas.  The loader
 * sets TMU2 up as a free-running Pclk/1024 counter, but a running KOS
 * program reprograms it (other prescaler, 1 s reload) and a syscall then
 * reads the program's counter.  Fold each step modulo the current reload
 * and scale by the current prescaler, so the count stays monotonic and in
 * the same unit whoever configured the timer.  Valid while polled at least
 * once per reload period (1 s under KOS; the wait loops poll continuously);
 * time between polls longer than that is simply not counted. */
static uint64_t dc_get_ticks(void) {
    static const uint8_t shift[8] = { 0, 2, 4, 6, 8, 8, 8, 8 }; /* Pclk/4 << n */
    uint32_t cnt = TMU_TCNT2;
    uint32_t cor = TMU_TCOR2;
    unsigned int tpsc = TMU_TCR2 & 7;

    if(!dc_ticks_primed) {
        dc_ticks_last_cnt = cnt;
        dc_ticks_primed = true;
    }
    else {
        /* Down-counter: elapsed = last - now, plus one period on reload. */
        uint64_t elapsed = (cnt <= dc_ticks_last_cnt)
            ? (uint64_t)(dc_ticks_last_cnt - cnt)
            : (uint64_t)dc_ticks_last_cnt + ((uint64_t)cor + 1u - cnt);
        dc_ticks_pclk4 += elapsed << shift[tpsc];
        dc_ticks_last_cnt = cnt;
    }
    return dc_ticks_pclk4 >> 8;  /* Pclk/1024 */
}

static void dc_restart_timer(void) {
    dc_tmu2_start();
}

static void dc_fill_rect(int x, int y, int w, int h, uint32_t color) {
    unsigned short c16 = (unsigned short)(color & 0xffff);
    int row, col;
    for(row = 0; row < h; row++) {
        volatile unsigned short *vram = (volatile unsigned short *)(0xa5000000 + (y + row) * 640 * 2 + x * 2);
        for(col = 0; col < w; col++)
            vram[col] = c16;
    }
}

static void dc_draw_bitmap(int x, int y, int w, int h, const uint32_t *bits, uint32_t color) {
    unsigned short c16 = (unsigned short)(color & 0xffff);
    int row, col;
    int words_per_row = (w + 31) / 32;

    for(row = 0; row < h; row++) {
        volatile unsigned short *vram = (volatile unsigned short *)(0xa5000000 + (y + row) * 640 * 2 + x * 2);
        const uint32_t *row_bits = bits + row * words_per_row;
        for(col = 0; col < w; col++) {
            int word = col / 32;
            int bit = 31 - (col % 32);
            if((row_bits[word] >> bit) & 1)
                vram[col] = c16;
        }
    }
}

/*
 * Report the retail 16 MB, unconditionally.
 *
 * To add 32 MB-mod support, raise MAX_RAM_BYTES in client/dreamcast/
 * Makefile to 33554432 first (costs ~1.4 KB of BSS), then uncomment the
 * mirror test here.
 */
static uint32_t dc_detect_ram_size(void) {
    // volatile unsigned char *addr_16m = (volatile unsigned char *)0xACFFFFFF;
    // volatile unsigned char *addr_32m = (volatile unsigned char *)0xADFFFFFF;

    // *addr_16m = 0xBA;
    // *addr_32m = 0xAB;

    // if(*addr_16m != *addr_32m)
    //     return 32 * 1024 * 1024;

    return 16 * 1024 * 1024;
}

/*
 * C exception handler called from exception.S.
 * Packs an EXPT frame (4-byte header + 4-byte expt_code + 264-byte
 * register save_area) and sends it to the host via write syscall.
 * All formatting is done host-side.
 */
extern int  write(int fd, const void *buf, unsigned int count);
extern void progexit(int status);

void exception_handler_c(uint32_t expt_code, uint32_t spc, uint32_t *save_area) {
    (void)spc;

    /* 4-byte "EXPT" header + 4-byte expt_code + 264-byte registers = 272 bytes
     */
    uint8_t buf[272];
    buf[0] = 'E';
    buf[1] = 'X';
    buf[2] = 'P';
    buf[3] = 'T';
    memcpy(buf + 4, &expt_code, 4);
    memcpy(buf + 8, save_area, 264);

    write(1, buf, 272);

    /* KOS installs its own exception vectors and calls progexit itself,
     * so this only fires for bare-metal programs (e.g. exception-test). */
    progexit(0);
}

/*
 * Exception handler initialization.
 *
 * The full exception handler (exception.bin) is copied to 0x8c00f400 by
 * the 1st_read loader at boot time, matching legacy dcload behavior.
 * Nothing to do here at runtime.
 */
void exception_init(void) {
}

const target_ops_t dreamcast_target_ops = {
    .name = "Dreamcast",
    .default_load = DC_DEFAULT_LOAD_ADDR,
    .init = dc_init,
    .draw_string = dc_draw_string,
    .clear_screen = dc_clear_screen,
    .setup_video = dc_setup_video,
    .execute = dc_execute,
    .disable_cache = dc_disable_cache_op,
    .reboot = dc_reboot,
    .cdfs_redir_save = dc_cdfs_redir_save_op,
    .cdfs_redir_enable = dc_cdfs_redir_enable_op,
    .cdfs_redir_disable = dc_cdfs_redir_disable_op,
    .set_console_enabled = dc_set_console_enabled,
    .set_rtc = dc_set_rtc,
    .get_rtc = dc_get_rtc,
    .get_ticks = dc_get_ticks,
    .ticks_per_second = DC_TMU_TICKS_PER_SEC,
    .fill_rect = dc_fill_rect,
    .draw_bitmap = dc_draw_bitmap,
    .restart_timer = dc_restart_timer,
    .detect_ram_size = dc_detect_ram_size,
    .maple_docmd = maple_docmd,
};

const target_ops_t *target_get_ops(void) {
    return &dreamcast_target_ops;
}
