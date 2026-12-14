/*
 * Checks patches/h2o-http2-tunnel-idle-timeout.patch and
 * patches/h2o-httpclient-upgrade-follows-selector.patch with an H2O server and
 * the H2O HTTP client on one event loop, over loopback TCP.
 *
 * The server sets http2.idle_timeout to 1 s. Its handler accepts an extended
 * CONNECT with :protocol websocket as a tunnel. On cleartext, the client sets
 * upgrade_follows_selector, force_cleartext_http2 and an HTTP/2 ratio of 100,
 * so its websocket upgrade goes out as an extended CONNECT. A relay between
 * the client and the cleartext server records when the client gets the GOAWAY
 * frame of the idle timeout.
 *
 * - With h2o_http2_hold_idle_timeout, the silent tunnel lives 3 s, then
 *   carries one byte each way. The client gets the GOAWAY about 1 s after the
 *   tunnel stream ends.
 * - Without the call, the client gets the GOAWAY about 1 s after the silent
 *   tunnel starts.
 * - A client whose only request is a POST whose body waits gets the GOAWAY
 *   after about 1 s.
 * - Over TLS, where ALPN picks the version, the websocket upgrade goes out
 *   over HTTP/1.1 with upgrade_follows_selector 0 and as an extended CONNECT
 *   over HTTP/2 with upgrade_follows_selector 1.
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
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#define IDLE_TIMEOUT_MS 1000
#define SILENT_MS 3000
/* the window around IDLE_TIMEOUT_MS in which the GOAWAY must come */
#define IDLE_MIN_MS 900
#define IDLE_MAX_MS 2000
#define SCENARIO_DEADLINE_MS 10000

#define CHECK(cond)                                                                                                                \
    do {                                                                                                                           \
        if (!(cond)) {                                                                                                             \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #cond);                                             \
            exit(1);                                                                                                               \
        }                                                                                                                          \
    } while (0)

enum scenario_kind { TUNNEL, POST_BODY_WAITS, UPGRADE_HEAD };

struct server_stream;

/* What one scenario asks for and what the server and the client saw. Times are h2o_now() in milliseconds. */
struct scenario {
    const char *name;
    enum scenario_kind kind;
    int hold;
    int follows_selector;

    /* server side */
    int requests;
    int version;
    char method[16];
    char scheme[16];
    char path[32];
    char upgrade[32];
    char server_received[8];
    size_t server_received_len;
    struct server_stream *stream;
    uint64_t stream_ended_at;

    /* client side */
    int status;
    int client_version;
    uint64_t head_at;
    char client_received[8];
    size_t client_received_len;
    const char *client_error;
    int client_sent_byte;
    int client_done;

    /* the relay: its connections and the first GOAWAY frame that the client got */
    int relay_connections;
    uint64_t goaway_at;
    uint32_t goaway_error;
    char goaway_debug[32];

    uint64_t started_at;
    /* the first idle timeout that the server counted, for the report only */
    uint64_t idle_timeout_at;
};

static h2o_globalconf_t config;
static h2o_context_t ctx;
static h2o_accept_ctx_t accept_ctx;
static h2o_accept_ctx_t tls_accept_ctx;
static h2o_evloop_t *loop;
static struct scenario *current;
static h2o_timer_t client_timer;
static h2o_httpclient_t *active_client;
/* the HTTP/2 connections of the client that are not closed */
static int open_h2_conns;

/* ---- server ---- */

struct server_stream {
    h2o_generator_t super;
    h2o_req_t *req;
    h2o_timer_t proceed_timer;
    int can_send;
    int eos_received;
    int byte_sent;
    int final_sent;
};

static void server_send(struct server_stream *s)
{
    if (!s->can_send || s->final_sent)
        return;
    if (s->eos_received) {
        s->can_send = 0;
        s->final_sent = 1;
        h2o_send(s->req, NULL, 0, H2O_SEND_STATE_FINAL);
    } else if (current->server_received_len != 0 && !s->byte_sent) {
        static h2o_iovec_t one = {H2O_STRLIT("s")};
        s->can_send = 0;
        s->byte_sent = 1;
        h2o_send(s->req, &one, 1, H2O_SEND_STATE_IN_PROGRESS);
    }
}

