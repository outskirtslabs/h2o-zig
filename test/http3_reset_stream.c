/*
 * Checks patches/h2o-http3-reset-stream.patch using only installed public
 * headers (h2o.h, h2o/http3_server.h, picotls, quicly, OpenSSL) with an H2O
 * HTTP/3 server, a loopback UDP relay, and the H2O HTTP/3 client on one event
 * loop.
 *
 * Every h2o_http3_reset_stream call runs from a zero-delay timer on a separate
 * event-loop turn (callback_depth == 0), never from inside a stream callback.
 *
 * Cases:
 * - open_inflight: peer request side open, server send stalled on small client
 *   stream window; timer resets stream to CLOSE_WAIT, a follow-up h2o_send is
 *   ignored (no assert, no extra bytes), and client observes QUIC RESET_STREAM
 *   and STOP_SENDING frames.
 * - after_eos_idle: peer sent FIN and server drained proceed_req so
 *   proceed_req == NULL and send_in_flight == 0; timer resets with INTERNAL
 *   and disposes request once.
 * - after_eos_inflight: peer sent FIN while server send is in flight; timer
 *   resets with REQUEST_CANCELLED and follow-up h2o_send is ignored.
 * - peer_ignores_stop_sending: UDP relay blackholes all client->server packets
 *   before reset so the peer never answers STOP_SENDING and quicly keeps the
 *   transport stream open; server request disposal still runs before forwarding
 *   is restored or connections close, follow-up h2o_send is ignored, and client
 *   observes RESET_STREAM.
 * - before_response_idempotent: on_req arms reset timer without calling
 *   h2o_start_response; timer calls h2o_http3_reset_stream twice; client
 *   observes RESET_STREAM and request disposal runs once.
 * - reset_after_proceed_req_error: timer calls req->proceed_req(req, err) to
 *   enter CLOSE_WAIT without scheduling disposal, then calls
 *   h2o_http3_reset_stream while client->server packets are blackholed; server
 *   request disposal still runs before teardown.
 * - reset_while_quic_closing: reset timer fires after the server QUIC
 *   connection enters QUICLY_STATE_CLOSING and before on_h3_destroy runs;
 *   h2o_http3_reset_stream is a no-op (no RESET_STREAM or STOP_SENDING sent)
 *   and connection teardown disposes the stream cleanly.
 * - after_goaway: server initiates graceful shutdown (sends GOAWAY and enters
 *   HALF_CLOSED while QUIC stays connected); timer calls h2o_http3_reset_stream
 *   and still resets the live stream.
 * - sibling_stream_survives: two streams share one HTTP/3 connection; resetting
 *   stream 0 after peer FIN with send in flight leaves stream 4 able to
 *   exchange data and complete cleanly.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include "h2o.h"
#include "h2o/http3_server.h"
#include "picotls.h"
#include "picotls/openssl.h"
#include "quicly.h"
#include "quicly/defaults.h"
#include <openssl/evp.h>
#include <openssl/x509.h>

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
    CASE_PEER_IGNORES_STOP_SENDING,
    CASE_BEFORE_RESPONSE_IDEMPOTENT,
    CASE_RESET_AFTER_PROCEED_REQ_ERROR,
    CASE_RESET_WHILE_QUIC_CLOSING,
    CASE_AFTER_GOAWAY,
    CASE_SIBLING_SURVIVES
};

struct server_stream;

/* Liveness record kept outside req->pool so callbacks can check disposal safely. */
struct stream_liveness {
    int disposed;
};

struct scenario {
    const char *name;
    enum case_kind kind;
    quicly_error_t reset_errnum;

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
    int saw_quic_closing;
    int post_reset_send_ran;
    int stream_ready_for_reset;
    uint32_t server_streams_after_dispose;
    struct server_stream *target_stream;
    struct stream_liveness liveness[2];

    /* client side (primary stream) */
    int primary_status;
    size_t primary_received;
    const char *primary_error;
    int primary_done;
    int primary_head_received;
    int primary_eos_sent;
    quicly_conn_t *client_quic;
    uint64_t client_reset_frames_recv;
    uint64_t client_stop_sending_frames_recv;

    /* client side (sibling stream for CASE_SIBLING_SURVIVES) */
    int sibling_status;
    char sibling_received[16];
    size_t sibling_received_len;
    const char *sibling_error;
    int sibling_done;
    int sibling_head_received;
    int sibling_sent_payload;
};

static h2o_globalconf_t config;
static h2o_context_t ctx;
static h2o_accept_ctx_t accept_ctx;
static h2o_evloop_t *loop;
static struct scenario *current;
static uint8_t flood_buf[FLOOD_PAYLOAD_SIZE];

/* ---- UDP relay (allows blackholing client->server packets) ---- */

static struct {
    int client_fd;
    int server_fd;
    h2o_socket_t *client_sock;
    h2o_socket_t *server_sock;
    struct sockaddr_in server_addr;
    struct sockaddr_in client_addr;
    int have_client_addr;
    int drop_client_to_server;
    uint64_t dropped_c2s_packets;
} udp_relay;

static int open_udp_loopback(uint16_t *port_out, int pktinfo)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(fd >= 0);
    int flags = fcntl(fd, F_GETFL, 0);
    CHECK(flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0);
#ifdef IP_PKTINFO
    if (pktinfo) {
        int on = 1;
        CHECK(setsockopt(fd, IPPROTO_IP, IP_PKTINFO, &on, sizeof(on)) == 0);
    }
#else
    (void)pktinfo;
