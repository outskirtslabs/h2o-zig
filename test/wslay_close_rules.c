/*
 * Checks the Close that a wslay server context sends for bad input, as
 * patches/wslay-close-and-protocol-errors.patch defines it:
 *
 * - 1002 for a Close with a 1-byte payload and for each frame error that
 *   wslay_frame_recv reports, with wslay_event_recv returning 0.
 * - 1000 for a Close 1000 with a valid UTF-8 reason, and 1007 for one with an
 *   invalid byte, for every input chunk size from 1 to 16 bytes.
 * - 1009 in no-buffering mode for a message whose fragments together pass
 *   max_recv_msg_length.
 *
 * Stock wslay 1.1.1 fails each of these.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <wslay/wslay.h>

static int failures;

struct session {
    const uint8_t *in;
    size_t in_len;
    size_t in_off;
    size_t chunk;
    uint8_t out[4096];
    size_t out_len;
};

static ssize_t recv_cb(wslay_event_context_ptr ctx, uint8_t *buf, size_t len, int flags, void *user_data)
{
    struct session *s = user_data;
    (void)flags;
    size_t n = s->in_len - s->in_off;
    if (n == 0) {
        wslay_event_set_error(ctx, WSLAY_ERR_WOULDBLOCK);
        return -1;
    }
    if (n > len)
        n = len;
    if (n > s->chunk)
        n = s->chunk;
    memcpy(buf, s->in + s->in_off, n);
    s->in_off += n;
    return (ssize_t)n;
}

static ssize_t send_cb(wslay_event_context_ptr ctx, const uint8_t *data, size_t len, int flags, void *user_data)
{
    struct session *s = user_data;
    (void)flags;
    if (len > sizeof(s->out) - s->out_len) {
        wslay_event_set_error(ctx, WSLAY_ERR_CALLBACK_FAILURE);
        return -1;
    }
    memcpy(s->out + s->out_len, data, len);
    s->out_len += len;
    return (ssize_t)len;
}

static int genmask_cb(wslay_event_context_ptr ctx, uint8_t *buf, size_t len, void *user_data)
{
    (void)ctx, (void)user_data;
    memset(buf, 0, len);
    return 0;
}

static void on_msg_recv(wslay_event_context_ptr ctx, const struct wslay_event_on_msg_recv_arg *arg, void *user_data)
{
    (void)ctx, (void)arg, (void)user_data;
}

static void on_frame_recv_start(wslay_event_context_ptr ctx, const struct wslay_event_on_frame_recv_start_arg *arg,
                                void *user_data)
{
    (void)ctx, (void)arg, (void)user_data;
}

static void on_frame_recv_chunk(wslay_event_context_ptr ctx, const struct wslay_event_on_frame_recv_chunk_arg *arg,
                                void *user_data)
{
    (void)ctx, (void)arg, (void)user_data;
}

static void on_frame_recv_end(wslay_event_context_ptr ctx, void *user_data)
{
    (void)ctx, (void)user_data;
}

static const struct wslay_event_callbacks callbacks = {
    .recv_callback = recv_cb,
    .send_callback = send_cb,
    .genmask_callback = genmask_cb,
    .on_frame_recv_start_callback = on_frame_recv_start,
    .on_frame_recv_chunk_callback = on_frame_recv_chunk,
    .on_frame_recv_end_callback = on_frame_recv_end,
    .on_msg_recv_callback = on_msg_recv,
};

/* Writes a masked client frame with a minimal length field. */
static size_t client_frame(uint8_t *dst, int fin, uint8_t opcode, const uint8_t *payload, size_t len)
{
    static const uint8_t mask[4] = {0x37, 0xfa, 0x21, 0x3d};
    size_t off = 0;
    dst[off++] = (uint8_t)((fin ? 0x80 : 0) | opcode);
    if (len < 126) {
        dst[off++] = (uint8_t)(0x80 | len);
    } else {
        dst[off++] = 0x80 | 126;
        dst[off++] = (uint8_t)(len >> 8);
        dst[off++] = (uint8_t)len;
    }
    memcpy(dst + off, mask, 4);
    off += 4;
    for (size_t i = 0; i != len; ++i)
        dst[off + i] = payload[i] ^ mask[i % 4];
    return off + len;
}

