/*
 * Checks patches/h2o-http2-reset-stream.patch using only installed public
 * headers (h2o.h and h2o/http2.h) with an H2O server, a frame-inspecting TCP
 * relay, and the H2O HTTP client on one event loop over loopback TCP.
 *
 * Every h2o_http2_reset_stream call runs from a zero-delay timer on a separate
 * event-loop turn (callback_depth == 0), never from inside a stream callback.
 *
 * Cases:
 * - open_inflight: peer request side open, server send stalled on zero stream
 *   output window, idle timeout held; timer resets with CANCEL, follow-up
 *   h2o_send is ignored, and the idle-timeout hold is released.
 * - after_eos_idle: peer sent END_STREAM (proceed_req == NULL), no send in
 *   flight; write_req arms reset timer; sends RST_STREAM(INTERNAL).
 * - after_eos_inflight: peer sent END_STREAM while server send is in flight
 *   with zero output window; write_req arms reset timer; sends RST_STREAM(CANCEL).
 * - after_eos_zero_window: server filled the peer's exact stream window so
 *   send_in_flight == 0 and output_window == 0, then peer sent END_STREAM;
 *   timer sends RST_STREAM(CANCEL) without stalling on output_window.
 * - before_response_idempotent: on_req arms reset timer without calling
 *   h2o_start_response; timer calls h2o_http2_reset_stream twice; one
 *   RST_STREAM(REFUSED_STREAM) is sent and request disposal runs once.
 * - after_goaway: server sends GOAWAY (connection enters HALF_CLOSED) while a
 *   stream is live; timer calls h2o_http2_reset_stream and still resets the
 *   live stream with RST_STREAM(CANCEL).
 * - ordinary_headers_only_write_req_fail: regression test that an ordinary
 *   streaming handler sending a final headers-only response while the request
 *   body is open and returning -1 from write_req still emits
 *   RST_STREAM(STREAM_CLOSED) as stock H2O does.
 * - invalid_errnum_ndebug (NDEBUG only): out-of-range positive errnum clamps
 *   to INTERNAL_ERROR instead of indexing before protocol_level_errors.
 * - sibling_stream_survives: two streams share one HTTP/2 connection; resetting
 *   stream 1 after END_STREAM with a send in flight leaves stream 3 able to
 *   exchange data and complete cleanly.
 */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include "h2o.h"
#include "h2o/http2.h"

#define IDLE_TIMEOUT_MS 200
#define CLIENT_STREAM_WINDOW 65536
#define FLOOD_PAYLOAD_SIZE (CLIENT_STREAM_WINDOW * 2)
#define SCENARIO_DEADLINE_MS 10000

#define CHECK(cond)                                                                                                                \
    do {                                                                                                                           \
        if (!(cond)) {                                                                                                             \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #cond);                                               \
            exit(1);                                                                                                               \
        }                                                                                                                          \
    } while (0)

enum case_kind {
    CASE_OPEN_INFLIGHT,
    CASE_AFTER_EOS_IDLE,
    CASE_AFTER_EOS_INFLIGHT,
    CASE_AFTER_EOS_ZERO_WINDOW,
    CASE_BEFORE_RESPONSE_IDEMPOTENT,
    CASE_AFTER_GOAWAY,
    CASE_ORDINARY_HEADERS_ONLY_WRITE_REQ_FAIL,
    CASE_INVALID_ERRNUM_NDEBUG,
    CASE_SIBLING_SURVIVES
};

struct server_stream;

struct stream_liveness {
    int disposed;
};

struct scenario {
    const char *name;
    enum case_kind kind;
    int32_t reset_errnum;

    /* server counters */
    int requests;
    int active_streams;
    int callback_depth;
    int stop_calls;
    int dispose_calls;
    int cleanup_calls;
    int dispose_before_cleanup;
    int callbacks_after_dispose;
    int reset_ran;
    int saw_null_proceed_req;
    int saw_send_in_flight;
    int post_reset_send_ran;
    int stream_ready_for_reset;
    int goaway_triggered;
    uint32_t reset_stream_id;
    struct server_stream *target_stream;
    struct stream_liveness liveness[2];

    /* client side (primary stream) */
    int primary_status;
    size_t primary_received;
    const char *primary_error;
    int primary_done;
    int primary_head_received;
    int primary_write_ready;
    int primary_eos_sent;

    /* client side (sibling stream for CASE_SIBLING_SURVIVES) */
    int sibling_status;
    char sibling_received[16];
    size_t sibling_received_len;
    const char *sibling_error;
    int sibling_done;
    int sibling_head_received;
    int sibling_sent_payload;

    /* relay observations */
    int relay_connections;
    int rst_count;
    uint32_t rst_stream_id;
    uint32_t rst_error;
    int goaway_count;
    int goaway_before_done;
};

static h2o_globalconf_t config;
static h2o_context_t ctx;
static h2o_accept_ctx_t accept_ctx;
static h2o_evloop_t *loop;
static struct scenario *current;
static int open_h2_conns;
static uint8_t flood_buf[FLOOD_PAYLOAD_SIZE];

/* ---- server ---- */

struct cleanup_tracker {
    struct scenario *sc;
    struct stream_liveness *live;
};

struct server_stream {
    h2o_generator_t super;
    struct scenario *sc;
    struct stream_liveness *live;
    h2o_req_t *req;
    h2o_timer_t reset_timer;
    h2o_timer_t proceed_timer;
    int is_sibling;
    int send_in_flight;
    int opened;
    int eos_received;
    int payload_sent;
    int final_sent;
    char recv_buf[16];
    size_t recv_len;
};