#endif
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    CHECK(bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    socklen_t len = sizeof(addr);
    CHECK(getsockname(fd, (struct sockaddr *)&addr, &len) == 0);
    *port_out = ntohs(addr.sin_port);
    return fd;
}

static void udp_relay_on_client_read(h2o_socket_t *sock, const char *err)
{
    (void)sock;
    if (err != NULL)
        return;
    uint8_t buf[65536];
    for (;;) {
        struct sockaddr_in from;
        socklen_t fromlen = sizeof(from);
        ssize_t n = recvfrom(udp_relay.client_fd, buf, sizeof(buf), 0, (struct sockaddr *)&from, &fromlen);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                break;
            return;
        }
        udp_relay.client_addr = from;
        udp_relay.have_client_addr = 1;
        if (udp_relay.drop_client_to_server) {
            ++udp_relay.dropped_c2s_packets;
            continue;
        }
        (void)sendto(udp_relay.server_fd, buf, (size_t)n, 0, (struct sockaddr *)&udp_relay.server_addr,
                     sizeof(udp_relay.server_addr));
    }
}

static void udp_relay_on_server_read(h2o_socket_t *sock, const char *err)
{
    (void)sock;
    if (err != NULL)
        return;
    uint8_t buf[65536];
    for (;;) {
        ssize_t n = recvfrom(udp_relay.server_fd, buf, sizeof(buf), 0, NULL, NULL);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                break;
            return;
        }
        if (udp_relay.have_client_addr) {
            (void)sendto(udp_relay.client_fd, buf, (size_t)n, 0, (struct sockaddr *)&udp_relay.client_addr,
                         sizeof(udp_relay.client_addr));
        }
    }
}

/* ---- server ---- */

static h2o_http3_server_ctx_t h3_server_ctx;
static ptls_context_t server_ptls_ctx;
static ptls_openssl_sign_certificate_t server_sign_cert;
static quicly_context_t server_quicly_ctx;
static quicly_cid_plaintext_t server_next_cid;
static quicly_conn_t *last_server_quic_conn;
static h2o_quic_conn_t *last_server_h2o_quic_conn;

static int server_on_client_hello(ptls_on_client_hello_t *self, ptls_t *tls, ptls_on_client_hello_parameters_t *params)
{
    (void)self;
    for (size_t i = 0; i < params->negotiated_protocols.count; ++i) {
        ptls_iovec_t p = params->negotiated_protocols.list[i];
        if (p.len == 2 && memcmp(p.base, "h3", 2) == 0) {
            ptls_set_negotiated_protocol(tls, "h3", 2);
            return 0;
        }
    }
    return 0;
}

static ptls_on_client_hello_t server_client_hello_cb = {server_on_client_hello};

static const ptls_key_exchange_algorithm_t *h3_key_exchanges[] = {
#if PTLS_OPENSSL_HAVE_X25519
    &ptls_openssl_x25519,
#endif
    &ptls_openssl_secp256r1,
    NULL};

static h2o_quic_conn_t *on_h3_server_accept(h2o_quic_ctx_t *qctx, quicly_address_t *destaddr, quicly_address_t *srcaddr,
                                            quicly_decoded_packet_t *packet)
{
    h2o_http3_server_ctx_t *sctx = H2O_STRUCT_FROM_MEMBER(h2o_http3_server_ctx_t, super, qctx);
    h2o_http3_conn_t *conn = h2o_http3_server_accept(sctx, destaddr, srcaddr, packet, NULL, &H2O_HTTP3_CONN_CALLBACKS);
    if (conn == NULL || conn == &h2o_http3_accept_conn_closed || &conn->super == &h2o_quic_accept_conn_decryption_failed)
        return NULL;
    last_server_quic_conn = conn->super.quic;
    last_server_h2o_quic_conn = &conn->super;
    return &conn->super;
}

