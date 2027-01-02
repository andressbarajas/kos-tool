/* host/src/transport/serial.c */
/*
 * Serial transport implementation for kostool.
 *
 * Ported from dcload-serial/host-src/tool/dc-tool.c.
 * Implements the dcload serial protocol with LZO compression
 * and XOR checksums.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

#include <kosload/protocol.h>
#include <kostool/gdb.h>
#include <kostool/transport.h>
#include <kostool/platform.h>
#include "minilzo.h"

/* Declared in <kostool/platform.h>; defined here because this file is in every
 * build while the libusb backend that also reads it is conditional. */
int kostool_quiet_open;

#define HEAP_ALLOC(var, size) long __LZO_MMODEL var[((size) + (sizeof(long) - 1)) / sizeof(long)]

static HEAP_ALLOC(wrkmem, LZO1X_1_MEM_COMPRESS);

static bool serial_remote_supports_capabilities(const kostool_context_t *ctx);
static bool serial_remote_supports_argv(const kostool_context_t *ctx);

/* ===== Low-level serial helpers ===== */

static int serial_putc(kostool_context_t *ctx, uint8_t ch) {
    return ctx->serial_ops->write(ctx->serial_handle, &ch, 1);
}

static int serial_getc(kostool_context_t *ctx, uint8_t *ch) {
    int ret = ctx->serial_ops->read(ctx->serial_handle, ch, 1);
    if(ret != 1) {
        fprintf(stderr, "serial_getc: read error\n");
        *ch = 0;
        return -1;
    }
    return 0;
}

/* Blocking read of exactly count bytes */
static void blread(kostool_context_t *ctx, void *buf, int count) {
    uint8_t *tmp = buf;
    while(count > 0) {
        int ret = ctx->serial_ops->read(ctx->serial_handle, tmp, count);
        if(ret <= 0) {
            fprintf(stderr, "blread: read error (%d)\n", ret);
            return;
        }
        tmp += ret;
        count -= ret;
    }
}

/* Send 4-byte little-endian uint, then read back echo for verification */
static void send_uint(kostool_context_t *ctx, uint32_t value) {
    uint8_t b;

    b = value & 0xFF;
    serial_putc(ctx, b);
    b = (value >> 8) & 0xFF;
    serial_putc(ctx, b);
    b = (value >> 16) & 0xFF;
    serial_putc(ctx, b);
    b = (value >> 24) & 0xFF;
    serial_putc(ctx, b);

    uint8_t e0, e1, e2, e3;
    serial_getc(ctx, &e0);
    serial_getc(ctx, &e1);
    serial_getc(ctx, &e2);
    serial_getc(ctx, &e3);
    uint32_t echo = e0 | ((uint32_t)e1 << 8) | ((uint32_t)e2 << 16) | ((uint32_t)e3 << 24);

    if(echo != value)
        fprintf(stderr, "send_uint: echo mismatch (sent 0x%08x, got 0x%08x)\n", value, echo);
}

/* Receive 4-byte little-endian uint */
static uint32_t recv_uint(kostool_context_t *ctx) {
    uint8_t b0, b1, b2, b3;
    serial_getc(ctx, &b0);
    serial_getc(ctx, &b1);
    serial_getc(ctx, &b2);
    serial_getc(ctx, &b3);
    return b0 | ((uint32_t)b1 << 8) | ((uint32_t)b2 << 16) | ((uint32_t)b3 << 24);
}

/* ===== LZO send/recv ===== */

/*
 * Send size bytes to DC with LZO compression.
 * Data is sent in SERIAL_BUFFER_SIZE chunks.
 * Each chunk: type('C'/'U') + size + data + XOR checksum + wait for ack
 */