static void on_generator_proceed(h2o_generator_t *generator, h2o_req_t *req)
{
    struct server_stream *s = H2O_STRUCT_FROM_MEMBER(struct server_stream, super, generator);
    (void)req;
    s->can_send = 1;
    server_send(s);
}

static void on_generator_stop(h2o_generator_t *generator, h2o_req_t *req)
{
    (void)generator, (void)req;
}

static void on_proceed_timer(h2o_timer_t *timer)
{
    struct server_stream *s = H2O_STRUCT_FROM_MEMBER(struct server_stream, proceed_timer, timer);
    if (s->req->proceed_req != NULL)
        s->req->proceed_req(s->req, NULL);
}

/* Takes the request body bytes in req->entity and asks for more on the next loop turn. */
static int on_write_req(void *ctx_, int is_end_stream)
{
    struct server_stream *s = ctx_;
    h2o_iovec_t chunk = s->req->entity;
    size_t room = sizeof(current->server_received) - current->server_received_len;
    size_t n = chunk.len < room ? chunk.len : room;
    if (n != 0) {
        memcpy(current->server_received + current->server_received_len, chunk.base, n);
        current->server_received_len += n;
    }
    if (is_end_stream) {
        s->eos_received = 1;
    } else {
        h2o_timer_link(loop, 0, &s->proceed_timer);
    }
    server_send(s);
    return 0;
}

static void on_server_stream_dispose(void *p)
{
    struct server_stream *s = p;
    h2o_timer_unlink(&s->proceed_timer);
    if (current->stream == s) {
        current->stream = NULL;
        current->stream_ended_at = h2o_now(loop);
    }
}

static void copy_iovec(char *dst, size_t size, h2o_iovec_t src)
{
    size_t n = src.len < size - 1 ? src.len : size - 1;
    memcpy(dst, src.base, n);
    dst[n] = '\0';
}

static int on_req(h2o_handler_t *self, h2o_req_t *req)
{
    (void)self;
    struct scenario *sc = current;
    ++sc->requests;
    sc->version = req->version;
    copy_iovec(sc->method, sizeof(sc->method), req->input.method);
    copy_iovec(sc->scheme, sizeof(sc->scheme), req->input.scheme->name);
    copy_iovec(sc->path, sizeof(sc->path), req->input.path);
    if (req->upgrade.base != NULL)
        copy_iovec(sc->upgrade, sizeof(sc->upgrade), req->upgrade);

    if (sc->kind == UPGRADE_HEAD) {
        /* these runs check only what came in */
        h2o_send_error_400(req, "Bad Request", "not tested", 0);
        return 0;
    }

    struct server_stream *s = h2o_mem_alloc_shared(&req->pool, sizeof(*s), on_server_stream_dispose);
    *s = (struct server_stream){.super = {.proceed = on_generator_proceed, .stop = on_generator_stop}, .req = req};
    h2o_timer_init(&s->proceed_timer, on_proceed_timer);
    sc->stream = s;

    CHECK(req->proceed_req != NULL);
    req->write_req.cb = on_write_req;
    req->write_req.ctx = s;
    /* req->entity holds what came before the handler ran; take it now */
    on_write_req(s, 0);

    if (sc->kind == TUNNEL) {
        req->res.status = 200;
        h2o_start_response(req, &s->super);
        h2o_send(req, NULL, 0, H2O_SEND_STATE_IN_PROGRESS);
        if (sc->hold)
            h2o_http2_hold_idle_timeout(req);
    }
    /* POST_BODY_WAITS: no response, the body waits */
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

/* A server SSL_CTX with a new self-signed certificate for CN 127.0.0.1, offering h2 and http/1.1 by ALPN. */
static SSL_CTX *create_server_ssl_ctx(void)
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

    SSL_CTX *ssl_ctx = SSL_CTX_new(TLS_server_method());
    CHECK(ssl_ctx != NULL);
    CHECK(SSL_CTX_use_certificate(ssl_ctx, cert) == 1);
    CHECK(SSL_CTX_use_PrivateKey(ssl_ctx, key) == 1);
    h2o_ssl_register_alpn_protocols(ssl_ctx, h2o_http2_alpn_protocols);
    X509_free(cert);
    EVP_PKEY_free(key);
    return ssl_ctx;
}

/* ---- relay ---- */