static void on_reset_timer(h2o_timer_t *timer)
{
    struct server_stream *s = H2O_STRUCT_FROM_MEMBER(struct server_stream, reset_timer, timer);
    if (s->live->disposed) {
        ++s->sc->callbacks_after_dispose;
        return;
    }
    CHECK(s->sc->callback_depth == 0);
    s->sc->reset_ran = 1;
    s->sc->saw_null_proceed_req = (s->req->proceed_req == NULL);
    s->sc->saw_send_in_flight = s->send_in_flight;
    s->sc->reset_stream_id = (uint32_t)s->req->conn->callbacks->get_req_id(s->req);
    h2o_http2_reset_stream(s->req, s->sc->reset_errnum);
    CHECK(!s->live->disposed);

    if (s->sc->kind == CASE_BEFORE_RESPONSE_IDEMPOTENT) {
        /* Second call on the same stream must be an idempotent no-op. */
        h2o_http2_reset_stream(s->req, s->sc->reset_errnum);
        return;
    }

    /* A follow-up send after reset must be ignored (no assert, nothing sent). */
    static h2o_iovec_t extra = {H2O_STRLIT("must-be-ignored")};
    h2o_send(s->req, &extra, 1, H2O_SEND_STATE_IN_PROGRESS);
    s->sc->post_reset_send_ran = 1;
}

static void on_proceed_timer(h2o_timer_t *timer)
{
    struct server_stream *s = H2O_STRUCT_FROM_MEMBER(struct server_stream, proceed_timer, timer);
    if (s->live->disposed) {
        ++s->sc->callbacks_after_dispose;
        return;
    }
    if (s->req->proceed_req != NULL)
        s->req->proceed_req(s->req, NULL);
}

static void sibling_pump(struct server_stream *s)
{
    if (s->send_in_flight || s->final_sent)
        return;
    if (s->recv_len >= 4 && !s->payload_sent) {
        static h2o_iovec_t pong = {H2O_STRLIT("pong")};
        s->send_in_flight = 1;
        s->payload_sent = 1;
        h2o_send(s->req, &pong, 1, H2O_SEND_STATE_IN_PROGRESS);
    } else if (s->eos_received && s->payload_sent) {
        s->send_in_flight = 1;
        s->final_sent = 1;
        h2o_send(s->req, NULL, 0, H2O_SEND_STATE_FINAL);
    }
}

static void on_generator_proceed(h2o_generator_t *generator, h2o_req_t *req)
{
    struct server_stream *s = H2O_STRUCT_FROM_MEMBER(struct server_stream, super, generator);
    struct scenario *sc = s->sc;
    (void)req;
    ++sc->callback_depth;
    if (s->live->disposed) {
        ++sc->callbacks_after_dispose;
        --sc->callback_depth;
        return;
    }
    s->send_in_flight = 0;

    if (s->is_sibling) {
        s->opened = 1;
        sibling_pump(s);
        --sc->callback_depth;
        return;
    }

    if (!s->opened) {
        s->opened = 1;
        if (sc->kind == CASE_OPEN_INFLIGHT || sc->kind == CASE_AFTER_EOS_INFLIGHT || sc->kind == CASE_SIBLING_SURVIVES) {
            h2o_iovec_t vec = h2o_iovec_init(flood_buf, FLOOD_PAYLOAD_SIZE);
            s->send_in_flight = 1;
            h2o_send(s->req, &vec, 1, H2O_SEND_STATE_IN_PROGRESS);
        } else if (sc->kind == CASE_AFTER_EOS_ZERO_WINDOW) {
            /* Fill the peer's exact stream window so proceed runs with output_window == 0. */
            h2o_iovec_t vec = h2o_iovec_init(flood_buf, CLIENT_STREAM_WINDOW);
            s->send_in_flight = 1;
            h2o_send(s->req, &vec, 1, H2O_SEND_STATE_IN_PROGRESS);
        } else if (sc->kind == CASE_AFTER_EOS_IDLE || sc->kind == CASE_AFTER_GOAWAY || sc->kind == CASE_INVALID_ERRNUM_NDEBUG) {
            sc->stream_ready_for_reset = 1;
        }
        --sc->callback_depth;
        return;
    }

    if (sc->kind == CASE_AFTER_EOS_ZERO_WINDOW) {
        sc->stream_ready_for_reset = 1;
        if (s->eos_received && s->req->proceed_req == NULL && !sc->reset_ran && !h2o_timer_is_linked(&s->reset_timer))
            h2o_timer_link(loop, 0, &s->reset_timer);
    }
    --sc->callback_depth;
}

static void on_generator_stop(h2o_generator_t *generator, h2o_req_t *req)
{
    struct server_stream *s = H2O_STRUCT_FROM_MEMBER(struct server_stream, super, generator);
    struct scenario *sc = s->sc;
    (void)req;
    ++sc->callback_depth;
    h2o_timer_unlink(&s->reset_timer);
    h2o_timer_unlink(&s->proceed_timer);
    if (s->live->disposed) {
        ++sc->callbacks_after_dispose;
        --sc->callback_depth;
        return;
    }
    ++sc->stop_calls;
    --sc->callback_depth;
}

static int on_write_req(void *ctx_, int is_end_stream)
{
    struct server_stream *s = ctx_;
    struct scenario *sc = s->sc;
    ++sc->callback_depth;
    if (s->live->disposed) {
        ++sc->callbacks_after_dispose;
        --sc->callback_depth;
        return 0;
    }
    if (s->is_sibling) {
        size_t room = sizeof(s->recv_buf) - s->recv_len;
        size_t n = s->req->entity.len < room ? s->req->entity.len : room;
        if (n != 0) {
            memcpy(s->recv_buf + s->recv_len, s->req->entity.base, n);
            s->recv_len += n;
        }
        if (is_end_stream) {
            s->eos_received = 1;
        } else if (s->req->proceed_req != NULL) {
            h2o_timer_link(loop, 0, &s->proceed_timer);
        }
        sibling_pump(s);
        --sc->callback_depth;
        return 0;
    }

    if (sc->kind == CASE_ORDINARY_HEADERS_ONLY_WRITE_REQ_FAIL) {
        if (s->req->entity.len == 0 && !is_end_stream) {
            if (s->req->proceed_req != NULL)
                h2o_timer_link(loop, 0, &s->proceed_timer);
            --sc->callback_depth;
            return 0;
        }
        /* Ordinary handler: send a final headers-only response while the request body is still open, then fail write_req. */
        CHECK(!is_end_stream);
        sc->reset_stream_id = (uint32_t)s->req->conn->callbacks->get_req_id(s->req);
        s->req->res.status = 400;
        h2o_start_response(s->req, &s->super);
        h2o_send(s->req, NULL, 0, H2O_SEND_STATE_FINAL);
        --sc->callback_depth;
        return -1;
    }

    if (is_end_stream) {
        s->eos_received = 1;
        if ((sc->kind == CASE_AFTER_EOS_IDLE || sc->kind == CASE_AFTER_EOS_INFLIGHT || sc->kind == CASE_SIBLING_SURVIVES ||
             (sc->kind == CASE_AFTER_EOS_ZERO_WINDOW && sc->stream_ready_for_reset)) &&
            !sc->reset_ran && !h2o_timer_is_linked(&s->reset_timer)) {
            h2o_timer_link(loop, 0, &s->reset_timer);
        }
    } else if (s->req->proceed_req != NULL) {
        h2o_timer_link(loop, 0, &s->proceed_timer);
    }
    --sc->callback_depth;
    return 0;
}