static void lzo_send_data(kostool_context_t *ctx, const uint8_t *addr, uint32_t size, int verbose) {
    uint8_t *buffer = malloc(SERIAL_BUFFER_SIZE + SERIAL_BUFFER_SIZE / 64 + 16 + 3);
    if(!buffer)
        return;

    if(verbose) {
        printf("send_data: ");
        fflush(stdout);
    }

    while(size > 0) {
        uint32_t sendsize = (size > SERIAL_BUFFER_SIZE) ? SERIAL_BUFFER_SIZE : size;
        lzo_uint csize;

        lzo1x_1_compress(addr, sendsize, buffer, &csize, wrkmem);

        if(csize < sendsize) {
            /* Send compressed */
            if(verbose) {
                printf("C");
                fflush(stdout);
            }
            serial_putc(ctx, SERIAL_DATA_COMPRESSED);
            send_uint(ctx, csize);
            uint8_t ack = SERIAL_DATA_BAD;
            while(ack != SERIAL_DATA_GOOD) {
                ctx->serial_ops->write(ctx->serial_handle, buffer, csize);
                uint8_t sum = 0;
                for(lzo_uint i = 0; i < csize; i++)
                    sum ^= buffer[i];
                serial_putc(ctx, sum);
                blread(ctx, &ack, 1);
            }
        } else {
            /* Send uncompressed */
            if(verbose) {
                printf("U");
                fflush(stdout);
            }
            serial_putc(ctx, SERIAL_DATA_UNCOMPRESSED);
            send_uint(ctx, sendsize);
            ctx->serial_ops->write(ctx->serial_handle, addr, sendsize);
            uint8_t sum = 0;
            for(uint32_t i = 0; i < sendsize; i++)
                sum ^= addr[i];
            serial_putc(ctx, sum);
            uint8_t ack;
            blread(ctx, &ack, 1);
        }

        size -= sendsize;
        addr += sendsize;
    }

    if(verbose) {
        printf("\n");
        fflush(stdout);
    }

    free(buffer);
}

/*
 * Receive total bytes from DC with LZO decompression.
 * Each chunk: type('C'/'U') + size + data + checksum + send ack
 */
static void lzo_recv_data(kostool_context_t *ctx, void *data, uint32_t total, int verbose) {
    if(verbose) {
        printf("recv_data: ");
        fflush(stdout);
    }

    uint8_t *out = data;
    while(total > 0) {
        uint8_t type;
        blread(ctx, &type, 1);

        uint32_t size = recv_uint(ctx);

        switch(type) {
        case SERIAL_DATA_UNCOMPRESSED: {
            if(verbose) {
                printf("U");
                fflush(stdout);
            }
            blread(ctx, out, size);
            uint8_t sum;
            blread(ctx, &sum, 1);
            uint8_t ok = SERIAL_DATA_GOOD;
            serial_putc(ctx, ok);
            total -= size;
            out += size;
            break;
        }
        case SERIAL_DATA_COMPRESSED: {
            if(verbose) {
                printf("C");
                fflush(stdout);
            }
            uint8_t *tmp = malloc(size);
            if(!tmp) {
                fprintf(stderr, "\nlzo_recv_data: malloc(%u) failed\n", size);
                return;
            }
            blread(ctx, tmp, size);
            uint8_t sum;
            blread(ctx, &sum, 1);
            lzo_uint newsize;
            if(lzo1x_decompress(tmp, size, out, &newsize, 0) == LZO_E_OK) {
                uint8_t ok = SERIAL_DATA_GOOD;
                serial_putc(ctx, ok);
                total -= newsize;
                out += newsize;
            } else {
                uint8_t bad = SERIAL_DATA_BAD;
                serial_putc(ctx, bad);
                fprintf(stderr, "\nrecv_data: decompression failed!\n");
            }
            free(tmp);
            break;
        }
        default:
            break;
        }
    }

    if(verbose) {
        printf("\n");
        fflush(stdout);
    }
}

/* ===== Transport interface implementation ===== */