/* A cleartext TCP relay between the client and the server. It decodes the HTTP/2 frames that the server sends, and records the
 * first GOAWAY frame when the write of it to the client completes. It carries one connection at a time. */
static struct {
    struct sockaddr_in server_addr;
    h2o_socket_t *client_side;
    h2o_socket_t *server_side;
    /* the bytes from the server that do not make a full frame yet */
    h2o_buffer_t *frames;
    int goaway_in_write;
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
        if (frame.type == H2O_HTTP2_FRAME_TYPE_GOAWAY && current->goaway_at == 0 && !relay.goaway_in_write) {
            h2o_http2_goaway_payload_t goaway;
            CHECK(h2o_http2_decode_goaway_payload(&goaway, &frame, &err_desc) == 0);
            current->goaway_error = goaway.error_code;
            copy_iovec(current->goaway_debug, sizeof(current->goaway_debug), goaway.debug_data);
            relay.goaway_in_write = 1;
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
    if (sock == relay.client_side && relay.goaway_in_write) {
        relay.goaway_in_write = 0;
        current->goaway_at = h2o_now(loop);
    }
    h2o_socket_t *from = relay_peer(sock);
    h2o_buffer_consume(&from->input, from->input->size);
    h2o_socket_read_start(from, relay_on_read);
}

/* Sends what came in to the other side, and reads no more from this side until that write completes. */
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

static void client_write_byte(h2o_timer_t *timer)
{
    (void)timer;
    CHECK(active_client != NULL && active_client->write_req != NULL);
    current->client_sent_byte = 1;
    CHECK(active_client->write_req(active_client, h2o_iovec_init(H2O_STRLIT("c")), 0) == 0);
}

static void on_client_proceed(h2o_httpclient_t *client, const char *errstr)
{
    (void)client;
    if (errstr != NULL && current->client_error == NULL)
        current->client_error = errstr;
}

static void client_finish(const char *errstr)
{
    if (errstr != NULL && errstr != h2o_httpclient_error_is_eos && current->client_error == NULL)
        current->client_error = errstr;
    current->client_done = 1;
    active_client = NULL;
    h2o_timer_unlink(&client_timer);
}

static int on_body(h2o_httpclient_t *client, const char *errstr, h2o_header_t *trailers, size_t num_trailers)
{
    (void)trailers, (void)num_trailers;
    h2o_buffer_t *buf = *client->buf;
    size_t room = sizeof(current->client_received) - current->client_received_len;
    size_t n = buf->size < room ? buf->size : room;
    if (n != 0) {
        memcpy(current->client_received + current->client_received_len, buf->bytes, n);
        current->client_received_len += n;
    }
    h2o_buffer_consume(client->buf, buf->size);
    if (client->update_window != NULL)
        client->update_window(client);

    if (errstr != NULL) {
        client_finish(errstr);
        return -1;
    }
    /* the server's byte came back: end the client side of the tunnel */
    if (n != 0 && current->client_sent_byte)
        CHECK(client->write_req(client, h2o_iovec_init(NULL, 0), 1) == 0);
    return 0;
}

static h2o_httpclient_body_cb on_head(h2o_httpclient_t *client, const char *errstr, h2o_httpclient_on_head_t *args)
{
    if (errstr != NULL && errstr != h2o_httpclient_error_is_eos) {
        client_finish(errstr);
        return NULL;
    }
    current->status = args->status;
    current->client_version = args->version;
    current->head_at = h2o_now(loop);
    if (errstr == h2o_httpclient_error_is_eos || current->kind != TUNNEL || args->status != 200) {
        client_finish(NULL);
        return NULL;
    }
    active_client = client;
    h2o_timer_link(loop, SILENT_MS, &client_timer);
    return on_body;
}

static void on_h2_sock_close(void *data)
{
    (void)data;
    --open_h2_conns;
}

static h2o_httpclient_head_cb on_connect(h2o_httpclient_t *client, const char *errstr, h2o_iovec_t *method, h2o_url_t *url,
                                         const h2o_header_t **headers, size_t *num_headers, h2o_iovec_t *body,
                                         h2o_httpclient_proceed_req_cb *proceed_req_cb, h2o_httpclient_properties_t *props,
                                         h2o_url_t *origin)
{
    (void)props, (void)origin;
    if (errstr != NULL) {
        client_finish(errstr);
        return NULL;
    }
    h2o_httpclient_conn_properties_t conn_props = {};
    client->get_conn_properties(client, &conn_props);
    /* The client detaches the socket of an HTTP/2 connection from the socket pool, which clears its on_close. */
    if (conn_props.sock->on_close.cb == NULL) {
        conn_props.sock->on_close.cb = on_h2_sock_close;
        ++open_h2_conns;
    }
    if (current->kind == POST_BODY_WAITS) {
        *method = h2o_iovec_init(H2O_STRLIT("POST"));
        *body = h2o_iovec_init(H2O_STRLIT("x"));
    } else {
        /* A WebSocket handshake uses GET over HTTP/1.1 and CONNECT over HTTP/2. The connection is HTTP/2 when ALPN chose h2, or
         * on cleartext when the ctx forces HTTP/2, as on_pool_connect of httpclient.c decides. */
        int is_h2 = conn_props.sock->ssl != NULL ? h2o_memis(h2o_socket_ssl_get_selected_protocol(conn_props.sock).base,
                                                             h2o_socket_ssl_get_selected_protocol(conn_props.sock).len,
                                                             H2O_STRLIT("h2"))
                                                 : client->ctx->force_cleartext_http2;
        *method = is_h2 ? h2o_iovec_init(H2O_STRLIT("CONNECT")) : h2o_iovec_init(H2O_STRLIT("GET"));
        *body = h2o_iovec_init(NULL, 0);
    }
    *url = *(h2o_url_t *)client->data;
    *headers = NULL;
    *num_headers = 0;
    *proceed_req_cb = on_client_proceed;
    active_client = client;
    return on_head;
}

/* ---- driver ---- */

static void run_scenario(struct scenario *sc, h2o_url_t *target_url, SSL_CTX *client_ssl_ctx)
{
    current = sc;
    h2o_url_t url = *target_url;
    h2o_url_t *urlp = &url;

    h2o_socketpool_t sockpool;
    h2o_socketpool_target_t *target = h2o_socketpool_create_target(&url, NULL);
    h2o_socketpool_init_specific(&sockpool, SIZE_MAX, &target, 1, NULL);
    h2o_socketpool_set_timeout(&sockpool, 10000);
    if (client_ssl_ctx != NULL)
        h2o_socketpool_set_ssl_ctx(&sockpool, client_ssl_ctx);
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
        .max_buffer_size = 65536,
        .force_cleartext_http2 = client_ssl_ctx == NULL,
        .upgrade_follows_selector = sc->follows_selector,
        .protocol_selector = {.ratio = {.http2 = 100}},
        .http2 = {.max_concurrent_streams = 100},
    };