static void on_session_dispose(void *p)
{
    struct server_stream *s = p;
    struct scenario *sc = s->sc;
    ++sc->callback_depth;
    h2o_timer_unlink(&s->reset_timer);
    h2o_timer_unlink(&s->proceed_timer);
    s->live->disposed = 1;
    if (sc->target_stream == s)
        sc->target_stream = NULL;
    --sc->active_streams;
    ++sc->dispose_calls;
    --sc->callback_depth;
}

static void on_cleanup_request(void *p)
{
    struct cleanup_tracker *tracker = p;
    if (tracker->live->disposed)
        ++tracker->sc->dispose_before_cleanup;
    ++tracker->sc->cleanup_calls;
}

static int on_req(h2o_handler_t *self, h2o_req_t *req)
{
    (void)self;
    struct scenario *sc = current;
    ++sc->callback_depth;
    int slot = sc->requests;
    CHECK(slot < 2);
    ++sc->requests;
    ++sc->active_streams;
    sc->liveness[slot].disposed = 0;

    /* Allocate cleanup tracker before session so LIFO pool teardown disposes
     * the session before request cleanup. */
    struct cleanup_tracker *tracker = h2o_mem_alloc_shared(&req->pool, sizeof(*tracker), on_cleanup_request);
    *tracker = (struct cleanup_tracker){.sc = sc, .live = &sc->liveness[slot]};

    struct server_stream *s = h2o_mem_alloc_shared(&req->pool, sizeof(*s), on_session_dispose);
    *s = (struct server_stream){
        .super = {.proceed = on_generator_proceed, .stop = on_generator_stop},
        .sc = sc,
        .live = &sc->liveness[slot],
        .req = req,
        .is_sibling = h2o_memis(req->input.path.base, req->input.path.len, H2O_STRLIT("/echo")),
    };
    h2o_timer_init(&s->reset_timer, on_reset_timer);
    h2o_timer_init(&s->proceed_timer, on_proceed_timer);

    if (!s->is_sibling)
        sc->target_stream = s;

    if (!s->is_sibling && sc->kind == CASE_BEFORE_RESPONSE_IDEMPOTENT) {
        /* Arm reset timer from on_req; never call h2o_http2_reset_stream inside the callback. */
        h2o_timer_link(loop, 0, &s->reset_timer);
        --sc->callback_depth;
        return 0;
    }

    CHECK(req->proceed_req != NULL);
    req->write_req.cb = on_write_req;
    req->write_req.ctx = s;
    on_write_req(s, 0);

    if (!s->is_sibling && sc->kind == CASE_ORDINARY_HEADERS_ONLY_WRITE_REQ_FAIL) {
        --sc->callback_depth;
        return 0;
    }

    req->res.status = 200;
    if (!s->is_sibling && sc->kind == CASE_OPEN_INFLIGHT)
        h2o_http2_hold_idle_timeout(req);
    h2o_start_response(req, &s->super);
    s->send_in_flight = 1;
    h2o_send(req, NULL, 0, H2O_SEND_STATE_IN_PROGRESS);
    --sc->callback_depth;
    return 0;
}

static void on_accept(h2o_socket_t *listener, const char *err)
{
    CHECK(err == NULL);
    h2o_socket_t *sock = h2o_evloop_socket_accept(listener);
    if (sock != NULL)
        h2o_accept(listener->data, sock);
}

