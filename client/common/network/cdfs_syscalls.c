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

/* From network_syscalls.c */
extern void build_send_packet(int command_len);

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

/* Have the host write `bytes` bytes for frame address `fad` to `dest`. */
static void cdfs_host_read(unsigned int fad, void *dest, unsigned int bytes) {
    net_command_3int_t *command = (net_command_3int_t *)(pkt_buf + ETHER_H_LEN + IP_H_LEN + UDP_H_LEN);

    memcpy(command->id, NET_SYSCALL_CDFSREAD, 4);
    command->value0 = htonl(fad);
    command->value1 = htonl((unsigned int)dest);
    command->value2 = htonl(bytes);
    build_send_packet(sizeof(net_command_3int_t));
    bb->loop(0);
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
    if(gdStatus == 0)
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