    h2o_mem_pool_t pool;
    h2o_mem_init_pool(&pool);
    h2o_timer_init(&client_timer, client_write_byte);

    uint64_t idle_timeouts = ctx.http2.events.idle_timeouts;
    uint64_t start = sc->started_at = h2o_now(loop);
    h2o_httpclient_t *client;
    h2o_httpclient_connect(&client, &pool, urlp, &client_ctx, &connpool, &url, sc->kind == POST_BODY_WAITS ? NULL : "websocket",
                           on_connect);

    while (h2o_now(loop) - start < SCENARIO_DEADLINE_MS) {
        h2o_evloop_run(loop, 10);
        if (sc->idle_timeout_at == 0 && ctx.http2.events.idle_timeouts != idle_timeouts)
            sc->idle_timeout_at = h2o_now(loop);
        if (sc->client_done && sc->stream == NULL && (sc->kind == UPGRADE_HEAD || sc->goaway_at != 0))
            break;
    }

    if (active_client != NULL) {
        active_client->cancel(active_client);
        active_client = NULL;
    }
    h2o_timer_unlink(&client_timer);
    /* An HTTP/2 connection of the client refers to client_ctx and connpool until it closes. Wait until the client has no HTTP/2
     * connection and no HTTP/1.1 connection that it leased from sockpool, and the relay has none. On an idle connection, the
     * server's idle timeout ends it. */
    uint64_t drain_start = h2o_now(loop);
    while (open_h2_conns != 0 || target->_shared.leased_count != 0 || relay.client_side != NULL) {
        CHECK(h2o_now(loop) - drain_start < SCENARIO_DEADLINE_MS);
        h2o_evloop_run(loop, 10);
    }
    h2o_socketpool_unregister_loop(&sockpool, loop);
    h2o_socketpool_dispose(&sockpool);
    h2o_mem_clear_pool(&pool);
}