static h2o_socket_t *listen_on_loopback(h2o_socket_cb on_accept_cb, void *data, uint16_t *port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    CHECK(bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    socklen_t addrlen = sizeof(addr);
    CHECK(getsockname(fd, (struct sockaddr *)&addr, &addrlen) == 0);
    CHECK(listen(fd, 16) == 0);
    h2o_socket_t *listener = h2o_evloop_socket_create(loop, fd, H2O_SOCKET_FLAG_DONT_READ);
    listener->data = data;
    h2o_socket_read_start(listener, on_accept_cb);
    *port = ntohs(addr.sin_port);
    return listener;
}

/* ---- relay ---- */

static struct {
    struct sockaddr_in server_addr;
    h2o_socket_t *client_side;
    h2o_socket_t *server_side;
    h2o_buffer_t *frames;
} relay;

static void relay_close(void)
{
    if (relay.client_side != NULL) {
        h2o_socket_close(relay.client_side);
        relay.client_side = NULL;
    }
    if (relay.server_side != NULL) {
        h2o_socket_close(relay.server_side);
        relay.server_side = NULL;
    }
    if (relay.frames != NULL)
        h2o_buffer_dispose(&relay.frames);
}

static h2o_socket_t *relay_peer(h2o_socket_t *sock)
{
    return sock == relay.client_side ? relay.server_side : relay.client_side;
}

static void relay_decode_frames(h2o_buffer_t *input)
{
    h2o_buffer_append(&relay.frames, input->bytes, input->size);
    for (;;) {
        h2o_http2_frame_t frame;
        const char *err_desc = NULL;
        ssize_t n = h2o_http2_decode_frame(&frame, (const uint8_t *)relay.frames->bytes, relay.frames->size, 16777215, &err_desc);
        if (n == H2O_HTTP2_ERROR_INCOMPLETE)
            return;
        CHECK(n > 0);
        if (frame.type == H2O_HTTP2_FRAME_TYPE_RST_STREAM) {
            h2o_http2_rst_stream_payload_t rst;
            CHECK(h2o_http2_decode_rst_stream_payload(&rst, &frame, &err_desc) == 0);
            ++current->rst_count;
            current->rst_stream_id = frame.stream_id;
            current->rst_error = rst.error_code;
        } else if (frame.type == H2O_HTTP2_FRAME_TYPE_GOAWAY) {
            ++current->goaway_count;
            if (!current->primary_done)
                current->goaway_before_done = 1;
        }
        h2o_buffer_consume(&relay.frames, n);
    }
}

static void relay_on_read(h2o_socket_t *sock, const char *err);

static void relay_on_write_complete(h2o_socket_t *sock, const char *err)
{
    if (err != NULL) {
        relay_close();
        return;
    }
    h2o_socket_t *from = relay_peer(sock);
    h2o_buffer_consume(&from->input, from->input->size);
    h2o_socket_read_start(from, relay_on_read);
}

static void relay_on_read(h2o_socket_t *sock, const char *err)
{
    if (err != NULL) {
        relay_close();
        return;
    }
    if (sock->input->size == 0)
        return;
    if (sock == relay.server_side)
        relay_decode_frames(sock->input);
    h2o_socket_read_stop(sock);
    h2o_iovec_t buf = h2o_iovec_init(sock->input->bytes, sock->input->size);
    h2o_socket_write(relay_peer(sock), &buf, 1, relay_on_write_complete);
}

static void relay_on_server_connect(h2o_socket_t *sock, const char *err)
{
    (void)sock;
    CHECK(err == NULL);
    h2o_socket_read_start(relay.client_side, relay_on_read);
    h2o_socket_read_start(relay.server_side, relay_on_read);
}

static void relay_on_accept(h2o_socket_t *listener, const char *err)
{
    CHECK(err == NULL);
    h2o_socket_t *sock = h2o_evloop_socket_accept(listener);
    if (sock == NULL)
        return;
    CHECK(relay.client_side == NULL);
    ++current->relay_connections;
    relay.client_side = sock;
    relay.server_side =
        h2o_socket_connect(loop, (struct sockaddr *)&relay.server_addr, sizeof(relay.server_addr), relay_on_server_connect, NULL);
    CHECK(relay.server_side != NULL);
    h2o_buffer_init(&relay.frames, &h2o_socket_buffer_prototype);
}

/* ---- client ---- */

struct client_stream {
    int is_sibling;
    int hold_body_reads;
    h2o_url_t url;
    h2o_httpclient_t *client;
};

static void on_h2_sock_close(void *data)
{
    (void)data;
    --open_h2_conns;
}

static void on_client_proceed(h2o_httpclient_t *client, const char *errstr)
{
    struct client_stream *cs = client->data;
    if (errstr != NULL) {
        if (cs->is_sibling) {
            if (current->sibling_error == NULL)
                current->sibling_error = errstr;
        } else {
            if (current->primary_error == NULL)
                current->primary_error = errstr;
        }
    } else if (!cs->is_sibling) {
        current->primary_write_ready = 1;
    }
}

static void client_finish(struct client_stream *cs, const char *errstr)
{
    if (cs->is_sibling) {
        if (errstr != NULL && errstr != h2o_httpclient_error_is_eos && current->sibling_error == NULL)
            current->sibling_error = errstr;
        current->sibling_done = 1;
    } else {
        if (errstr != NULL && errstr != h2o_httpclient_error_is_eos && current->primary_error == NULL)
            current->primary_error = errstr;
        current->primary_done = 1;
    }
    cs->client = NULL;
}

static int on_body(h2o_httpclient_t *client, const char *errstr, h2o_header_t *trailers, size_t num_trailers)
{
    (void)trailers, (void)num_trailers;
    struct client_stream *cs = client->data;
    h2o_buffer_t *buf = *client->buf;

    if (cs->is_sibling) {
        size_t room = sizeof(current->sibling_received) - current->sibling_received_len;
        size_t n = buf->size < room ? buf->size : room;
        if (n != 0) {
            memcpy(current->sibling_received + current->sibling_received_len, buf->bytes, n);
            current->sibling_received_len += n;
        }
        h2o_buffer_consume(client->buf, buf->size);
        if (client->update_window != NULL)
            client->update_window(client);
        if (errstr != NULL) {
            client_finish(cs, errstr);
            return -1;
        }
        if (current->sibling_received_len >= 4)
            CHECK(client->write_req(client, h2o_iovec_init(NULL, 0), 1) == 0);
        return 0;
    }

    if (!cs->hold_body_reads) {
        current->primary_received += buf->size;
        h2o_buffer_consume(client->buf, buf->size);
        if (client->update_window != NULL)
            client->update_window(client);
    } else {
        /* Leave bytes unconsumed without calling update_window so stream output_window hits 0. */
        current->primary_received = buf->size;
    }

    if (errstr != NULL) {
        client_finish(cs, errstr);
        return -1;
    }
    return 0;
}

static h2o_httpclient_body_cb on_head(h2o_httpclient_t *client, const char *errstr, h2o_httpclient_on_head_t *args)
{
    struct client_stream *cs = client->data;
    if (errstr != NULL && errstr != h2o_httpclient_error_is_eos) {
        client_finish(cs, errstr);
        return NULL;
    }
    if (cs->is_sibling) {
        current->sibling_status = args->status;
        current->sibling_head_received = 1;
    } else {
        current->primary_status = args->status;
        current->primary_head_received = 1;
    }
    if (errstr == h2o_httpclient_error_is_eos || args->status != 200) {
        client_finish(cs, NULL);
        return NULL;
    }
    return on_body;
}

static h2o_httpclient_head_cb on_connect(h2o_httpclient_t *client, const char *errstr, h2o_iovec_t *method, h2o_url_t *url,
                                         const h2o_header_t **headers, size_t *num_headers, h2o_iovec_t *body,
                                         h2o_httpclient_proceed_req_cb *proceed_req_cb, h2o_httpclient_properties_t *props,
                                         h2o_url_t *origin)
{
    (void)props, (void)origin;
    struct client_stream *cs = client->data;
    if (errstr != NULL) {
        client_finish(cs, errstr);
        return NULL;
    }
    h2o_httpclient_conn_properties_t conn_props = {};
    client->get_conn_properties(client, &conn_props);
    if (conn_props.sock->on_close.cb == NULL) {
        conn_props.sock->on_close.cb = on_h2_sock_close;
        ++open_h2_conns;
    }
    *method = h2o_iovec_init(H2O_STRLIT("CONNECT"));
    *url = cs->url;
    *headers = NULL;
    *num_headers = 0;
    *body = h2o_iovec_init(NULL, 0);
    *proceed_req_cb = on_client_proceed;
    cs->client = client;
    return on_head;
}

/* ---- driver ---- */

static void run_scenario(struct scenario *sc, uint16_t relay_port)
{
    current = sc;

    char reset_url_str[64], echo_url_str[64];
    snprintf(reset_url_str, sizeof(reset_url_str), "http://127.0.0.1:%u/reset", relay_port);
    snprintf(echo_url_str, sizeof(echo_url_str), "http://127.0.0.1:%u/echo", relay_port);

    h2o_mem_pool_t pool;
    h2o_mem_init_pool(&pool);

    struct client_stream primary = {
        .is_sibling = 0,
        .hold_body_reads = (sc->kind == CASE_OPEN_INFLIGHT || sc->kind == CASE_AFTER_EOS_INFLIGHT ||
                            sc->kind == CASE_AFTER_EOS_ZERO_WINDOW || sc->kind == CASE_SIBLING_SURVIVES),
    };
    struct client_stream sibling = {.is_sibling = 1, .hold_body_reads = 0};
    CHECK(h2o_url_parse(&pool, reset_url_str, SIZE_MAX, &primary.url) == 0);
    CHECK(h2o_url_parse(&pool, echo_url_str, SIZE_MAX, &sibling.url) == 0);

    h2o_socketpool_t sockpool;
    h2o_socketpool_target_t *target = h2o_socketpool_create_target(&primary.url, NULL);
    h2o_socketpool_init_specific(&sockpool, SIZE_MAX, &target, 1, NULL);
    h2o_socketpool_set_timeout(&sockpool, 10000);
    h2o_socketpool_register_loop(&sockpool, loop);
    h2o_httpclient_connection_pool_t connpool;
    h2o_httpclient_connection_pool_init(&connpool, &sockpool);

    h2o_httpclient_ctx_t client_ctx = {
        .loop = loop,
        .getaddr_receiver = &ctx.receivers.hostinfo_getaddr,
        .io_timeout = SCENARIO_DEADLINE_MS,
        .connect_timeout = 5000,
        .first_byte_timeout = SCENARIO_DEADLINE_MS,
        .keepalive_timeout = SCENARIO_DEADLINE_MS,
        .max_buffer_size = CLIENT_STREAM_WINDOW,
        .force_cleartext_http2 = 1,
        .upgrade_follows_selector = 1,
        .protocol_selector = {.ratio = {.http2 = 100}},
        .http2 = {.max_concurrent_streams = 100},
    };

    h2o_httpclient_t *hc1 = NULL, *hc2 = NULL;
    h2o_httpclient_connect(&hc1, &pool, &primary, &client_ctx, &connpool, &primary.url, "websocket", on_connect);
    int sibling_opened = 0;

    uint64_t start = h2o_now(loop);
    int completed = 0;
    int body_chunk_sent = 0;
    while (h2o_now(loop) - start < SCENARIO_DEADLINE_MS) {
        h2o_evloop_run(loop, 10);

        /* Open sibling stream after the primary stream is established on the HTTP/2 connection so both share one connection. */
        if (sc->kind == CASE_SIBLING_SURVIVES && !sibling_opened && sc->primary_head_received) {
            sibling_opened = 1;
            h2o_httpclient_connect(&hc2, &pool, &sibling, &client_ctx, &connpool, &sibling.url, "websocket", on_connect);
        }

        if (sc->kind == CASE_OPEN_INFLIGHT && sc->primary_received >= CLIENT_STREAM_WINDOW && !sc->reset_ran &&
            sc->target_stream != NULL && !h2o_timer_is_linked(&sc->target_stream->reset_timer)) {
            h2o_timer_link(loop, 0, &sc->target_stream->reset_timer);
        }

        if (sc->kind == CASE_AFTER_GOAWAY && sc->primary_head_received && sc->stream_ready_for_reset &&
            sc->target_stream != NULL) {
            if (!sc->goaway_triggered) {
                sc->goaway_triggered = 1;
                sc->target_stream->req->conn->callbacks->close_idle_connection(sc->target_stream->req->conn);
            } else if (sc->goaway_count >= 1 && !sc->reset_ran && !h2o_timer_is_linked(&sc->target_stream->reset_timer)) {
                h2o_timer_link(loop, 0, &sc->target_stream->reset_timer);
            }
        }

        if (sc->kind == CASE_ORDINARY_HEADERS_ONLY_WRITE_REQ_FAIL && sc->primary_write_ready && !body_chunk_sent &&
            primary.client != NULL) {
            body_chunk_sent = 1;
            CHECK(primary.client->write_req(primary.client, h2o_iovec_init(H2O_STRLIT("aaaa")), 0) == 0);
        }

        if (sc->kind == CASE_INVALID_ERRNUM_NDEBUG && sc->primary_head_received && sc->stream_ready_for_reset && !sc->reset_ran &&
            sc->target_stream != NULL && !h2o_timer_is_linked(&sc->target_stream->reset_timer)) {
            h2o_timer_link(loop, 0, &sc->target_stream->reset_timer);
        }

        if (sc->kind == CASE_AFTER_EOS_IDLE && sc->primary_head_received && sc->stream_ready_for_reset && !sc->primary_eos_sent &&
            primary.client != NULL) {
            sc->primary_eos_sent = 1;
            CHECK(primary.client->write_req(primary.client, h2o_iovec_init(NULL, 0), 1) == 0);
        }

        if ((sc->kind == CASE_AFTER_EOS_INFLIGHT ||
             (sc->kind == CASE_SIBLING_SURVIVES && sc->sibling_head_received)) &&
            sc->primary_received >= CLIENT_STREAM_WINDOW && !sc->primary_eos_sent && primary.client != NULL) {
            sc->primary_eos_sent = 1;
            CHECK(primary.client->write_req(primary.client, h2o_iovec_init(NULL, 0), 1) == 0);
        }

        if (sc->kind == CASE_AFTER_EOS_ZERO_WINDOW && sc->primary_received >= CLIENT_STREAM_WINDOW &&
            sc->stream_ready_for_reset && !sc->primary_eos_sent && primary.client != NULL) {
            sc->primary_eos_sent = 1;
            CHECK(primary.client->write_req(primary.client, h2o_iovec_init(NULL, 0), 1) == 0);
        }

        if (sc->kind == CASE_SIBLING_SURVIVES && sc->primary_done && sc->cleanup_calls >= 1 && !sc->sibling_sent_payload &&
            sibling.client != NULL) {
            sc->sibling_sent_payload = 1;
            CHECK(sibling.client->write_req(sibling.client, h2o_iovec_init(H2O_STRLIT("ping")), 0) == 0);
        }

        if (sc->kind == CASE_SIBLING_SURVIVES) {
            if (sc->primary_done && sc->sibling_done && sc->active_streams == 0 && sc->cleanup_calls == 2) {
                completed = 1;
                break;
            }
        } else {
            if (sc->primary_done && sc->active_streams == 0 && sc->cleanup_calls == 1) {
                completed = 1;
                break;
            }
        }
    }
    CHECK(completed == 1);

    if (primary.client != NULL)
        primary.client->cancel(primary.client);
    if (sibling.client != NULL)
        sibling.client->cancel(sibling.client);

    /* Wait for the server's idle timeout to close the HTTP/2 connection so client_ctx and connpool outlive it. */
    uint64_t drain_start = h2o_now(loop);
    while (open_h2_conns != 0 || target->_shared.leased_count != 0 || relay.client_side != NULL) {
        CHECK(h2o_now(loop) - drain_start < SCENARIO_DEADLINE_MS);
        h2o_evloop_run(loop, 10);
    }

    h2o_socketpool_unregister_loop(&sockpool, loop);
    h2o_socketpool_dispose(&sockpool);
    h2o_mem_clear_pool(&pool);
}

static void report(const struct scenario *sc)
{
    printf("%s: requests=%d null_proceed=%d inflight=%d post_send=%d rst_count=%d(id=%u,err=%u) goaway=%d "
           "goaway_before_done=%d primary_done=%d primary_status=%d primary_err=%s stop=%d dispose=%d cleanup=%d order=%d "
           "after_dispose=%d relay_conns=%d sibling_done=%d sibling_recv=%.*s\n",
           sc->name, sc->requests, sc->saw_null_proceed_req, sc->saw_send_in_flight, sc->post_reset_send_ran, sc->rst_count,
           sc->rst_stream_id, sc->rst_error, sc->goaway_count, sc->goaway_before_done, sc->primary_done, sc->primary_status,
           sc->primary_error != NULL ? sc->primary_error : "none", sc->stop_calls, sc->dispose_calls, sc->cleanup_calls,
           sc->dispose_before_cleanup, sc->callbacks_after_dispose, sc->relay_connections, sc->sibling_done,
           (int)sc->sibling_received_len, sc->sibling_received);
    fflush(stdout);
}

static int should_run(int argc, char **argv, const char *name)
{
    if (argc <= 1)
        return 1;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], name) == 0)
            return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    memset(flood_buf, 0x5a, sizeof(flood_buf));

    h2o_config_init(&config);
    config.http2.idle_timeout = IDLE_TIMEOUT_MS;
    h2o_hostconf_t *hostconf = h2o_config_register_host(&config, h2o_iovec_init(H2O_STRLIT("default")), 65535);
    h2o_pathconf_t *pathconf = h2o_config_register_path(hostconf, "/", 0);
    h2o_handler_t *handler = h2o_create_handler(pathconf, sizeof(*handler));
    handler->on_req = on_req;
    handler->supports_request_streaming = 1;

    loop = h2o_evloop_create();
    h2o_context_init(&ctx, loop, &config);
    accept_ctx = (h2o_accept_ctx_t){.ctx = &ctx, .hosts = config.hosts};

    uint16_t port, relay_port;
    h2o_socket_t *listener = listen_on_loopback(on_accept, &accept_ctx, &port);
    h2o_socket_t *relay_listener = listen_on_loopback(relay_on_accept, NULL, &relay_port);
    relay.server_addr =
        (struct sockaddr_in){.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK), .sin_port = htons(port)};

    /* 1. Peer open, send in flight, stream window zero, idle timeout held */
    H2O_BUILD_ASSERT(H2O_HTTP2_ERROR_CANCEL < 0);
    if (should_run(argc, argv, "open_inflight")) {
        uint64_t cancel_errors_before = ctx.http2.events.protocol_level_errors[-H2O_HTTP2_ERROR_CANCEL];
        struct scenario open_inflight = {
            .name = "open_inflight",
            .kind = CASE_OPEN_INFLIGHT,
            .reset_errnum = H2O_HTTP2_ERROR_CANCEL,
        };
        run_scenario(&open_inflight, relay_port);
        report(&open_inflight);
        CHECK(open_inflight.reset_ran == 1);
        CHECK(open_inflight.saw_null_proceed_req == 0);
        CHECK(open_inflight.saw_send_in_flight == 1);
        CHECK(open_inflight.post_reset_send_ran == 1);
        CHECK(open_inflight.rst_count == 1);
        CHECK(open_inflight.rst_stream_id == open_inflight.reset_stream_id);
        CHECK(open_inflight.rst_error == (uint32_t)(-H2O_HTTP2_ERROR_CANCEL));
        CHECK(ctx.http2.events.protocol_level_errors[-H2O_HTTP2_ERROR_CANCEL] == cancel_errors_before + 1);
        CHECK(open_inflight.goaway_before_done == 0);
        CHECK(open_inflight.primary_done == 1 && open_inflight.primary_error != NULL);
        CHECK(open_inflight.stop_calls == 1);
        CHECK(open_inflight.dispose_calls == 1 && open_inflight.cleanup_calls == 1);
        CHECK(open_inflight.dispose_before_cleanup == 1 && open_inflight.callbacks_after_dispose == 0);
    }

    /* 2. After peer END_STREAM, no send in flight */
    if (should_run(argc, argv, "after_eos_idle")) {
        struct scenario after_eos_idle = {
            .name = "after_eos_idle",
            .kind = CASE_AFTER_EOS_IDLE,
            .reset_errnum = H2O_HTTP2_ERROR_INTERNAL,
        };
        run_scenario(&after_eos_idle, relay_port);
        report(&after_eos_idle);
        CHECK(after_eos_idle.reset_ran == 1);
        CHECK(after_eos_idle.saw_null_proceed_req == 1);
        CHECK(after_eos_idle.saw_send_in_flight == 0);
        CHECK(after_eos_idle.post_reset_send_ran == 1);
        CHECK(after_eos_idle.rst_count == 1);
        CHECK(after_eos_idle.rst_stream_id == after_eos_idle.reset_stream_id);
        CHECK(after_eos_idle.rst_error == (uint32_t)(-H2O_HTTP2_ERROR_INTERNAL));
        CHECK(after_eos_idle.goaway_before_done == 0);
        CHECK(after_eos_idle.primary_done == 1 && after_eos_idle.primary_error != NULL);
        CHECK(after_eos_idle.stop_calls == 1);
        CHECK(after_eos_idle.dispose_calls == 1 && after_eos_idle.cleanup_calls == 1);
        CHECK(after_eos_idle.dispose_before_cleanup == 1 && after_eos_idle.callbacks_after_dispose == 0);
    }

    /* 3. After peer END_STREAM with send in flight and zero output window */
    if (should_run(argc, argv, "after_eos_inflight")) {
        struct scenario after_eos_inflight = {
            .name = "after_eos_inflight",
            .kind = CASE_AFTER_EOS_INFLIGHT,
            .reset_errnum = H2O_HTTP2_ERROR_CANCEL,
        };
        run_scenario(&after_eos_inflight, relay_port);
        report(&after_eos_inflight);
        CHECK(after_eos_inflight.reset_ran == 1);
        CHECK(after_eos_inflight.saw_null_proceed_req == 1);
        CHECK(after_eos_inflight.saw_send_in_flight == 1);
        CHECK(after_eos_inflight.post_reset_send_ran == 1);
        CHECK(after_eos_inflight.rst_count == 1);
        CHECK(after_eos_inflight.rst_stream_id == after_eos_inflight.reset_stream_id);
        CHECK(after_eos_inflight.rst_error == (uint32_t)(-H2O_HTTP2_ERROR_CANCEL));
        CHECK(after_eos_inflight.goaway_before_done == 0);
        CHECK(after_eos_inflight.primary_done == 1 && after_eos_inflight.primary_error != NULL);
        CHECK(after_eos_inflight.stop_calls == 1);
        CHECK(after_eos_inflight.dispose_calls == 1 && after_eos_inflight.cleanup_calls == 1);
        CHECK(after_eos_inflight.dispose_before_cleanup == 1 && after_eos_inflight.callbacks_after_dispose == 0);
    }

    /* 4. After peer END_STREAM, no send in flight, output_window == 0 */
    if (should_run(argc, argv, "after_eos_zero_window")) {
        struct scenario after_eos_zero_window = {
            .name = "after_eos_zero_window",
            .kind = CASE_AFTER_EOS_ZERO_WINDOW,
            .reset_errnum = H2O_HTTP2_ERROR_CANCEL,
        };
        run_scenario(&after_eos_zero_window, relay_port);
        report(&after_eos_zero_window);
        CHECK(after_eos_zero_window.reset_ran == 1);
        CHECK(after_eos_zero_window.saw_null_proceed_req == 1);
        CHECK(after_eos_zero_window.saw_send_in_flight == 0);
        CHECK(after_eos_zero_window.post_reset_send_ran == 1);
        CHECK(after_eos_zero_window.primary_received == CLIENT_STREAM_WINDOW);
        CHECK(after_eos_zero_window.rst_count == 1);
        CHECK(after_eos_zero_window.rst_stream_id == after_eos_zero_window.reset_stream_id);
        CHECK(after_eos_zero_window.rst_error == (uint32_t)(-H2O_HTTP2_ERROR_CANCEL));
        CHECK(after_eos_zero_window.goaway_before_done == 0);
        CHECK(after_eos_zero_window.primary_done == 1 && after_eos_zero_window.primary_error != NULL);
        CHECK(after_eos_zero_window.stop_calls == 1);
        CHECK(after_eos_zero_window.dispose_calls == 1 && after_eos_zero_window.cleanup_calls == 1);
        CHECK(after_eos_zero_window.dispose_before_cleanup == 1 && after_eos_zero_window.callbacks_after_dispose == 0);
    }

    /* 5. Before h2o_start_response, armed by on_req, called twice (idempotent) */
    if (should_run(argc, argv, "before_response_idempotent")) {
        struct scenario before_resp = {
            .name = "before_response_idempotent",
            .kind = CASE_BEFORE_RESPONSE_IDEMPOTENT,
            .reset_errnum = H2O_HTTP2_ERROR_REFUSED_STREAM,
        };
        run_scenario(&before_resp, relay_port);
        report(&before_resp);
        CHECK(before_resp.reset_ran == 1);
        CHECK(before_resp.rst_count == 1);
        CHECK(before_resp.rst_stream_id == before_resp.reset_stream_id);
        CHECK(before_resp.rst_error == (uint32_t)(-H2O_HTTP2_ERROR_REFUSED_STREAM));
        CHECK(before_resp.goaway_before_done == 0);
        CHECK(before_resp.primary_done == 1 && before_resp.primary_error != NULL);
        CHECK(before_resp.stop_calls == 0);
        CHECK(before_resp.dispose_calls == 1 && before_resp.cleanup_calls == 1);
        CHECK(before_resp.dispose_before_cleanup == 1 && before_resp.callbacks_after_dispose == 0);
    }

    /* 6. Live stream reset after connection sent GOAWAY (HALF_CLOSED) */
    if (should_run(argc, argv, "after_goaway")) {
        struct scenario after_goaway = {
            .name = "after_goaway",
            .kind = CASE_AFTER_GOAWAY,
            .reset_errnum = H2O_HTTP2_ERROR_CANCEL,
        };
        run_scenario(&after_goaway, relay_port);
        report(&after_goaway);
        CHECK(after_goaway.goaway_count >= 1);
        CHECK(after_goaway.reset_ran == 1);
        CHECK(after_goaway.post_reset_send_ran == 1);
        CHECK(after_goaway.rst_count == 1);
        CHECK(after_goaway.rst_stream_id == after_goaway.reset_stream_id);
        CHECK(after_goaway.rst_error == (uint32_t)(-H2O_HTTP2_ERROR_CANCEL));
        CHECK(after_goaway.primary_done == 1 && after_goaway.primary_error != NULL);
        CHECK(after_goaway.stop_calls == 1);
        CHECK(after_goaway.dispose_calls == 1 && after_goaway.cleanup_calls == 1);
        CHECK(after_goaway.dispose_before_cleanup == 1 && after_goaway.callbacks_after_dispose == 0);
    }

    /* 7. Regression: ordinary headers-only response whose write_req fails still sends RST_STREAM(STREAM_CLOSED) */
    if (should_run(argc, argv, "ordinary_headers_only_write_req_fail")) {
        uint64_t stream_closed_before = ctx.http2.events.protocol_level_errors[-H2O_HTTP2_ERROR_STREAM_CLOSED];
        struct scenario ordinary = {
            .name = "ordinary_headers_only_write_req_fail",
            .kind = CASE_ORDINARY_HEADERS_ONLY_WRITE_REQ_FAIL,
            .reset_errnum = 0,
        };
        run_scenario(&ordinary, relay_port);
        report(&ordinary);
        CHECK(ordinary.reset_ran == 0);
        CHECK(ordinary.rst_count == 1);
        CHECK(ordinary.rst_stream_id == ordinary.reset_stream_id);
        CHECK(ordinary.rst_error == (uint32_t)(-H2O_HTTP2_ERROR_STREAM_CLOSED));
        CHECK(ctx.http2.events.protocol_level_errors[-H2O_HTTP2_ERROR_STREAM_CLOSED] == stream_closed_before + 1);
        CHECK(ordinary.primary_done == 1 && ordinary.primary_status == 400);
        CHECK(ordinary.dispose_calls == 1 && ordinary.cleanup_calls == 1);
        CHECK(ordinary.dispose_before_cleanup == 1 && ordinary.callbacks_after_dispose == 0);
    }

