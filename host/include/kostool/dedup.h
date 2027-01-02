/* host/include/kostool/dedup.h
 *
 * Recognizes repeated requests on the network console syscall path.
 *
 * The wire format is the KSQ0 trailer defined in <kosload/protocol.h>:
 * every modern client (kosload >= 3.0.0) appends an 8-byte trailer
 * (4-byte magic + BE 32-bit seq id) at the end of each syscall request
 * UDP payload.  The host echoes the same trailer on the RETVAL.
 *
 * Why we need it: the legacy syscall protocol has no retransmits, so a
 * lost packet (request or response) used to wedge both sides.  The Wii over
 * Wi-Fi, the Xbox and the Dreamcast Broadband Adapter send their request
 * again when no answer comes (kos_syscall_wait_for_retval in
 * client/common/network/network_syscalls.c — the other adapters wait
 * forever).  If the host has already serviced the original request,
 * re-running it would corrupt non-idempotent syscalls (read, lseek,
 * readdir), so it only sends the saved RETVAL again.
 *
 * Nothing else is sent again.  The data of a read() is in the console before
 * the RETVAL goes out (the console confirms it with DONEBIN), and a late copy
 * could land in memory the program uses for something else by then.  A disc
 * read asks for the chunks it misses itself.
 *
 * There is no time limit: a console that got no answer repeats its request
 * until it does, also after the network was away for minutes.
 *
 * Single-target scope: the host only talks to one console per
 * invocation, so remembering the last request is enough.
 *
 * Transparent to non-dedup clients: a request without the KSQ0 trailer
 * skips all of this (dedup_extract_seq returns 0), preserving
 * byte-for-byte the legacy dc-tool 2.0.1 behavior. */
#ifndef KOSTOOL_DEDUP_H
#define KOSTOOL_DEDUP_H

#include <stddef.h>
#include <stdint.h>

/* True if `buf` ends with the KSQ0 magic.  When true and out_seq is
 * non-NULL, writes the host-endian seq id; len must reflect just the
 * UDP payload (no Ethernet/IP/UDP headers). */
int dedup_extract_seq(const uint8_t *buf, size_t len, uint32_t *out_seq);

/* Is this the last request we finished, sent again?  Then its RETVAL may be
 * lost: the caller sends it once more. */
int dedup_is_repeat(uint32_t seq);

/* Is this an old request we already handled and should ignore?
 *
 * The client numbers its requests 1, 2, 3, ... and only moves to the next
 * number once it gets an answer.  So if a request shows up with a number we
 * already finished (<= the last one we did), it's just a late copy of an old
 * request the client has long since moved past — a leftover from the network
 * re-sending it.
 *
 * We must NOT run it again: re-running read/lseek/readdir would change state
 * on our side (e.g. advance the file position), corrupting the transfer the
 * client is actually doing now.  So return true here and the caller drops it.
 *
 * Call this only after dedup_is_repeat() has already said no.  Returns false
 * until we've handled at least one request (state.valid == 0), so the very
 * first request always counts as new. */
int dedup_is_stale(uint32_t seq);

/* Mark `seq` as being served.  It counts as finished, so that a repeat of it
 * is answered, only after dedup_end_capture. */
void dedup_begin_capture(uint32_t seq);
void dedup_end_capture(void);

/* Helpers used by send paths that need to know whether a request is
 * being served (to decide whether to echo the trailer on the wire). */
uint32_t dedup_current_seq(void);
int dedup_is_capturing(void);

#endif /* KOSTOOL_DEDUP_H */