static int64_t since(uint64_t later, uint64_t earlier)
{
    return later == 0 || earlier == 0 ? -1 : (int64_t)(later - earlier);
}

static void report(const struct scenario *sc)
{
    printf("%s: requests=%d version=0x%x method=%s scheme=%s path=%s upgrade=%s status=%d client_version=0x%x "
           "server_received=%.*s client_received=%.*s client_error=%s relay_connections=%d goaway_error=%u goaway_debug=%s "
           "goaway_after_start=%lldms goaway_after_head=%lldms goaway_after_stream_end=%lldms "
           "server_idle_timeout_after_start=%lldms\n",
           sc->name, sc->requests, sc->version, sc->method, sc->scheme, sc->path, sc->upgrade, sc->status, sc->client_version,
           (int)sc->server_received_len, sc->server_received, (int)sc->client_received_len, sc->client_received,
           sc->client_error != NULL ? sc->client_error : "none", sc->relay_connections, sc->goaway_error, sc->goaway_debug,
           (long long)since(sc->goaway_at, sc->started_at), (long long)since(sc->goaway_at, sc->head_at),
           (long long)since(sc->goaway_at, sc->stream_ended_at), (long long)since(sc->idle_timeout_at, sc->started_at));
    fflush(stdout);
}

static int in_idle_window(int64_t ms)
{
    return IDLE_MIN_MS <= ms && ms <= IDLE_MAX_MS;
}

/* The client got one GOAWAY frame of the idle timeout on the one connection of the scenario. */
static int got_idle_goaway(const struct scenario *sc)
{
    return sc->relay_connections == 1 && sc->goaway_at != 0 && sc->goaway_error == H2O_HTTP2_ERROR_NONE &&
           strcmp(sc->goaway_debug, "idle timeout") == 0;
}