#ifdef NDEBUG
    /* 8. Non-assert build clamps out-of-range positive errnum instead of indexing before protocol_level_errors */
    if (should_run(argc, argv, "invalid_errnum_ndebug")) {
        uint64_t internal_errors_before = ctx.http2.events.protocol_level_errors[-H2O_HTTP2_ERROR_INTERNAL];
        struct scenario invalid_errnum = {
            .name = "invalid_errnum_ndebug",
            .kind = CASE_INVALID_ERRNUM_NDEBUG,
            .reset_errnum = -H2O_HTTP2_ERROR_CANCEL, /* invalid positive +8 */
        };
        run_scenario(&invalid_errnum, relay_port);
        report(&invalid_errnum);
        CHECK(invalid_errnum.reset_ran == 1);
        CHECK(invalid_errnum.rst_count == 1);
        CHECK(invalid_errnum.rst_stream_id == invalid_errnum.reset_stream_id);
        CHECK(invalid_errnum.rst_error == (uint32_t)(-H2O_HTTP2_ERROR_INTERNAL));
        CHECK(ctx.http2.events.protocol_level_errors[-H2O_HTTP2_ERROR_INTERNAL] == internal_errors_before + 1);
        CHECK(invalid_errnum.primary_done == 1 && invalid_errnum.primary_error != NULL);
        CHECK(invalid_errnum.stop_calls == 1);
        CHECK(invalid_errnum.dispose_calls == 1 && invalid_errnum.cleanup_calls == 1);
        CHECK(invalid_errnum.dispose_before_cleanup == 1 && invalid_errnum.callbacks_after_dispose == 0);
    }
