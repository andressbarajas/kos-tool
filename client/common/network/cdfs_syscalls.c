/* client/common/network/cdfs_syscalls.c */
/*
 * CDFS syscall implementations for network transport.
 * Based on dcload-ip: dcload-ip/target-src/dcload/cdfs_syscalls.c
 *
 * Intercepts GD-ROM BIOS calls and redirects sector reads over
 * the network to the host tool via CMD_CDFSREAD.
 */

#include <string.h>
#include <kosload/protocol.h>
#include <kosload/net_adapter.h>
#include <kosload/net_stack.h>
#include "packet.h"
#include <kosload/commands.h>
#include <kosload/memfuncs.h>
#include "maple.h"

/* From network_syscalls.c */
extern void build_send_packet(int command_len);
extern void kos_syscall_wait_for_retval(void);
extern unsigned int kos_syscall_seq;
extern unsigned int syscall_retval;

/* The loader asks the host for a sector by its frame address (FAD), which is its
 * position on the disc.  No real disc is big enough to have this address, so it
 * is used as a special request: instead of a sector, the host sends back the
 * disc's track list (TOC). */
#define CDFS_FAD_TOC 0xffffffffu /* 408-byte TOC */

static int gdStatus = 0;

struct TOC {
    unsigned int entry[99];
    unsigned int first, last;
    unsigned int dunno;
};

/* gdGdcReqCmd must return a GD request id that is >= 1 on success, 0
   for failure, matching the real GD-ROM BIOS. */
static unsigned int gd_next_request_id = 2;

static int gd_next_req_id(void) {
    if(gd_next_request_id == 0 || gd_next_request_id == 0xffffffff)
        gd_next_request_id = 1;

    return (int)gd_next_request_id++;
}

/* The read in progress: where its data goes, and what is still missing */
static unsigned char *cdfs_dest = 0;
static unsigned int cdfs_left;
static unsigned int cdfs_chunks;

/* Programs mostly read one sector after the other, so the host sends the next
 * one along.  It waits in the Maple buffer, which is free while a program
 * runs; dmabuffer_chunks tells whether it is there. */
static unsigned int cdfs_ahead_fad;
#define CDFS_AHEAD_COMPLETE 3 /* both chunks of the sector */

static void cdfs_store(unsigned char *dest, void *src, unsigned int bytes) {
    fast_aligned_memcpy(dest, to_cached(src), bytes);
    cache_block_purge(dest, (bytes + 31) / 32 + 2);
}

/* A piece of the answer to a disc read.  The number of the request keeps a
 * late packet of an earlier read out of memory the program uses again. */
void cmd_cdfsdata(command_t *command) {
    unsigned int chunk = ntohl(command->size) >> 16;
    unsigned int bytes = ntohl(command->size) & 0xffff;

    if(!cdfs_dest || ntohl(command->address) != kos_syscall_seq)
        return;

    if(chunk >= NET_CDFS_AHEAD_CHUNK) {
        chunk -= NET_CDFS_AHEAD_CHUNK;
        fast_aligned_memcpy((unsigned char *)dmabuffer + chunk * NET_CDFS_CHUNK_BYTES,
                            to_cached(command->data), bytes);
        dmabuffer_chunks |= 1 << chunk;
    } else if(!(cdfs_chunks & (1 << chunk))) {
        cdfs_store(cdfs_dest + chunk * NET_CDFS_CHUNK_BYTES, command->data, bytes);
        cdfs_chunks |= 1 << chunk;
        cdfs_left -= bytes;
    }
}

/* Have the host write `bytes` bytes for frame address `fad` to `dest`. */
static void cdfs_host_read(unsigned int fad, void *dest, unsigned int bytes) {
    net_command_3int_t *command = (net_command_3int_t *)(pkt_buf + ETHER_H_LEN + IP_H_LEN + UDP_H_LEN);
    unsigned int *ahead = (unsigned int *)(command + 1);

    if(bytes == NET_CDFS_AHEAD_BYTES && fad == cdfs_ahead_fad && dmabuffer_chunks == CDFS_AHEAD_COMPLETE) {
        cdfs_store(dest, (void *)dmabuffer, bytes);
        return;
    }

    do {
        memcpy(command->id, NET_SYSCALL_CDFSREAD, 4);
        command->value0 = htonl(fad);
        command->value1 = htonl((unsigned int)dest);
        command->value2 = htonl(bytes);
        *ahead = htonl(NET_CDFS_AHEAD_BYTES);

        cdfs_dest = dest;
        cdfs_left = bytes;
        cdfs_chunks = 0;
        dmabuffer_chunks = 0;
        cdfs_ahead_fad = fad + bytes / 2048;

        build_send_packet(sizeof(net_command_3int_t) + 4);
        kos_syscall_wait_for_retval();
        cdfs_dest = 0;
    } while(syscall_retval == NET_CDFS_DIRECT && cdfs_left);
}

int gdGdcReqCmd(int cmd, int *param) {
    struct TOC *toc;
    int i;


    switch(cmd) {
    case 16: /* PIO read sectors  */
    case 17: /* DMA read sectors  */
        cdfs_host_read(param[0], (void *)param[2], param[1] * 2048);

        param[3] = 0;
        gdStatus = 2;
        return gd_next_req_id();

    case 18: /* read toc */
    case 19: /* read toc, second form */
        toc = (struct TOC *)param[1];
        toc->entry[0] = 0;
        /* dc-tool 2.x turns this frame address into a wild file offset
         * and returns whatever it reads, so only ask a kosload host. */
        if(DCTOOL_MAJOR >= 3)
            cdfs_host_read(CDFS_FAD_TOC, toc, sizeof(struct TOC));
        if(toc->entry[0] == 0) {
            /* A kosload host that predates the TOC request zero-fills
             * the buffer: report a single data track at LBA 0. */
            toc->entry[0] = 0x41000096; /* CTRL = 4, ADR = 1, FAD = 150 */
            for(i = 1; i < 99; i++)
                toc->entry[i] = (unsigned int)-1;
            toc->first = 0x41010000; /* first = track 1 */
            toc->last = 0x41010000;  /* last = track 1 */
        }
        gdStatus = 2;
        return gd_next_req_id();

    case 28: /* DMA stream */
    case 37: /* PIO stream */
        /* Not supported.  Fail the request rather than refuse it: KOS tries
         * a refused one again for 10 ms before it reads the normal way. */
        gdStatus = -1;
        return gd_next_req_id();

    case 24: /* init disc */
        gdStatus = 2;
        return gd_next_req_id();

    default:
        /* Unsupported command */
        gdStatus = 0;
        return 0;
    }
}

void gdGdcExecServer(void) {
}

int gdGdcGetCmdStat(int f, int *status) {
    (void)f;
    if(gdStatus <= 0)
        status[0] = 0;
    return gdStatus;
}

int gdGdcGetDrvStat(int *param) {
    param[0] = 1;  /* paused */
    param[1] = 32; /* CD-ROM XA */
    return 0;
}

int gdGdcChangeDataType(int *param) {
    (void)param;
    return 0;
}

void gdGdcInitSystem(void) {
}
