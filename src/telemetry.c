#include "ipc.h"
#include <arpa/inet.h>
#include <errno.h>
#include <nghttp2/nghttp2.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define NV(k,v) {(uint8_t *)(k),(uint8_t *)(v),sizeof(k)-1,strlen(v),NGHTTP2_NV_FLAG_NONE}
#define SUBSCRIBE "/optical.Telemetry/Subscribe"

struct stream {
    int32_t id;
    int path, post, content_type, bad_body, deferred, replied;
    unsigned body_bytes, seq;
    int64_t due;
    const char *status;
    uint8_t message[48];
    size_t size, offset;
};

static int64_t millis(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static size_t varint(uint8_t *dest, uint32_t n)
{
    size_t i = 0;
    while (n >= 128) { dest[i++] = (uint8_t)(n | 128); n >>= 7; }
    dest[i++] = (uint8_t)n;
    return i;
}

static void encode(struct stream *r, const struct sample *s)
{
    uint32_t zigzag = s->rx_mdbm < 0 ? (uint32_t)(-2LL * s->rx_mdbm - 1) :
                                       (uint32_t)(2LL * s->rx_mdbm);
    uint32_t fields[] = {r->seq, s->generation, s->rate, zigzag,
                         (uint32_t)s->osnr_mdb, s->alarms};
    size_t n = 5;
    for (size_t i = 0; i < 6; ++i) {
        r->message[n++] = (uint8_t)((i + 1) << 3);
        n += varint(r->message + n, fields[i]);
    }
    memset(r->message, 0, 4);
    r->message[4] = (uint8_t)(n-5);
    r->size = n;
    r->offset = 0;
}

static ssize_t sample_data(nghttp2_session *h, int32_t id, uint8_t *out,
                           size_t cap, uint32_t *flags, nghttp2_data_source *src, void *ctx)
{
    (void)src;
    struct stream *r = ctx;
    if (!r->status && r->offset == r->size) {
        if (r->due > millis()) { r->deferred = 1; return NGHTTP2_ERR_DEFERRED; }
        struct sample s;
        if (ipc_sample(&s)) r->status = "14"; /* UNAVAILABLE */
        else {
            ++r->seq;
            encode(r, &s);
            r->due = millis() + 100;
        }
    }
    size_t n = r->size - r->offset;
    if (n > cap) n = cap;
    memcpy(out, r->message + r->offset, n);
    r->offset += n;
    if (!r->status && r->seq == 5 && r->offset == r->size) r->status = "0";
    if (r->status) {
        nghttp2_nv trailer[] = {NV("grpc-status", r->status)};
        *flags |= NGHTTP2_DATA_FLAG_EOF | NGHTTP2_DATA_FLAG_NO_END_STREAM;
        if (nghttp2_submit_trailer(h, id, trailer, 1)) return NGHTTP2_ERR_CALLBACK_FAILURE;
    }
    return (ssize_t)n;
}

static int begin(nghttp2_session *h, const nghttp2_frame *f, void *ctx)
{
    struct stream *r = ctx;
    if (f->headers.cat != NGHTTP2_HCAT_REQUEST) return 0;
    if (r->id) {
        return nghttp2_submit_rst_stream(h, NGHTTP2_FLAG_NONE, f->hd.stream_id,
                                        NGHTTP2_REFUSED_STREAM);
    }
    *r = (struct stream){.id = f->hd.stream_id};
    return 0;
}

static int equal(const uint8_t *p, size_t n, const char *s)
{
    return strlen(s) == n && !memcmp(p, s, n);
}

static int header(nghttp2_session *h, const nghttp2_frame *f,
                  const uint8_t *name, size_t nl, const uint8_t *v, size_t vl,
                  uint8_t flags, void *ctx)
{
    (void)h; (void)flags;
    struct stream *r = ctx;
    if (f->hd.stream_id != r->id || f->headers.cat != NGHTTP2_HCAT_REQUEST) return 0;
    if (equal(name,nl,":path")) r->path = equal(v,vl,SUBSCRIBE);
    if (equal(name,nl,":method")) r->post = equal(v,vl,"POST");
    if (equal(name,nl,"content-type"))
        r->content_type = equal(v,vl,"application/grpc") || equal(v,vl,"application/grpc+proto");
    return 0;
}

static int data(nghttp2_session *h, uint8_t flags, int32_t id, const uint8_t *p,
                size_t n, void *ctx)
{
    (void)h; (void)flags;
    struct stream *r = ctx;
    if (r->id != id || r->bad_body) return 0;
    /* One uncompressed empty SubscribeRequest in a five-byte gRPC envelope. */
    if (n > 5 - r->body_bytes) r->bad_body = 1;
    else {
        for (size_t i = 0; i < n; ++i) if (p[i]) r->bad_body = 1;
        r->body_bytes += (unsigned)n;
    }
    return 0;
}

static int received(nghttp2_session *h, const nghttp2_frame *f, void *ctx)
{
    struct stream *r = ctx;
    if (f->hd.stream_id != r->id || r->replied ||
        (f->hd.type != NGHTTP2_DATA && f->hd.type != NGHTTP2_HEADERS) ||
        !(f->hd.flags & NGHTTP2_FLAG_END_STREAM)) return 0;
    if (!r->path || !r->post) r->status = "12"; /* UNIMPLEMENTED */
    else if (!r->content_type || r->bad_body || r->body_bytes != 5) r->status = "3";
    nghttp2_nv headers[] = {NV(":status","200"), NV("content-type","application/grpc")};
    nghttp2_data_provider provider = {.read_callback = sample_data};
    r->replied = 1;
    return nghttp2_submit_response(h, r->id, headers, 2, &provider);
}

static int closed(nghttp2_session *h, int32_t id, uint32_t error, void *ctx)
{
    (void)h; (void)error;
    struct stream *r = ctx;
    if (r->id == id) *r = (struct stream){0};
    return 0;
}

static int session(int fd)
{
    nghttp2_session_callbacks *cb;
    if (nghttp2_session_callbacks_new(&cb)) return 1;
    nghttp2_session_callbacks_set_on_begin_headers_callback(cb, begin);
    nghttp2_session_callbacks_set_on_header_callback(cb, header);
    nghttp2_session_callbacks_set_on_data_chunk_recv_callback(cb, data);
    nghttp2_session_callbacks_set_on_frame_recv_callback(cb, received);
    nghttp2_session_callbacks_set_on_stream_close_callback(cb, closed);
    struct stream r = {0};
    nghttp2_session *h = NULL;
    int rc = nghttp2_session_server_new(&h, cb, &r);
    nghttp2_session_callbacks_del(cb);
    if (rc) return 1;
    nghttp2_settings_entry setting = {NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, 1};
    rc = nghttp2_submit_settings(h, 0, &setting, 1);
    struct timeval tv = {.tv_sec = 5};
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    while (!rc && (nghttp2_session_want_read(h) || nghttp2_session_want_write(h))) {
        const uint8_t *out;
        ssize_t n;
        while ((n = nghttp2_session_mem_send(h, &out)) > 0)
            if (write_all(fd, out, (size_t)n)) { rc = -1; break; }
        if (rc || n < 0) { rc = -1; break; }
        int timeout = 5000;
        if (r.deferred) {
            int64_t delay = r.due - millis();
            if (delay <= 0) {
                r.deferred = 0;
                rc = nghttp2_session_resume_data(h, r.id);
                continue;
            }
            timeout = (int)delay;
        }
        struct pollfd p = {.fd = fd, .events = POLLIN};
        int ready = poll(&p, 1, timeout);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) { rc = -1; break; }
        if (!ready) { if (r.deferred) continue; break; }
        uint8_t buf[8192];
        n = read(fd, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (!n) break;
        if (n < 0 || nghttp2_session_mem_recv(h, buf, (size_t)n) != n) rc = -1;
    }
    nghttp2_session_del(h);
    return rc != 0;
}

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);
    if (argc == 3 && !strcmp(argv[1], "--fd")) {
        int fd = parse_fd(argv[2]);
        if (fd < 0) return 2;
        int rc = session(fd);
        close(fd);
        return rc;
    }
    om_word port = 50051;
    if (argc != 1 && (argc != 3 || strcmp(argv[1], "--port") ||
        parse_word(argv[2], &port) || !port || port > 65535)) {
        fputs("usage: modem-telemetry [--port PORT | --fd FD]\n", stderr);
        return 2;
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { perror("socket"); return 1; }
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port),
                            .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) || listen(fd, 8)) {
        perror("telemetry listen"); close(fd); return 1;
    }
    for (;;) {
        int peer = accept(fd, NULL, NULL);
        if (peer < 0 && errno == EINTR) continue;
        if (peer < 0) { perror("accept"); close(fd); return 1; }
        session(peer);
        close(peer);
    }
}