static int serial_init(kostool_context_t *ctx) {
    if(lzo_init() != LZO_E_OK) {
        fprintf(stderr, "LZO initialization failed\n");
        return -1;
    }

    if(!ctx->device_name) {
        fprintf(stderr, "No serial device specified (use -t)\n");
        return -1;
    }

    /* Open at initial speed (default 57600) */
    ctx->serial_handle = ctx->serial_ops->open(ctx->device_name, SERIAL_DEFAULT_SPEED);
    if(!ctx->serial_handle) {
        if(!kostool_quiet_open)
            fprintf(stderr, "Failed to open serial device %s\n", ctx->device_name);
        return -1;
    }

    ctx->current_speed = SERIAL_DEFAULT_SPEED;

    /* If user requested a different speed, negotiate it */
    if(ctx->initial_speed != SERIAL_DEFAULT_SPEED) {
        if(!transport_can_change_speed(ctx->transport)) {
            fprintf(stderr, "%s transport does not support speed changes\n", ctx->transport->name);
            return -1;
        }
        if(ctx->transport->change_speed(ctx, ctx->initial_speed) != 0) {
            fprintf(stderr, "Failed to change speed to %u\n", ctx->initial_speed);
            return -1;
        }
    }

    /* Query remote loader version.
     * Protocol: send 'V', DC echoes 'V', sends version string + \n.
     * dcload-serial's scif_puts() also appends \r after \n, so we
     * must consume that trailing byte to keep the buffer clean. */
    {
        uint8_t v_cmd = 'V';
        ctx->serial_ops->write(ctx->serial_handle, &v_cmd, 1);

        /* Consume the command echo byte */
        uint8_t echo;
        serial_getc(ctx, &echo);

        int vi = 0;
        uint8_t ch;
        while(vi < (int)sizeof(ctx->remote_version_string) - 1) {
            if(serial_getc(ctx, &ch) != 0 || ch == '\n')
                break;
            ctx->remote_version_string[vi++] = (char)ch;
        }
        ctx->remote_version_string[vi] = '\0';

        /* Consume trailing \r (dcload-serial's scif_puts adds \r after \n) */
        serial_getc(ctx, &ch);

        ctx->remote_capabilities = 0;
        /* Modern serial loaders can answer a dedicated capability query.
         * Legacy dcload-serial does not support unknown commands, so only
         * probe loaders whose version string identifies them as kosload. */
        if(serial_remote_supports_capabilities(ctx)) {
            uint8_t caps_cmd = SERIAL_CMD_CAPABILITIES;
            ctx->serial_ops->write(ctx->serial_handle, &caps_cmd, 1);
            serial_getc(ctx, &echo);
            send_uint(ctx, ctx->kostool_capabilities);
            ctx->remote_capabilities = recv_uint(ctx);
        }

        if(!ctx->quiet_mode)
            printf("%s\n", ctx->remote_version_string);
    }

    return 0;
}

static void serial_shutdown(kostool_context_t *ctx) {
    int launched_without_console = ctx->program_executed && !ctx->console_enabled && !ctx->dumb_terminal;

    if(!ctx->serial_handle)
        return;

    /* Restore initial speed if we changed it */
    if(ctx->current_speed != SERIAL_DEFAULT_SPEED && !launched_without_console) {
        /* Try to change back - but don't fail if it doesn't work */
        uint8_t c = SERIAL_CMD_SPEED;
        ctx->serial_ops->write(ctx->serial_handle, &c, 1);
        blread(ctx, &c, 1);
        send_uint(ctx, SERIAL_DEFAULT_SPEED);

        ctx->serial_ops->close(ctx->serial_handle);
        ctx->serial_handle = ctx->serial_ops->open(ctx->device_name, SERIAL_DEFAULT_SPEED);
        if(ctx->serial_handle) {
            uint32_t rv = 0xdeadbeef;
            send_uint(ctx, rv);
            recv_uint(ctx);
        }
    } else if(launched_without_console) {
        /* After EXEC with -n there is no console/progexit loop keeping the
         * loader protocol alive, so waiting for a baud-reset handshake here
         * can block forever. Close the port as-is and let the next session
         * renegotiate from the default boot speed. */
    }

    /* Close GDB socket if started */
    if(ctx->gdb_enabled)
        gdb_shutdown(ctx);

    if(ctx->serial_handle) {
        ctx->serial_ops->flush(ctx->serial_handle);
        ctx->serial_ops->close(ctx->serial_handle);
        ctx->serial_handle = NULL;
    }

    gdb_socket_runtime_cleanup(ctx);
}