static void init_server_tls(ptls_context_t *ptls, ptls_openssl_sign_certificate_t *sign_cert)
{
    EVP_PKEY *key = EVP_PKEY_new();
    EC_KEY *ec = EC_KEY_new_by_curve_name(NID_X9_62_prime256v1);
    CHECK(ec != NULL && EC_KEY_generate_key(ec) == 1 && EVP_PKEY_assign_EC_KEY(key, ec) == 1);
    X509 *cert = X509_new();
    CHECK(cert != NULL && X509_set_version(cert, 2) == 1);
    ASN1_INTEGER_set(X509_get_serialNumber(cert), 1);
    X509_gmtime_adj(X509_getm_notBefore(cert), -3600);
    X509_gmtime_adj(X509_getm_notAfter(cert), 3600);
    X509_NAME *name = X509_get_subject_name(cert);
    CHECK(X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, (const unsigned char *)"127.0.0.1", -1, -1, 0) == 1);
    CHECK(X509_set_issuer_name(cert, name) == 1);
    CHECK(X509_set_pubkey(cert, key) == 1);
    CHECK(X509_sign(cert, key, EVP_sha256()) != 0);

    *ptls = (ptls_context_t){
        .random_bytes = ptls_openssl_random_bytes,
        .get_time = &ptls_get_time,
        .key_exchanges = h3_key_exchanges,
        .cipher_suites = ptls_openssl_cipher_suites,
        .on_client_hello = &server_client_hello_cb,
    };
    CHECK(ptls_openssl_load_certificates(ptls, cert, NULL) == 0);
    CHECK(ptls_openssl_init_sign_certificate(sign_cert, key) == 0);
    ptls->sign_certificate = &sign_cert->super;

    X509_free(cert);
    EVP_PKEY_free(key);
}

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

    if (s->sc->kind == CASE_RESET_WHILE_QUIC_CLOSING) {
        CHECK(last_server_quic_conn != NULL);
        CHECK(quicly_get_state(last_server_quic_conn) >= QUICLY_STATE_CLOSING);
        s->sc->saw_quic_closing = 1;
        s->sc->reset_ran = 1;
        h2o_http3_reset_stream(s->req, s->sc->reset_errnum);
        /* Reset must be a no-op once the QUIC connection entered CLOSING. */
        CHECK(!s->live->disposed);
        CHECK(s->req->write_req.cb != NULL);
        CHECK(s->req->proceed_req != NULL);
        return;
    }

    if (s->sc->kind == CASE_PEER_IGNORES_STOP_SENDING || s->sc->kind == CASE_RESET_AFTER_PROCEED_REQ_ERROR)
        udp_relay.drop_client_to_server = 1;

    if (s->sc->kind == CASE_RESET_AFTER_PROCEED_REQ_ERROR) {
        CHECK(s->req->proceed_req != NULL);
        /* Enter CLOSE_WAIT via H2O's generator error path, which does not schedule request disposal. */
        s->req->proceed_req(s->req, "simulated body error");
        CHECK(!s->live->disposed);
    }

    s->sc->reset_ran = 1;
    s->sc->saw_null_proceed_req = (s->req->proceed_req == NULL);
    s->sc->saw_send_in_flight = s->send_in_flight;
    h2o_http3_reset_stream(s->req, s->sc->reset_errnum);
    CHECK(!s->live->disposed);

    if (s->sc->kind == CASE_BEFORE_RESPONSE_IDEMPOTENT) {
        /* Second call on the same stream must be an idempotent no-op. */
        h2o_http3_reset_stream(s->req, s->sc->reset_errnum);
        return;
    }

    /* A follow-up send after reset must be ignored (no assert, nothing emitted on the wire). */
    static h2o_iovec_t extra = {H2O_STRLIT("must-be-ignored")};
    h2o_send(s->req, &extra, 1, H2O_SEND_STATE_IN_PROGRESS);
    s->sc->post_reset_send_ran = 1;
}

static void sibling_pump(struct server_stream *s);

static void on_proceed_timer(h2o_timer_t *timer)
{
    struct server_stream *s = H2O_STRUCT_FROM_MEMBER(struct server_stream, proceed_timer, timer);
    if (s->live->disposed) {
        ++s->sc->callbacks_after_dispose;
        return;
    }
    if (s->req->proceed_req != NULL)
        s->req->proceed_req(s->req, NULL);
    if (s->is_sibling) {
        sibling_pump(s);
        return;
    }
    if (s->eos_received && s->req->proceed_req == NULL) {
        if ((s->sc->kind == CASE_AFTER_EOS_IDLE || s->sc->kind == CASE_AFTER_EOS_INFLIGHT ||
             s->sc->kind == CASE_SIBLING_SURVIVES) &&
            !s->sc->reset_ran && !h2o_timer_is_linked(&s->reset_timer)) {
            h2o_timer_link(loop, 0, &s->reset_timer);
        }
    }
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
    } else if (s->eos_received && s->req->proceed_req == NULL && s->payload_sent) {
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
        if (sc->kind == CASE_OPEN_INFLIGHT || sc->kind == CASE_AFTER_EOS_INFLIGHT ||
            sc->kind == CASE_PEER_IGNORES_STOP_SENDING || sc->kind == CASE_SIBLING_SURVIVES) {
            h2o_iovec_t vec = h2o_iovec_init(flood_buf, FLOOD_PAYLOAD_SIZE);
            s->send_in_flight = 1;
            h2o_send(s->req, &vec, 1, H2O_SEND_STATE_IN_PROGRESS);
        } else if (sc->kind == CASE_AFTER_EOS_IDLE || sc->kind == CASE_AFTER_GOAWAY || sc->kind == CASE_RESET_WHILE_QUIC_CLOSING) {
            sc->stream_ready_for_reset = 1;
        }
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
        if (is_end_stream)
            s->eos_received = 1;
        if (s->req->proceed_req != NULL)
            h2o_timer_link(loop, 0, &s->proceed_timer);
        sibling_pump(s);
        --sc->callback_depth;
        return 0;
    }

    if (sc->kind == CASE_RESET_AFTER_PROCEED_REQ_ERROR && s->req->entity.len > 0) {
        if (!sc->reset_ran && !h2o_timer_is_linked(&s->reset_timer))
            h2o_timer_link(loop, 0, &s->reset_timer);
        --sc->callback_depth;
        return 0;
    }

    if (is_end_stream)
        s->eos_received = 1;
    if (s->req->proceed_req != NULL)
        h2o_timer_link(loop, 0, &s->proceed_timer);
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
        /* Arm reset timer from on_req; never call h2o_http3_reset_stream inside the callback. */
        h2o_timer_link(loop, 0, &s->reset_timer);
        --sc->callback_depth;
        return 0;
    }

    CHECK(req->proceed_req != NULL);
    req->write_req.cb = on_write_req;
    req->write_req.ctx = s;
    on_write_req(s, 0);

    req->res.status = 200;
    h2o_start_response(req, &s->super);
    s->send_in_flight = 1;
    h2o_send(req, NULL, 0, H2O_SEND_STATE_IN_PROGRESS);
    --sc->callback_depth;
    return 0;
}

/* ---- client ---- */

struct client_stream {
    int is_sibling;
    int hold_body_reads;
    h2o_url_t url;
    h2o_httpclient_t *client;
};