/* Feeds `in` to a new server context in chunks of `chunk` bytes, sends what wslay queued, and checks the Close that went out. */
static void expect_close(const char *name, const uint8_t *in, size_t len, size_t chunk, int no_buffering, uint64_t max_msg,
                         uint16_t want)
{
    struct session s = {.in = in, .in_len = len, .chunk = chunk};
    wslay_event_context_ptr ctx;
    if (wslay_event_context_server_init(&ctx, &callbacks, &s) != 0) {
        fprintf(stderr, "wslay_event_context_server_init failed\n");
        exit(1);
    }
    wslay_event_config_set_no_buffering(ctx, no_buffering);
    wslay_event_config_set_max_recv_msg_length(ctx, max_msg);

    int recv_result = 0;
    for (size_t i = 0; i <= len && s.in_off < s.in_len && wslay_event_get_read_enabled(ctx); ++i) {
        recv_result = wslay_event_recv(ctx);
        if (recv_result != 0)
            break;
    }
    int send_result = wslay_event_send(ctx);

    /* the server sends an unmasked Close: 0x88, a 7-bit length, then the code */
    int wire_code = -1;
    if (s.out_len >= 4 && s.out[0] == 0x88 && (s.out[1] & 0x7f) >= 2)
        wire_code = (s.out[2] << 8) | s.out[3];
    uint16_t code_sent = wslay_event_get_status_code_sent(ctx);

    int ok = recv_result == 0 && send_result == 0 && wslay_event_get_close_sent(ctx) && code_sent == want && wire_code == want;
    if (!ok) {
        ++failures;
        fprintf(stderr,
                "FAIL %s, chunk %zu: want Close %u, got recv=%d send=%d close_sent=%d status_code_sent=%u wire_code=%d\n", name,
                chunk, want, recv_result, send_result, wslay_event_get_close_sent(ctx), code_sent, wire_code);
    }
    wslay_event_context_free(ctx);
}

int main(void)
{
    uint8_t buf[2048];
    size_t n;

    /* a Close with a 1-byte payload */
    static const uint8_t one[] = {0x03};
    n = client_frame(buf, 1, WSLAY_CONNECTION_CLOSE, one, sizeof(one));
    expect_close("Close with a 1-byte payload", buf, n, 4096, 0, 1000, 1002);

    /* a Ping with a 126-byte length */
    uint8_t ping[126];
    memset(ping, 'p', sizeof(ping));
    n = client_frame(buf, 1, WSLAY_PING, ping, sizeof(ping));
    expect_close("Ping with a 126-byte length", buf, n, 4096, 0, 1000, 1002);

    /* a Ping without FIN */
    n = client_frame(buf, 0, WSLAY_PING, ping, 2);
    expect_close("Ping without FIN", buf, n, 4096, 0, 1000, 1002);

    /* a 16-bit length that fits in 7 bits */
    static const uint8_t non_minimal[] = {0x82, 0x80 | 126, 0x00, 0x05, 0, 0, 0, 0, 1, 2, 3, 4, 5};
    expect_close("non-minimal 16-bit length", non_minimal, sizeof(non_minimal), 4096, 0, 1000, 1002);

    /* a 64-bit length with the top bit set */
    static const uint8_t top_bit[] = {0x82, 0x80 | 127, 0x80, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4};
    expect_close("64-bit length with the top bit set", top_bit, sizeof(top_bit), 4096, 0, 1000, 1002);

    /* Close 1000 with a reason of 2-byte and 3-byte UTF-8 sequences, then with an invalid byte */
    static const uint8_t good[] = {0x03, 0xe8, 'h', 0xc3, 0xa9, 'l', 'l', 'o', ' ', 0xe2, 0x82, 0xac, 'w', 0xc3, 0xb6, 'r', 'l', 'd'};
    static const uint8_t bad[] = {0x03, 0xe8, 'a', 'b', 'c', 'd', 0xff, 'e', 'f', 'g'};
    for (size_t chunk = 1; chunk <= 16; ++chunk) {
        n = client_frame(buf, 1, WSLAY_CONNECTION_CLOSE, good, sizeof(good));
        expect_close("Close 1000, valid UTF-8 reason", buf, n, chunk, 0, 1000, 1000);
        n = client_frame(buf, 1, WSLAY_CONNECTION_CLOSE, bad, sizeof(bad));
        expect_close("Close 1000, invalid UTF-8 reason", buf, n, chunk, 0, 1000, 1007);
    }

    /* no-buffering mode, limit 1000: two 600-byte fragments of one message */
    uint8_t part[600];
    memset(part, 'm', sizeof(part));
    n = client_frame(buf, 0, WSLAY_BINARY_FRAME, part, sizeof(part));
    n += client_frame(buf + n, 1, WSLAY_CONTINUATION_FRAME, part, sizeof(part));
    expect_close("no-buffering, two 600-byte fragments, limit 1000", buf, n, 4096, 1, 1000, 1009);

    if (failures != 0) {
        fprintf(stderr, "%d case(s) failed\n", failures);
        return 1;
    }
    printf("wslay_close_rules: all cases passed\n");
    return 0;
}