/*
 * Send binary data to DC target at dest_addr.
 * Serial protocol: send 'B' command, read ack, send addr, send size, send data
 * w/ LZO.
 */
static int serial_send_data(kostool_context_t *ctx, const uint8_t *data, uint32_t dest_addr, uint32_t size) {
    uint8_t c = SERIAL_CMD_LOAD_BEGIN;
    ctx->serial_ops->write(ctx->serial_handle, &c, 1);
    blread(ctx, &c, 1);

    send_uint(ctx, dest_addr);
    send_uint(ctx, size);

    lzo_send_data(ctx, data, size, 1);
    return 0;
}

/*
 * Download data from DC target at src_addr.
 * Serial protocol: send 'F'/'G' command, read ack, send addr/size/wrkmem, recv
 * w/ LZO.
 */
static int serial_recv_data(kostool_context_t *ctx, uint8_t *data, uint32_t src_addr, uint32_t size,
                            int quiet) {
    uint8_t c = quiet ? SERIAL_CMD_DOWNLOAD_Q : SERIAL_CMD_DOWNLOAD;
    ctx->serial_ops->write(ctx->serial_handle, &c, 1);
    blread(ctx, &c, 1);

    uint32_t wrkmem_addr = 0;

    if(ctx->console_type == CONSOLE_DC)
        wrkmem_addr = DC_LZO_WRKMEM_ADDR;
    else if(ctx->console_type == CONSOLE_GC)
        wrkmem_addr = GC_LZO_WRKMEM_ADDR;
    else if(ctx->console_type == CONSOLE_PSP)
        wrkmem_addr = PSP_LZO_WRKMEM_ADDR;

    /* If the read range overlaps wrkmem, the console would corrupt the
     * data with LZO hash tables. Send 0 to force uncompressed transfer. */
    if(src_addr < wrkmem_addr + LZO_WRKMEM_SIZE && src_addr + size > wrkmem_addr)
        wrkmem_addr = 0;

    send_uint(ctx, src_addr);
    send_uint(ctx, size);
    send_uint(ctx, wrkmem_addr);

    lzo_recv_data(ctx, data, size, 1);
    return 0;
}

/*
 * Serial protocol doesn't use 4-byte command IDs.
 * This maps the generic interface to single-byte serial commands.
 */
static int serial_send_command(kostool_context_t *ctx, const char cmd[4], uint32_t addr, uint32_t size,
                               const uint8_t *data, uint32_t data_size) {
    (void)addr;
    (void)size;
    (void)data;
    (void)data_size;

    /* Map network-style command IDs to serial command bytes */
    uint8_t c;
    if(memcmp(cmd, NET_CMD_EXECUTE, 4) == 0)
        c = SERIAL_CMD_EXECUTE;
    else if(memcmp(cmd, NET_CMD_LOADBIN, 4) == 0)
        c = SERIAL_CMD_LOAD_BEGIN;
    else if(memcmp(cmd, NET_CMD_REBOOT, 4) == 0)
        c = SERIAL_CMD_REBOOT;
    else {
        fprintf(stderr, "serial: unsupported command %.4s\n", cmd);
        return -1;
    }

    ctx->serial_ops->write(ctx->serial_handle, &c, 1);
    return 0;
}

static int serial_recv_response(kostool_context_t *ctx, uint8_t *buffer, size_t buffer_size,
                                uint32_t timeout_usec) {
    (void)timeout_usec;
    if(buffer_size < 1)
        return -1;
    blread(ctx, buffer, 1);
    return 1;
}

/* The probe exists because legacy dcload-serial hangs on an unknown command, so
 * this stays a strict allowlist of loaders known to answer it rather than a
 * broad match.  Every loader that speaks the serial byte protocol has to appear
 * here: the PSP's transport is USB, but the protocol on top of it is this one,
 * and while it was missing the PSP negotiated NO capabilities at all -- which
 * silently disabled argv passing (KOSLOAD_CAP_ARGV) as well as the firmware
 * handoff flag, and never delivered the host's own capability word. */