static quicly_error_t on_client_stream_open(quicly_stream_open_t *self, quicly_stream_t *qs)
{
    (void)self;
    if (!quicly_stream_is_unidirectional(qs->stream_id) && current != NULL)
        current->client_quic = qs->conn;
    return h2o_httpclient_http3_on_stream_open.cb(&h2o_httpclient_http3_on_stream_open, qs);
}

static quicly_stream_open_t client_stream_open = {on_client_stream_open};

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
    } else {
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
    last_server_quic_conn = NULL;
    last_server_h2o_quic_conn = NULL;
    udp_relay.drop_client_to_server = 0;
    udp_relay.dropped_c2s_packets = 0;
    udp_relay.have_client_addr = 0;

    char reset_url_str[64], echo_url_str[64];
    snprintf(reset_url_str, sizeof(reset_url_str), "https://127.0.0.1:%u/reset", relay_port);
    snprintf(echo_url_str, sizeof(echo_url_str), "https://127.0.0.1:%u/echo", relay_port);

    h2o_mem_pool_t pool;
    h2o_mem_init_pool(&pool);

    struct client_stream primary = {
        .is_sibling = 0,
        .hold_body_reads = (sc->kind == CASE_OPEN_INFLIGHT || sc->kind == CASE_AFTER_EOS_INFLIGHT ||
                            sc->kind == CASE_PEER_IGNORES_STOP_SENDING || sc->kind == CASE_SIBLING_SURVIVES),
    };
    struct client_stream sibling = {.is_sibling = 1, .hold_body_reads = 0};
    CHECK(h2o_url_parse(&pool, reset_url_str, SIZE_MAX, &primary.url) == 0);
    CHECK(h2o_url_parse(&pool, echo_url_str, SIZE_MAX, &sibling.url) == 0);

    h2o_http3client_ctx_t h3client = {0};
    h3client.tls = (ptls_context_t){
        .random_bytes = ptls_openssl_random_bytes,
        .get_time = &ptls_get_time,
        .key_exchanges = h3_key_exchanges,
        .cipher_suites = ptls_openssl_cipher_suites,
    };
    h3client.qpack.encoder_table_capacity = 4096;
    h3client.max_frame_payload_size = 16384;
    h3client.max_concurrent_streams = 100;
    quicly_amend_ptls_context(&h3client.tls);
    h3client.quic = quicly_spec_context;
    h3client.quic.transport_params.max_streams_uni = 10;
    h3client.quic.transport_params.max_stream_data.uni = h2o_http3_calc_min_flow_control_size(H2O_MAX_REQLEN);
    h3client.quic.transport_params.max_stream_data.bidi_local = CLIENT_STREAM_WINDOW;
    h3client.quic.tls = &h3client.tls;
    uint8_t cid_key[PTLS_SHA256_DIGEST_SIZE];
    ptls_openssl_random_bytes(cid_key, sizeof(cid_key));
    h3client.quic.cid_encryptor = quicly_new_default_cid_encryptor(
        &ptls_openssl_quiclb, &ptls_openssl_aes128ecb, &ptls_openssl_sha256, ptls_iovec_init(cid_key, sizeof(cid_key)));
    CHECK(h3client.quic.cid_encryptor != NULL);
    h3client.quic.stream_open = &client_stream_open;
    h3client.quic.receive_datagram_frame = &h2o_httpclient_http3_on_receive_datagram_frame;

    quicly_cid_plaintext_t client_next_cid = {0};
    h2o_socket_t *client_udp = h2o_quic_create_client_socket(loop, AF_INET);
    CHECK(client_udp != NULL);
    h2o_quic_init_context(&h3client.h3, loop, client_udp, NULL, &h3client.quic, &client_next_cid, NULL,
                          h2o_httpclient_http3_notify_connection_update, 0, NULL);

    h2o_socketpool_t sockpool;
    h2o_socketpool_target_t *target = h2o_socketpool_create_target(&primary.url, NULL);
    h2o_socketpool_init_specific(&sockpool, SIZE_MAX, &target, 1, NULL);
    h2o_socketpool_set_timeout(&sockpool, 5000);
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
        .upgrade_follows_selector = 1,
        .protocol_selector = {.ratio = {.http3 = 100}},
        .http3 = &h3client,
    };

    h2o_httpclient_t *hc1 = NULL, *hc2 = NULL;
    h2o_httpclient_connect(&hc1, &pool, &primary, &client_ctx, &connpool, &primary.url, "websocket", on_connect);
    int sibling_opened = 0;

    uint64_t start = h2o_now(loop);
    int completed = 0;
    int body_chunk_sent = 0;
    int quic_close_triggered = 0;
    uint64_t goaway_sent_at = 0;
    while (h2o_now(loop) - start < SCENARIO_DEADLINE_MS) {
        h2o_evloop_run(loop, 10);

        if (sc->kind == CASE_SIBLING_SURVIVES && !sibling_opened && sc->primary_head_received) {
            sibling_opened = 1;
            h2o_httpclient_connect(&hc2, &pool, &sibling, &client_ctx, &connpool, &sibling.url, "websocket", on_connect);
        }

        if ((sc->kind == CASE_OPEN_INFLIGHT || sc->kind == CASE_PEER_IGNORES_STOP_SENDING) &&
            sc->primary_received >= CLIENT_STREAM_WINDOW - 64 && !sc->reset_ran && sc->target_stream != NULL &&
            !h2o_timer_is_linked(&sc->target_stream->reset_timer)) {
            h2o_timer_link(loop, 0, &sc->target_stream->reset_timer);
        }

        if (sc->kind == CASE_RESET_AFTER_PROCEED_REQ_ERROR && sc->primary_head_received && !body_chunk_sent &&
            primary.client != NULL) {
            body_chunk_sent = 1;
            CHECK(primary.client->write_req(primary.client, h2o_iovec_init(H2O_STRLIT("ping")), 0) == 0);
        }

        if (sc->kind == CASE_RESET_WHILE_QUIC_CLOSING && sc->primary_head_received && sc->stream_ready_for_reset &&
            !quic_close_triggered && sc->target_stream != NULL) {
            quic_close_triggered = 1;
            /* Arm reset timer, then start closing the server QUIC connection so the timer runs in QUICLY_STATE_CLOSING. */
            CHECK(last_server_h2o_quic_conn != NULL);
            h2o_timer_link(loop, 0, &sc->target_stream->reset_timer);
            h2o_quic_close_connection(last_server_h2o_quic_conn, 0, "closing");
            CHECK(last_server_quic_conn != NULL);
            CHECK(quicly_get_state(last_server_quic_conn) >= QUICLY_STATE_CLOSING);
        }

        if (sc->kind == CASE_AFTER_GOAWAY && sc->primary_head_received && sc->stream_ready_for_reset && sc->target_stream != NULL) {
            if (goaway_sent_at == 0) {
                goaway_sent_at = h2o_now(loop);
                sc->target_stream->req->conn->callbacks->close_idle_connection(sc->target_stream->req->conn);
            } else if (h2o_now(loop) - goaway_sent_at >= 1100 && !sc->reset_ran &&
                       !h2o_timer_is_linked(&sc->target_stream->reset_timer)) {
                /* Wait past H2O's 1s graceful_shutdown_resend_goaway timer so conn->h3.state is HALF_CLOSED while QUIC is open. */
                h2o_timer_link(loop, 0, &sc->target_stream->reset_timer);
            }
        }

        if (sc->kind == CASE_AFTER_EOS_IDLE && sc->primary_head_received && sc->stream_ready_for_reset && !sc->primary_eos_sent &&
            primary.client != NULL) {
            sc->primary_eos_sent = 1;
            CHECK(primary.client->write_req(primary.client, h2o_iovec_init(NULL, 0), 1) == 0);
        }

        if ((sc->kind == CASE_AFTER_EOS_INFLIGHT || (sc->kind == CASE_SIBLING_SURVIVES && sc->sibling_head_received)) &&
            sc->primary_received >= CLIENT_STREAM_WINDOW - 64 && !sc->primary_eos_sent && primary.client != NULL) {
            sc->primary_eos_sent = 1;
            CHECK(primary.client->write_req(primary.client, h2o_iovec_init(NULL, 0), 1) == 0);
        }

        if (sc->kind == CASE_SIBLING_SURVIVES && sc->primary_done && sc->cleanup_calls >= 1 && !sc->sibling_sent_payload &&
            sibling.client != NULL) {
            sc->sibling_sent_payload = 1;
            CHECK(sibling.client->write_req(sibling.client, h2o_iovec_init(H2O_STRLIT("ping")), 0) == 0);
        }

        if (sc->client_quic != NULL && h2o_quic_num_connections(&h3client.h3) != 0) {
            quicly_stats_t stats;
            if (quicly_get_stats(sc->client_quic, &stats) == 0) {
                sc->client_reset_frames_recv = stats.num_frames_received.reset_stream;
                sc->client_stop_sending_frames_recv = stats.num_frames_received.stop_sending;
            }
        }

        if (sc->kind == CASE_RESET_WHILE_QUIC_CLOSING) {
            if (h2o_quic_num_connections(&h3_server_ctx.super) == 0 && h2o_quic_num_connections(&h3client.h3) == 0 &&
                sc->active_streams == 0 && sc->cleanup_calls == 1) {
                completed = 1;
                break;
            }
        } else if (sc->kind == CASE_SIBLING_SURVIVES) {
            if (sc->primary_done && sc->sibling_done && sc->active_streams == 0 && sc->cleanup_calls == 2 &&
                sc->client_reset_frames_recv >= 1) {
                completed = 1;
                break;
            }
        } else {
            if (sc->primary_done && sc->active_streams == 0 && sc->cleanup_calls == 1 && sc->client_reset_frames_recv >= 1) {
                completed = 1;
                break;
            }
        }
    }

    /* Assert completion and pre-teardown server cleanup before restoring forwarding or closing any connection. */
    CHECK(completed == 1);
    if (sc->kind == CASE_PEER_IGNORES_STOP_SENDING || sc->kind == CASE_RESET_AFTER_PROCEED_REQ_ERROR) {
        CHECK(udp_relay.drop_client_to_server == 1);
        CHECK(sc->dispose_calls == 1 && sc->cleanup_calls == 1 && sc->active_streams == 0);
        CHECK(sc->dispose_before_cleanup == 1);
        CHECK(last_server_quic_conn != NULL);
        sc->server_streams_after_dispose = quicly_num_streams_by_group(last_server_quic_conn, 0, 0);
        CHECK(sc->server_streams_after_dispose >= 1);
    }

    if (primary.client != NULL)
        primary.client->cancel(primary.client);
    if (sibling.client != NULL)
        sibling.client->cancel(sibling.client);

    /* Restore relay forwarding before tearing down connections so client CONNECTION_CLOSE closes server cleanly. */
    udp_relay.drop_client_to_server = 0;
    h2o_quic_close_all_connections(&h3client.h3);
    uint64_t drain_start = h2o_now(loop);
    while ((h2o_quic_num_connections(&h3client.h3) != 0 || h2o_quic_num_connections(&h3_server_ctx.super) != 0) &&
           h2o_now(loop) - drain_start < SCENARIO_DEADLINE_MS)
        h2o_evloop_run(loop, 5);
    CHECK(h2o_quic_num_connections(&h3client.h3) == 0);
    CHECK(h2o_quic_num_connections(&h3_server_ctx.super) == 0);

    h2o_quic_dispose_context(&h3client.h3);
    quicly_free_default_cid_encryptor(h3client.quic.cid_encryptor);
    h2o_socketpool_unregister_loop(&sockpool, loop);
    h2o_socketpool_dispose(&sockpool);
    h2o_mem_clear_pool(&pool);
}