#endif

    /* 9. Sibling stream on the same HTTP/2 connection survives reset of stream 1 */
    if (should_run(argc, argv, "sibling_stream_survives")) {
        struct scenario sibling = {
            .name = "sibling_stream_survives",
            .kind = CASE_SIBLING_SURVIVES,
            .reset_errnum = H2O_HTTP2_ERROR_CANCEL,
        };
        run_scenario(&sibling, relay_port);
        report(&sibling);
        CHECK(sibling.relay_connections == 1);
        CHECK(sibling.reset_ran == 1);
        CHECK(sibling.saw_null_proceed_req == 1);
        CHECK(sibling.saw_send_in_flight == 1);
        CHECK(sibling.post_reset_send_ran == 1);
        CHECK(sibling.rst_count == 1);
        CHECK(sibling.rst_stream_id == sibling.reset_stream_id);
        CHECK(sibling.rst_error == (uint32_t)(-H2O_HTTP2_ERROR_CANCEL));
        CHECK(sibling.goaway_before_done == 0);
        CHECK(sibling.primary_done == 1 && sibling.primary_error != NULL);
        CHECK(sibling.sibling_done == 1 && sibling.sibling_status == 200 && sibling.sibling_error == NULL);
        CHECK(sibling.sibling_received_len == 4 && memcmp(sibling.sibling_received, "pong", 4) == 0);
        CHECK(sibling.stop_calls == 1);
        CHECK(sibling.dispose_calls == 2 && sibling.cleanup_calls == 2);
        CHECK(sibling.dispose_before_cleanup == 2 && sibling.callbacks_after_dispose == 0);
    }

    h2o_socket_read_stop(listener);
    h2o_socket_close(listener);
    h2o_socket_read_stop(relay_listener);
    h2o_socket_close(relay_listener);
    h2o_context_dispose(&ctx);
    h2o_config_dispose(&config);
    printf("http2_reset_stream: all cases passed\n");
    return 0;
}