static bool serial_remote_supports_capabilities(const kostool_context_t *ctx) {
    return strncmp(ctx->remote_version_string, "dc-load-serial ", 15) == 0 ||
           strncmp(ctx->remote_version_string, "gc-load-serial ", 15) == 0 ||
           strncmp(ctx->remote_version_string, "psp-load-usb ", 13) == 0;
}

static bool serial_remote_supports_argv(const kostool_context_t *ctx) {
    return (ctx->remote_capabilities & KOSLOAD_CAP_ARGV) != 0;
}

/*
 * Execute at address on DC.
 * Serial protocol: optionally send 'H' for CDFS redir, then send 'A' + addr +
 * console.
 */
static int serial_execute(kostool_context_t *ctx, uint32_t addr, int console_enabled, int cdfs_redir) {
    uint8_t c;
    bool send_argv = (ctx->prog_argc > 0) && serial_remote_supports_argv(ctx);

    /* Gate the firmware-update flag on the capability: a loader that predates
     * it reads the bit as part of the console bool and would turn console
     * redirection on for a handoff that has no program to redirect. */
    bool send_fw_update = ctx->fw_update_in_progress &&
                          (ctx->remote_capabilities & KOSLOAD_CAP_FW_PREPARE) != 0;

    if(cdfs_redir) {
        c = SERIAL_CMD_CDFS_REDIR;
        ctx->serial_ops->write(ctx->serial_handle, &c, 1);
        blread(ctx, &c, 1);
    }

    printf("Sending execute command (0x%08x, console=%d%s)...", addr, console_enabled,
           send_fw_update ? ", fw_update=1" : "");
    if(send_argv)
        printf("argv(%u, argv0=\"%s\")...", ctx->prog_argc, ctx->prog_argv_data);

    c = SERIAL_CMD_EXECUTE;
    ctx->serial_ops->write(ctx->serial_handle, &c, 1);
    blread(ctx, &c, 1);

    send_uint(ctx, addr);

    /* Encode "args follow" flag in bit 31 of console field.
     * kosload-serial checks this bit and reads argc + argv data after console.
     * Legacy dcload-serial just does if(console), so 0x80000001 is still
     * truthy (console enabled) — harmless.  Extra bytes are only sent when
     * args are present, so with no args the protocol is identical to legacy. */
    uint32_t console_flags = (uint32_t)console_enabled;
    if(send_argv)
        console_flags |= KOSLOAD_SERIAL_EXEC_ARGV;

    if(send_fw_update)
        console_flags |= KOSLOAD_SERIAL_EXEC_FW_UPDATE;

    send_uint(ctx, console_flags);

    if(send_argv) {
        send_uint(ctx, ctx->prog_argc);
        uint32_t argv_data_len = 0;
        for(uint32_t i = 0; i < ctx->prog_argc; i++)
            argv_data_len += (uint32_t)strlen(ctx->prog_argv_data + argv_data_len) + 1;
        send_uint(ctx, argv_data_len);
        ctx->serial_ops->write(ctx->serial_handle, (const uint8_t *)ctx->prog_argv_data, argv_data_len);
    }

    printf("executing\n");
    return 0;
}

/*
 * Change serial port speed.
 * Protocol: send 'S', read ack, send speed (with speedhack/extclk adjustments),
 * close port, reopen at new speed, verify with 0xdeadbeef exchange.
 */
