/* host/src/dedup.c
 *
 * Recognizes a request the console sent again.  See dedup.h for the
 * rationale and wire format. */

#include <kostool/dedup.h>
#include <kosload/protocol.h>

#include <string.h>

static struct {
    uint32_t seq;         /* the last request we finished */
    int valid;            /* 1 once at least one request is finished */
    int capturing;        /* 1 between begin and end */
    uint32_t capture_seq; /* seq id being served right now */
} state;

int dedup_extract_seq(const uint8_t *buf, size_t len, uint32_t *out_seq) {
    if(!buf || len < NET_SEQ_TRAILER_LEN)
        return 0;
    const uint8_t *trailer = buf + len - NET_SEQ_TRAILER_LEN;
    if(memcmp(trailer, NET_SEQ_MAGIC, NET_SEQ_MAGIC_LEN) != 0)
        return 0;
    if(out_seq) {
        *out_seq = ((uint32_t)trailer[NET_SEQ_MAGIC_LEN + 0] << 24) |
                   ((uint32_t)trailer[NET_SEQ_MAGIC_LEN + 1] << 16) |
                   ((uint32_t)trailer[NET_SEQ_MAGIC_LEN + 2] << 8) |
                   ((uint32_t)trailer[NET_SEQ_MAGIC_LEN + 3]);
    }
    return 1;
}

int dedup_is_repeat(uint32_t seq) {
    return state.valid && seq == state.seq;
}

int dedup_is_stale(uint32_t seq) {
    if(!state.valid)
        return 0;
    /* Signed delta handles the (in-practice unreachable) 32-bit wrap too:
     * seq "at or before" the last committed seq is a superseded duplicate. */
    return (int32_t)(seq - state.seq) <= 0;
}

void dedup_begin_capture(uint32_t seq) {
    state.capturing = 1;
    state.capture_seq = seq;
    /* Don't touch state.seq / state.valid yet — only commit on
     * dedup_end_capture, so an aborted dispatch (e.g. socket error
     * mid-syscall) leaves the previous one intact. */
}

void dedup_end_capture(void) {
    if(!state.capturing)
        return;

    state.seq = state.capture_seq;
    state.valid = 1;
    state.capturing = 0;
}

uint32_t dedup_current_seq(void) {
    return state.capture_seq;
}

int dedup_is_capturing(void) {
    return state.capturing;
}
