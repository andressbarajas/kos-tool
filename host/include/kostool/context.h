/* host/include/kostool/context.h */
#ifndef KOSTOOL_CONTEXT_H
#define KOSTOOL_CONTEXT_H

#include <stddef.h>
#include <stdint.h>

/* Forward declarations — full definitions in their respective headers */
struct transport_ops;
struct platform_serial_ops;
struct platform_socket_ops;
struct platform_fs_ops;
struct platform_time_ops;

/* Console identity, derived from the loader's version string. */
typedef enum {
    CONSOLE_UNKNOWN,
    CONSOLE_DC,
    CONSOLE_GC,
    CONSOLE_PS2,
    CONSOLE_WII,
    CONSOLE_XBOX,
    CONSOLE_PSP
} console_type_t;

console_type_t detect_console(const char *name);

typedef struct kostool_context {
    /* Transport layer */
    const struct transport_ops *transport;
    void *transport_data;

    /* Platform abstractions */
    const struct platform_serial_ops *serial_ops;
    const struct platform_socket_ops *socket_ops;
    const struct platform_fs_ops *fs_ops;
    const struct platform_time_ops *time_ops;

    /* Serial port state */
    void *serial_handle;
    const char *device_name;
    uint32_t initial_speed;
    uint32_t current_speed;
    int speedhack;
    int use_extclk;

    /* Network state */
    int64_t socket_fd;
    int64_t socket_legacy;
    int64_t global_socket;
    int sockets_initialized;
    const char *hostname;
    uint16_t port;
    uint32_t installed_adapter;
    int legacy_mode;
    int force_legacy;
    int fast_mode;
    uint32_t rx_fifo_delay;
    uint32_t rx_fifo_delay_count;

    /* A request that came while the host waited for something else.  The console
     * loop serves it next.  net_request_len is 0 when there is none. */
    uint8_t net_request[2048];
    size_t net_request_len;

    /* GDB state */
    int gdb_enabled;
    int64_t gdb_server_socket;
    int64_t gdb_client_socket;
    int gdb_detach_pending;
    struct {
        int in_packet;
        int checksum_bytes;
        size_t payload_len;
        char payload[32];
    } gdb_client_probe;
    struct {
        int in_packet;
        int checksum_bytes;
        size_t payload_len;
        char payload[32];
    } gdb_target_probe;

    /* CDFS state */
    int cdfs_enabled;
    int cdfs_fd;
    void *cdfs_cdi; /* cdi_image_t * when the image is a CDI, else NULL */
    int cdfs_toc_served; /* the loader asked for the image's real TOC */
    const char *iso_filename;

    /* Fileserver state */
    const char *chroot_path;
    const char *map_path;
    int use_chroot;

    /* Command state */
    uint32_t load_address;
    uint32_t download_size;
    int console_enabled;
    int quiet_mode;
    int dumb_terminal;

    /* Diagnostics / timing */
    int diagnostics_enabled;
    uint64_t diagnostics_start_usec;
    uint64_t diagnostics_uploaded_bytes;
    uint64_t diagnostics_downloaded_bytes;
    uint64_t diagnostics_net_send_bytes;
    uint64_t diagnostics_net_recv_bytes;
    uint64_t diagnostics_net_send_stream_usec;
    uint64_t diagnostics_net_recv_stream_usec;
    uint64_t diagnostics_net_send_total_usec;
    uint64_t diagnostics_net_recv_total_usec;
    uint64_t diagnostics_net_retransmitted_bytes;
    uint32_t diagnostics_upload_sections;
    uint32_t diagnostics_net_recovery_requests;
    uint32_t diagnostics_net_loadbin_retries;
    uint32_t diagnostics_net_recv_rerequests;

    /* Argument vector data for the loaded program.
     * Serialized as: "argv0\0argv1\0...argvN\0". */
    uint32_t prog_argc;
    char     prog_argv_data[256];

    /* RTC sync */
    int rtc_sync;

    /* Program execution state */
    int program_executed;
    /* Set only while firmware_update.c is launching an update trampoline, so
     * the serial transport can flag the EXEC as a handoff rather than a user
     * program.  The network transport carries the same information in the
     * command's size field instead. */
    int fw_update_in_progress;

    /* addr2line (paths derived from the toolchain location in config_load) */
    const char *loaded_binary_path;
    char sh4_addr2line[512];        /* Full path to SH4 addr2line  (DC) */
    char ppc_addr2line[512];        /* Full path to PPC addr2line  (GC/Wii) */
    char mips_addr2line[512];       /* Full path to MIPS addr2line (PS2) */
    char xbox_addr2line[512];       /* Full path to i386 addr2line (Xbox) */
    char psp_addr2line[512];        /* Full path to Allegrex addr2line (PSP) */

    /* Target profiles (configured via kos-tool.cfg) */
    char config_path[512];
    char dc_serial[128];
    char gc_serial[128];
    char dc_ip[64];
    char gc_ip[64];
    char ps2_ip[64];
    char wii_ip[64];
    char xbox_ip[64];
    uint32_t serial_baud;

    /* Remote loader info (populated during transport init/handshake) */
    char     remote_version_string[128];
    uint32_t remote_capabilities;
    uint32_t kostool_capabilities; /* KOSTOOL_CAP_* announced to the loader */
    int      target_big_endian;  /* 0 = LE (DC/SH4, PS2/MIPS), 1 = BE (GC/Wii PPC) */
    console_type_t console_type; /* DC/GC/PS2/WII, from the version string */

    /* Firmware update */
    int skip_update;
    const char *firmware_path;

    /* --scrambled: always descramble raw Dreamcast uploads */
    int force_descramble;
} kostool_context_t;

#endif /* KOSTOOL_CONTEXT_H */