static void report(const struct scenario *sc)
{
    printf("%s: requests=%d null_proceed=%d inflight=%d quic_closing=%d post_send=%d reset_recv=%llu stop_sending_recv=%llu "
           "server_streams_after_dispose=%u dropped_c2s=%llu primary_done=%d primary_err=%s stop=%d dispose=%d cleanup=%d "
           "order=%d after_dispose=%d sibling_done=%d sibling_recv=%.*s\n",
           sc->name, sc->requests, sc->saw_null_proceed_req, sc->saw_send_in_flight, sc->saw_quic_closing,
           sc->post_reset_send_ran, (unsigned long long)sc->client_reset_frames_recv,
           (unsigned long long)sc->client_stop_sending_frames_recv, sc->server_streams_after_dispose,
           (unsigned long long)udp_relay.dropped_c2s_packets, sc->primary_done,
           sc->primary_error != NULL ? sc->primary_error : "none", sc->stop_calls, sc->dispose_calls, sc->cleanup_calls,
           sc->dispose_before_cleanup, sc->callbacks_after_dispose, sc->sibling_done, (int)sc->sibling_received_len,
           sc->sibling_received);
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
    config.http3.graceful_shutdown_timeout = 0;
    h2o_hostconf_t *hostconf = h2o_config_register_host(&config, h2o_iovec_init(H2O_STRLIT("default")), 65535);
    h2o_pathconf_t *pathconf = h2o_config_register_path(hostconf, "/", 0);
    h2o_handler_t *handler = h2o_create_handler(pathconf, sizeof(*handler));
    handler->on_req = on_req;
    handler->supports_request_streaming = 1;

    loop = h2o_evloop_create();
    h2o_context_init(&ctx, loop, &config);
    accept_ctx = (h2o_accept_ctx_t){.ctx = &ctx, .hosts = config.hosts};

    init_server_tls(&server_ptls_ctx, &server_sign_cert);
    server_quicly_ctx = quicly_spec_context;
    server_quicly_ctx.tls = &server_ptls_ctx;
    server_quicly_ctx.now = &quicly_default_now;
    server_quicly_ctx.crypto_engine = &quicly_default_crypto_engine;
    uint8_t srv_cid_key[32];
    ptls_openssl_random_bytes(srv_cid_key, sizeof(srv_cid_key));
    server_quicly_ctx.cid_encryptor = quicly_new_default_cid_encryptor(
        &ptls_openssl_aes128ecb, &ptls_openssl_aes128ecb, &ptls_openssl_sha256, ptls_iovec_init(srv_cid_key, sizeof(srv_cid_key)));
    CHECK(server_quicly_ctx.cid_encryptor != NULL);
    quicly_amend_ptls_context(&server_ptls_ctx);
    h2o_http3_server_amend_quicly_context(&config, &server_quicly_ctx);

    uint16_t server_port, relay_port, relay_srv_port;
    int server_udp_fd = open_udp_loopback(&server_port, 1);
    h2o_socket_t *server_udp = h2o_evloop_socket_create(loop, server_udp_fd, H2O_SOCKET_FLAG_DONT_READ);
    h3_server_ctx.accept_ctx = &accept_ctx;
    h3_server_ctx.qpack = (h2o_http3_qpack_context_t){.encoder_table_capacity = 4096, .decoder_table_capacity = 4096};
    h2o_http3_server_init_context(&ctx, &h3_server_ctx.super, loop, server_udp, NULL, &server_quicly_ctx, &server_next_cid,
                                  on_h3_server_accept, NULL, 0);

    udp_relay.client_fd = open_udp_loopback(&relay_port, 0);
    udp_relay.server_fd = open_udp_loopback(&relay_srv_port, 0);
    udp_relay.server_addr =
        (struct sockaddr_in){.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK), .sin_port = htons(server_port)};
    udp_relay.client_sock = h2o_evloop_socket_create(loop, udp_relay.client_fd, H2O_SOCKET_FLAG_DONT_READ);
    udp_relay.server_sock = h2o_evloop_socket_create(loop, udp_relay.server_fd, H2O_SOCKET_FLAG_DONT_READ);
    h2o_socket_read_start(udp_relay.client_sock, udp_relay_on_client_read);
    h2o_socket_read_start(udp_relay.server_sock, udp_relay_on_server_read);

    /* 1. Peer open, send in flight, follow-up h2o_send ignored, client observes RESET_STREAM */
    if (should_run(argc, argv, "open_inflight")) {
        struct scenario open_inflight = {
            .name = "open_inflight",
            .kind = CASE_OPEN_INFLIGHT,
            .reset_errnum = H2O_HTTP3_ERROR_REQUEST_CANCELLED,
        };
        run_scenario(&open_inflight, relay_port);
        report(&open_inflight);
        CHECK(open_inflight.reset_ran == 1);
        CHECK(open_inflight.saw_null_proceed_req == 0);
        CHECK(open_inflight.saw_send_in_flight == 1);
        CHECK(open_inflight.post_reset_send_ran == 1);
        CHECK(open_inflight.client_reset_frames_recv >= 1);
        CHECK(open_inflight.client_stop_sending_frames_recv >= 1);
        CHECK(open_inflight.primary_done == 1 && open_inflight.primary_error != NULL);
        CHECK(open_inflight.stop_calls == 1);
        CHECK(open_inflight.dispose_calls == 1 && open_inflight.cleanup_calls == 1);
        CHECK(open_inflight.dispose_before_cleanup == 1 && open_inflight.callbacks_after_dispose == 0);
    }

    /* 2. After peer FIN, no send in flight */
    if (should_run(argc, argv, "after_eos_idle")) {
        struct scenario after_eos_idle = {
            .name = "after_eos_idle",
            .kind = CASE_AFTER_EOS_IDLE,
            .reset_errnum = H2O_HTTP3_ERROR_INTERNAL,
        };
        run_scenario(&after_eos_idle, relay_port);
        report(&after_eos_idle);
        CHECK(after_eos_idle.reset_ran == 1);
        CHECK(after_eos_idle.saw_null_proceed_req == 1);
        CHECK(after_eos_idle.saw_send_in_flight == 0);
        CHECK(after_eos_idle.post_reset_send_ran == 1);
        CHECK(after_eos_idle.client_reset_frames_recv >= 1);
        CHECK(after_eos_idle.primary_done == 1 && after_eos_idle.primary_error != NULL);
        CHECK(after_eos_idle.stop_calls == 1);
        CHECK(after_eos_idle.dispose_calls == 1 && after_eos_idle.cleanup_calls == 1);
        CHECK(after_eos_idle.dispose_before_cleanup == 1 && after_eos_idle.callbacks_after_dispose == 0);
    }

    /* 3. After peer FIN with send in flight */
    if (should_run(argc, argv, "after_eos_inflight")) {
        struct scenario after_eos_inflight = {
            .name = "after_eos_inflight",
            .kind = CASE_AFTER_EOS_INFLIGHT,
            .reset_errnum = H2O_HTTP3_ERROR_REQUEST_CANCELLED,
        };
        run_scenario(&after_eos_inflight, relay_port);
        report(&after_eos_inflight);
        CHECK(after_eos_inflight.reset_ran == 1);
        CHECK(after_eos_inflight.saw_null_proceed_req == 1);
        CHECK(after_eos_inflight.saw_send_in_flight == 1);
        CHECK(after_eos_inflight.post_reset_send_ran == 1);
        CHECK(after_eos_inflight.client_reset_frames_recv >= 1);
        CHECK(after_eos_inflight.primary_done == 1 && after_eos_inflight.primary_error != NULL);
        CHECK(after_eos_inflight.stop_calls == 1);
        CHECK(after_eos_inflight.dispose_calls == 1 && after_eos_inflight.cleanup_calls == 1);
        CHECK(after_eos_inflight.dispose_before_cleanup == 1 && after_eos_inflight.callbacks_after_dispose == 0);
    }

    /* 4. Peer never answers STOP_SENDING: server request still disposes before teardown */
    if (should_run(argc, argv, "peer_ignores_stop_sending")) {
        struct scenario peer_ignores = {
            .name = "peer_ignores_stop_sending",
            .kind = CASE_PEER_IGNORES_STOP_SENDING,
            .reset_errnum = H2O_HTTP3_ERROR_REQUEST_CANCELLED,
        };
        run_scenario(&peer_ignores, relay_port);
        report(&peer_ignores);
        CHECK(peer_ignores.reset_ran == 1);
        CHECK(peer_ignores.saw_null_proceed_req == 0);
        CHECK(peer_ignores.saw_send_in_flight == 1);
        CHECK(peer_ignores.post_reset_send_ran == 1);
        /* Transport stream is still open on the server after request disposal completed because peer packets were dropped. */
        CHECK(peer_ignores.server_streams_after_dispose >= 1);
        CHECK(peer_ignores.client_reset_frames_recv >= 1);
        CHECK(peer_ignores.primary_done == 1 && peer_ignores.primary_error != NULL);
        CHECK(peer_ignores.stop_calls == 1);
        CHECK(peer_ignores.dispose_calls == 1 && peer_ignores.cleanup_calls == 1);
        CHECK(peer_ignores.dispose_before_cleanup == 1 && peer_ignores.callbacks_after_dispose == 0);
    }

    /* 5. Before h2o_start_response, armed by on_req, called twice (idempotent) */
    if (should_run(argc, argv, "before_response_idempotent")) {
        struct scenario before_resp = {
            .name = "before_response_idempotent",
            .kind = CASE_BEFORE_RESPONSE_IDEMPOTENT,
            .reset_errnum = H2O_HTTP3_ERROR_REQUEST_REJECTED,
        };
        run_scenario(&before_resp, relay_port);
        report(&before_resp);
        CHECK(before_resp.reset_ran == 1);
        CHECK(before_resp.client_reset_frames_recv >= 1);
        CHECK(before_resp.primary_done == 1 && before_resp.primary_error != NULL);
        CHECK(before_resp.stop_calls == 0);
        CHECK(before_resp.dispose_calls == 1 && before_resp.cleanup_calls == 1);
        CHECK(before_resp.dispose_before_cleanup == 1 && before_resp.callbacks_after_dispose == 0);
    }

    /* 6. Stream already in CLOSE_WAIT from proceed_req(req, err) still disposes before teardown on public reset */
    if (should_run(argc, argv, "reset_after_proceed_req_error")) {
        struct scenario after_proceed_err = {
            .name = "reset_after_proceed_req_error",
            .kind = CASE_RESET_AFTER_PROCEED_REQ_ERROR,
            .reset_errnum = H2O_HTTP3_ERROR_REQUEST_CANCELLED,
        };
        run_scenario(&after_proceed_err, relay_port);
        report(&after_proceed_err);
        CHECK(after_proceed_err.reset_ran == 1);
        CHECK(after_proceed_err.post_reset_send_ran == 1);
        CHECK(after_proceed_err.server_streams_after_dispose >= 1);
        CHECK(after_proceed_err.client_reset_frames_recv >= 1);
        CHECK(after_proceed_err.primary_done == 1 && after_proceed_err.primary_error != NULL);
        CHECK(after_proceed_err.stop_calls == 1);
        CHECK(after_proceed_err.dispose_calls == 1 && after_proceed_err.cleanup_calls == 1);
        CHECK(after_proceed_err.dispose_before_cleanup == 1 && after_proceed_err.callbacks_after_dispose == 0);
    }

    /* 7. Reset timer firing after QUIC connection started closing is a no-op */
    if (should_run(argc, argv, "reset_while_quic_closing")) {
        struct scenario quic_closing = {
            .name = "reset_while_quic_closing",
            .kind = CASE_RESET_WHILE_QUIC_CLOSING,
            .reset_errnum = H2O_HTTP3_ERROR_REQUEST_CANCELLED,
        };
        run_scenario(&quic_closing, relay_port);
        report(&quic_closing);
        CHECK(quic_closing.reset_ran == 1);
        CHECK(quic_closing.saw_quic_closing == 1);
        CHECK(quic_closing.client_reset_frames_recv == 0);
        CHECK(quic_closing.client_stop_sending_frames_recv == 0);
        CHECK(quic_closing.stop_calls == 1);
        CHECK(quic_closing.dispose_calls == 1 && quic_closing.cleanup_calls == 1);
        CHECK(quic_closing.dispose_before_cleanup == 1 && quic_closing.callbacks_after_dispose == 0);
    }

    /* 8. Live stream reset after connection sent GOAWAY (HALF_CLOSED, QUIC still connected) */
    if (should_run(argc, argv, "after_goaway")) {
        struct scenario after_goaway = {
            .name = "after_goaway",
            .kind = CASE_AFTER_GOAWAY,
            .reset_errnum = H2O_HTTP3_ERROR_REQUEST_CANCELLED,
        };
        run_scenario(&after_goaway, relay_port);
        report(&after_goaway);
        CHECK(after_goaway.reset_ran == 1);
        CHECK(after_goaway.post_reset_send_ran == 1);
        CHECK(after_goaway.client_reset_frames_recv >= 1);
        CHECK(after_goaway.primary_done == 1 && after_goaway.primary_error != NULL);
        CHECK(after_goaway.stop_calls == 1);
        CHECK(after_goaway.dispose_calls == 1 && after_goaway.cleanup_calls == 1);
        CHECK(after_goaway.dispose_before_cleanup == 1 && after_goaway.callbacks_after_dispose == 0);
    }

    /* 9. Sibling stream on the same HTTP/3 connection survives reset of stream 0 */
    if (should_run(argc, argv, "sibling_stream_survives")) {
        struct scenario sibling = {
            .name = "sibling_stream_survives",
            .kind = CASE_SIBLING_SURVIVES,
            .reset_errnum = H2O_HTTP3_ERROR_REQUEST_CANCELLED,
        };
        run_scenario(&sibling, relay_port);
        report(&sibling);
        CHECK(sibling.reset_ran == 1);
        CHECK(sibling.saw_null_proceed_req == 1);
        CHECK(sibling.saw_send_in_flight == 1);
        CHECK(sibling.post_reset_send_ran == 1);
        CHECK(sibling.client_reset_frames_recv >= 1);
        CHECK(sibling.primary_done == 1 && sibling.primary_error != NULL);
        CHECK(sibling.sibling_done == 1 && sibling.sibling_status == 200 && sibling.sibling_error == NULL);
        CHECK(sibling.sibling_received_len == 4 && memcmp(sibling.sibling_received, "pong", 4) == 0);
        CHECK(sibling.stop_calls == 1);
        CHECK(sibling.dispose_calls == 2 && sibling.cleanup_calls == 2);
        CHECK(sibling.dispose_before_cleanup == 2 && sibling.callbacks_after_dispose == 0);
    }

    h2o_socket_read_stop(udp_relay.client_sock);
    h2o_socket_close(udp_relay.client_sock);
    h2o_socket_read_stop(udp_relay.server_sock);
    h2o_socket_close(udp_relay.server_sock);
    h2o_quic_dispose_context(&h3_server_ctx.super);
    quicly_free_default_cid_encryptor(server_quicly_ctx.cid_encryptor);
    ptls_openssl_dispose_sign_certificate(&server_sign_cert);
    for (size_t i = 0; i < server_ptls_ctx.certificates.count; ++i)
        free(server_ptls_ctx.certificates.list[i].base);
    free(server_ptls_ctx.certificates.list);
    h2o_context_dispose(&ctx);
    h2o_evloop_destroy(loop);
    h2o_config_dispose(&config);
    printf("http3_reset_stream: all cases passed\n");
    return 0;
}