int main(void)
{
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

    SSL_CTX *server_ssl_ctx = create_server_ssl_ctx();
    tls_accept_ctx = (h2o_accept_ctx_t){.ctx = &ctx, .hosts = config.hosts, .ssl_ctx = server_ssl_ctx};
    uint16_t port, tls_port, relay_port;
    h2o_socket_t *listener = listen_on_loopback(on_accept, &accept_ctx, &port);
    h2o_socket_t *tls_listener = listen_on_loopback(on_accept, &tls_accept_ctx, &tls_port);
    h2o_socket_t *relay_listener = listen_on_loopback(relay_on_accept, NULL, &relay_port);
    relay.server_addr =
        (struct sockaddr_in){.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK), .sin_port = htons(port)};
    /* the client checks the name of the certificate and nothing else */
    SSL_CTX *client_ssl_ctx = SSL_CTX_new(TLS_client_method());
    CHECK(client_ssl_ctx != NULL);

    char url_str[64];
    snprintf(url_str, sizeof(url_str), "http://127.0.0.1:%u/chat", relay_port);
    h2o_mem_pool_t url_pool;
    h2o_mem_init_pool(&url_pool);
    h2o_url_t url;
    CHECK(h2o_url_parse(&url_pool, url_str, SIZE_MAX, &url) == 0);
    char tls_url_str[64];
    snprintf(tls_url_str, sizeof(tls_url_str), "https://127.0.0.1:%u/chat", tls_port);
    h2o_url_t tls_url;
    CHECK(h2o_url_parse(&url_pool, tls_url_str, SIZE_MAX, &tls_url) == 0);
    h2o_url_t post_url;
    CHECK(h2o_url_parse(&url_pool, url_str, SIZE_MAX, &post_url) == 0);
    post_url.path = h2o_iovec_init(H2O_STRLIT("/upload"));

    /* with the hold: the silent tunnel lives, carries a byte each way, and the GOAWAY comes after it ends */
    struct scenario held = {.name = "tunnel with hold", .kind = TUNNEL, .hold = 1, .follows_selector = 1};
    run_scenario(&held, &url, NULL);
    report(&held);
    CHECK(held.requests == 1);
    CHECK(held.version == 0x200);
    CHECK(strcmp(held.method, "CONNECT") == 0);
    CHECK(strcmp(held.upgrade, "websocket") == 0);
    CHECK(strcmp(held.scheme, "http") == 0);
    CHECK(strcmp(held.path, "/chat") == 0);
    CHECK(held.status == 200);
    CHECK(held.client_version == 0x200);
    CHECK(held.server_received_len == 1 && held.server_received[0] == 'c');
    CHECK(held.client_received_len == 1 && held.client_received[0] == 's');
    CHECK(held.client_error == NULL);
    CHECK(held.stream_ended_at != 0);
    CHECK(since(held.stream_ended_at, held.head_at) >= SILENT_MS);
    CHECK(got_idle_goaway(&held));
    CHECK(in_idle_window(since(held.goaway_at, held.stream_ended_at)));

    /* without the hold: the GOAWAY of the idle timeout ends the silent tunnel */
    struct scenario unheld = {.name = "tunnel without hold", .kind = TUNNEL, .hold = 0, .follows_selector = 1};
    run_scenario(&unheld, &url, NULL);
    report(&unheld);
    CHECK(unheld.requests == 1);
    CHECK(unheld.status == 200);
    CHECK(unheld.server_received_len == 0);
    CHECK(unheld.client_received_len == 0);
    CHECK(!unheld.client_sent_byte);
    CHECK(unheld.client_error != NULL);
    CHECK(got_idle_goaway(&unheld));
    CHECK(in_idle_window(since(unheld.goaway_at, unheld.head_at)));

    /* an ordinary POST whose body waits */
    struct scenario post = {.name = "POST whose body waits", .kind = POST_BODY_WAITS, .follows_selector = 1};
    run_scenario(&post, &post_url, NULL);
    report(&post);
    CHECK(post.requests == 1);
    CHECK(post.version == 0x200);
    CHECK(strcmp(post.method, "POST") == 0);
    CHECK(post.server_received_len == 1 && post.server_received[0] == 'x');
    CHECK(post.client_error != NULL);
    CHECK(got_idle_goaway(&post));
    CHECK(in_idle_window(since(post.goaway_at, post.started_at)));

    /* over TLS with upgrade_follows_selector 0: the websocket upgrade goes out over HTTP/1.1, as without the patch */
    struct scenario h1 = {.name = "TLS upgrade, follows_selector 0", .kind = UPGRADE_HEAD, .follows_selector = 0};
    run_scenario(&h1, &tls_url, client_ssl_ctx);
    report(&h1);
    CHECK(h1.requests == 1);
    CHECK(h1.version == 0x101);
    CHECK(strcmp(h1.method, "GET") == 0);
    CHECK(strcmp(h1.upgrade, "websocket") == 0);
    CHECK(h1.status == 400);
    CHECK(h1.client_version == 0x101);

    /* the same with upgrade_follows_selector 1: ALPN picks h2, and the upgrade goes out as an extended CONNECT */
    struct scenario h2 = {.name = "TLS upgrade, follows_selector 1", .kind = UPGRADE_HEAD, .follows_selector = 1};
    run_scenario(&h2, &tls_url, client_ssl_ctx);
    report(&h2);
    CHECK(h2.requests == 1);
    CHECK(h2.version == 0x200);
    CHECK(strcmp(h2.method, "CONNECT") == 0);
    CHECK(strcmp(h2.upgrade, "websocket") == 0);
    CHECK(strcmp(h2.scheme, "https") == 0);
    CHECK(strcmp(h2.path, "/chat") == 0);
    CHECK(h2.status == 400);
    CHECK(h2.client_version == 0x200);

    h2o_socket_read_stop(listener);
    h2o_socket_close(listener);
    h2o_socket_read_stop(tls_listener);
    h2o_socket_close(tls_listener);
    h2o_socket_read_stop(relay_listener);
    h2o_socket_close(relay_listener);
    SSL_CTX_free(client_ssl_ctx);
    SSL_CTX_free(server_ssl_ctx);
    h2o_mem_clear_pool(&url_pool);
    h2o_context_dispose(&ctx);
    h2o_config_dispose(&config);
    printf("http2_tunnel_idle: all cases passed\n");
    return 0;
}