static int serial_change_speed(kostool_context_t *ctx, uint32_t new_speed) {
    uint8_t c = SERIAL_CMD_SPEED;
    ctx->serial_ops->write(ctx->serial_handle, &c, 1);
    blread(ctx, &c, 1);

    /* Apply speedhack or external clock adjustments */
    uint32_t wire_speed = new_speed;
    if(ctx->speedhack && new_speed == 115200)
        wire_speed = 111607; /* N=13 instead of N=12, -3.0% error vs 4.3% */
    else if(ctx->speedhack && new_speed == 230400)
        wire_speed = 223214; /* N=6 instead of N=5, -2.8% error vs 11.5% */
    else if(ctx->use_extclk)
        wire_speed = 0;

    send_uint(ctx, wire_speed);

    printf("Changing speed to %u bps... ", new_speed);

    /* Close and reopen at the new speed */
    ctx->serial_ops->close(ctx->serial_handle);
    ctx->serial_handle = ctx->serial_ops->open(ctx->device_name, new_speed);
    if(!ctx->serial_handle) {
        fprintf(stderr, "Failed to reopen serial at %u bps\n", new_speed);
        return -1;
    }

    /* Verify the link with a 0xdeadbeef exchange */
    uint32_t rv = 0xdeadbeef;
    send_uint(ctx, rv);
    rv = recv_uint(ctx);

    ctx->current_speed = new_speed;
    printf("done\n");

    return 0;
}

static int serial_set_rtc(kostool_context_t *ctx, uint32_t timestamp) {
    uint8_t c = SERIAL_CMD_SETRTC;
    ctx->serial_ops->write(ctx->serial_handle, &c, 1);
    blread(ctx, &c, 1);
    send_uint(ctx, timestamp);
    printf("RTC synced\n");
    return 0;
}

/*
 * Reboot the loader.  Serial is a synchronous, host-driven stream: while a
 * user program runs, the loader is not reading top-level command bytes, so
 * this only takes effect at the idle command prompt (between programs).
 * Reset-while-running is network-only.
 */
static int serial_reset(kostool_context_t *ctx) {
    uint8_t c = SERIAL_CMD_REBOOT;
    printf("Resetting...\n");
    ctx->serial_ops->write(ctx->serial_handle, &c, 1);
    if(ctx->serial_ops->drain)
        ctx->serial_ops->drain(ctx->serial_handle);

    /* The loader is rebooting and is no longer listening at the negotiated
     * speed.  Mark the speed as default so serial_shutdown() skips its
     * speed-restore handshake (which would block on a loader that just
     * reset) and simply closes the port — i.e. the host just exits. */
    ctx->current_speed = SERIAL_DEFAULT_SPEED;
    return 0;
}

/* See maple_command() in client/common/serial/serial_transport.c. */
static int serial_maple(kostool_context_t *ctx, const uint8_t *cmd, size_t cmd_size, uint8_t *resp,
                        size_t *resp_size) {
    uint8_t c = SERIAL_CMD_MAPLE;
    uint8_t answer[4 + 255 * 4];
    uint32_t size, sum = 0;

    ctx->serial_ops->write(ctx->serial_handle, &c, 1);
    blread(ctx, &c, 1);

    ctx->serial_ops->write(ctx->serial_handle, cmd, (int)cmd_size);
    for(size_t i = 0; i < cmd_size; i++)
        sum = sum * 31 + cmd[i];
    send_uint(ctx, sum);

    size = recv_uint(ctx);
    if(size == 0 || size > sizeof(answer))
        return -1;
    blread(ctx, answer, (int)size);
    sum = 0;
    for(uint32_t i = 0; i < size; i++)
        sum = sum * 31 + answer[i];
    if(recv_uint(ctx) != sum)
        return -1;

    if(resp && resp_size) {
        if(size > *resp_size)
            size = (uint32_t)*resp_size;
        memcpy(resp, answer, size);
        *resp_size = size;
    }
    return 0;
}

const transport_ops_t serial_transport_ops = {
    .name = "serial",
    .capabilities = TRANSPORT_CAP_COMPRESS | TRANSPORT_CAP_RTC | TRANSPORT_CAP_SPEED_CHANGE |
                    TRANSPORT_CAP_RESET | TRANSPORT_CAP_MAPLE,
    .init = serial_init,
    .shutdown = serial_shutdown,
    .send_data = serial_send_data,
    .recv_data = serial_recv_data,
    .send_command = serial_send_command,
    .recv_response = serial_recv_response,
    .execute = serial_execute,
    .reset = serial_reset,
    .change_speed = serial_change_speed,
    .maple_command = serial_maple,
    .pmcr_command = NULL,
    .set_rtc = serial_set_rtc,
};
