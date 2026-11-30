#define _GNU_SOURCE
#include "center.h"
#include "mgen-archive-wire.h"
#include "mgen-rpc-ops.h"
#include "mgen1-json.h"

#include <errno.h>
#include <event2/buffer.h>
#include <event2/bufferevent.h>
#include <event2/listener.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

enum { ARCHIVE_BYTES = 8 * 1024 * 1024, NONCE_SLOTS = 8192, SKEW_SECONDS = 60, MAX_CONNECTIONS = 32 };

typedef struct {
    unsigned char value[MGEN_ARCHIVE_NONCE_BYTES];
    time_t expires;
} ArchiveNonce;

typedef struct ArchiveConnection ArchiveConnection;

typedef struct {
    CenterStore store;
    ArchiveNonce nonces[CENTER_WORKERS][NONCE_SLOTS];
    struct event_base *base;
    ArchiveConnection *peers;
    unsigned connections;
    bool failed;
} ArchiveService;

struct ArchiveConnection {
    ArchiveService *service;
    struct bufferevent *stream;
    ArchiveConnection *next;
};

static bool nonce_admit(ArchiveService *service, unsigned worker, const unsigned char nonce[16])
{
    struct timespec clock;
    if(clock_gettime(CLOCK_MONOTONIC, &clock)) return false;
    ArchiveNonce *known = service->nonces[worker], *available = NULL;
    unsigned hash = 2166136261u;
    for(size_t i = 0; i < MGEN_ARCHIVE_NONCE_BYTES; ++i) hash = (hash ^ nonce[i]) * 16777619u;
    for(unsigned i = 0; i < NONCE_SLOTS; ++i) {
        ArchiveNonce *slot = &known[(hash + i) % NONCE_SLOTS];
        if(slot->expires > clock.tv_sec) {
            if(!memcmp(slot->value, nonce, MGEN_ARCHIVE_NONCE_BYTES)) return false;
        } else {
            if(!available) available = slot;
            if(!slot->expires) break;
        }
    }
    if(!available) return false;
    memcpy(available->value, nonce, MGEN_ARCHIVE_NONCE_BYTES);
    available->expires = clock.tv_sec + 2 * SKEW_SECONDS + 1;
    return true;
}

static json_object *parse_request(const unsigned char *body, size_t length, size_t gzip_limit)
{
    unsigned char *decoded = NULL;
    if(gzip_limit) {
        decoded = malloc(gzip_limit + 1);
        if(!decoded) return NULL;
        z_stream stream = {
            .next_in = (unsigned char *)body, .avail_in = (uInt)length,
            .next_out = decoded, .avail_out = (uInt)(gzip_limit + 1),
        };
        bool ok = inflateInit2(&stream, 16 + MAX_WBITS) == Z_OK;
        if(ok) {
            ok = inflate(&stream, Z_FINISH) == Z_STREAM_END && stream.avail_in == 0 && stream.total_out <= gzip_limit;
            inflateEnd(&stream);
        }
        if(!ok) {
            free(decoded);
            return NULL;
        }
        body = decoded;
        length = stream.total_out;
    }
    json_object *event = mgen1_parse_json_object(body, length, 128);
    free(decoded);
    return event;
}

static bool send_wire(struct bufferevent *stream, const char *key, const unsigned char nonce[16],
                      unsigned status, const char *body, size_t size)
{
    unsigned char header[MGEN_ARCHIVE_REPLY_HEADER];
    return mgen_archive_wire_reply(key, nonce, (uint16_t)status, body, size, header) &&
        bufferevent_write(stream, header, sizeof header) == 0 &&
        (!size || bufferevent_write(stream, body, size) == 0);
}

static bool send_response(struct bufferevent *stream, const char *key, const unsigned char nonce[16],
                          unsigned status, json_object *reply)
{
    size_t size = 2;
    const char *body = reply ? json_object_to_json_string_length(reply, JSON_C_TO_STRING_PLAIN, &size) : "{}";
    return body && send_wire(stream, key, nonce, status, body, size);
}

static char *market_chunk(const CenterConfig *config, json_object *event, unsigned *status, size_t *size)
{
    const char *digest = center_text(event, "sha256");
    int64_t offset, requested, bytes;
    if(!mgen_archive_wire_is_hex(digest, 64) || !center_count(event, "offset", &offset) ||
       !center_count(event, "size", &requested) || !requested || requested > 4 * 1024 * 1024) {
        *status = 422;
        return NULL;
    }
    if(!center_equal(digest, config->minutes) && !center_equal(digest, config->signal)) {
        *status = 409;
        return NULL;
    }
    const int fd = center_market_file(config, digest, &bytes);
    if(fd < 0) {
        *status = 503;
        return NULL;
    }
    char *chunk = NULL;
    if(offset >= bytes) *status = 416;
    else {
        if(bytes - offset < requested) requested = bytes - offset;
        chunk = malloc((size_t)requested);
        size_t used = 0;
        while(chunk && used < (size_t)requested) {
            const ssize_t got = pread(fd, chunk + used, (size_t)requested - used, (off_t)(offset + (int64_t)used));
            if(got < 0 && errno == EINTR) continue;
            if(got <= 0) break;
            used += (size_t)got;
        }
        if(used == (size_t)requested) *size = used;
        else {
            free(chunk);
            chunk = NULL;
            *status = 503;
        }
    }
    close(fd);
    return chunk;
}

static void close_connection(ArchiveConnection *connection)
{
    ArchiveService *service = connection->service;
    ArchiveConnection **link = &service->peers;
    while(*link != connection) link = &(*link)->next;
    *link = connection->next;
    service->connections--;
    bufferevent_free(connection->stream);
    free(connection);
}

static void read_request(struct bufferevent *stream, void *context)
{
    ArchiveConnection *connection = context;
    ArchiveService *service = connection->service;
    const CenterConfig *config = service->store.config;
    struct evbuffer *input = bufferevent_get_input(stream);
    unsigned char header[MGEN_ARCHIVE_REQUEST_HEADER];
    const size_t buffered = evbuffer_get_length(input);
    if(buffered < sizeof header) return;
    if(evbuffer_copyout(input, header, sizeof header) != (ev_ssize_t)sizeof header ||
       !mgen_archive_wire_request_valid(header) || header[MGEN_ARCHIVE_REQUEST_ENGINE] != MVGP_WIRE_ENGINE) {
        close_connection(connection);
        return;
    }
    const size_t size = mgen_archive_wire_u32(header + MGEN_ARCHIVE_REQUEST_SIZE);
    const unsigned operation = header[MGEN_ARCHIVE_REQUEST_OP];
    const bool compressed = (header[MGEN_ARCHIVE_REQUEST_FLAGS] & MGEN_ARCHIVE_FLAG_GZIP) != 0;
    const time_t now = time(NULL);
    const uint64_t signed_time = mgen_archive_wire_u64(header + MGEN_ARCHIVE_REQUEST_TIMESTAMP);
    const size_t limit = operation == MGEN_RPC_OP_STATUS ? MGEN_RPC_MVGP_STATUS_MAX_BYTES :
        operation == MGEN_ARCHIVE_OP_INGEST ? ARCHIVE_BYTES : 1024 * 1024;
    if(!size || size > limit || now < SKEW_SECONDS ||
       signed_time < (uint64_t)(now - SKEW_SECONDS) || signed_time > (uint64_t)now + SKEW_SECONDS) {
        close_connection(connection);
        return;
    }
    if(buffered - sizeof header < size) return;
    const unsigned char *frame = evbuffer_pullup(input, (ev_ssize_t)(sizeof header + size));
    const unsigned char *nonce = header + MGEN_ARCHIVE_REQUEST_NONCE;
    unsigned worker = 0;
    for(; frame && worker < CENTER_WORKERS; ++worker)
        if(config->keys[worker][0] && mgen_archive_wire_request_verify(config->keys[worker], header, frame + sizeof header, size))
            break;
    if(!frame || worker == CENTER_WORKERS || !nonce_admit(service, worker, nonce)) {
        close_connection(connection);
        return;
    }
    const char *key = config->keys[worker];
    json_object *event = parse_request(frame + sizeof header, size, compressed ? limit : 0);
    evbuffer_drain(input, sizeof header + size);
    unsigned status = 200;
    bool sent;
    if(event && operation == MGEN_RPC_OP_MARKET && !compressed) {
        size_t bytes = 0;
        char *chunk = market_chunk(config, event, &status, &bytes);
        sent = send_wire(stream, key, nonce, status, chunk, bytes);
        free(chunk);
    } else {
        json_object *reply = event ? center_store_request(&service->store, worker, operation, compressed, event, &status) : NULL;
        if(!reply && status == 200) status = event ? 503 : 422;
        sent = send_response(stream, key, nonce, status, reply);
        json_object_put(reply);
    }
    json_object_put(event);
    if(!sent) close_connection(connection);
    else bufferevent_disable(stream, EV_READ);
}

static void response_written(struct bufferevent *stream, void *context)
{
    bufferevent_enable(stream, EV_READ);
    if(evbuffer_get_length(bufferevent_get_input(stream))) read_request(stream, context);
}

static void stream_event(struct bufferevent *stream, short event, void *context)
{
    (void)stream;
    if(event & (BEV_EVENT_EOF | BEV_EVENT_ERROR | BEV_EVENT_TIMEOUT)) close_connection(context);
}

static void accept_connection(struct evconnlistener *listener, evutil_socket_t fd, struct sockaddr *peer,
                              int peer_size, void *context)
{
    (void)listener;
    (void)peer;
    (void)peer_size;
    ArchiveService *service = context;
    ArchiveConnection *connection = service->connections < MAX_CONNECTIONS ? calloc(1, sizeof *connection) : NULL;
    if(connection)
        connection->stream = bufferevent_socket_new(service->base, fd, BEV_OPT_CLOSE_ON_FREE | BEV_OPT_DEFER_CALLBACKS);
    if(!connection || !connection->stream) {
        free(connection);
        evutil_closesocket(fd);
        return;
    }
    const int yes = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof yes);
    connection->service = service;
    connection->next = service->peers;
    service->peers = connection;
    service->connections++;
    const struct timeval timeout = {.tv_sec = 15};
    bufferevent_set_timeouts(connection->stream, &timeout, &timeout);
    bufferevent_setwatermark(connection->stream, EV_READ, MGEN_ARCHIVE_REQUEST_HEADER, ARCHIVE_BYTES + MGEN_ARCHIVE_REQUEST_HEADER);
    bufferevent_setcb(connection->stream, read_request, response_written, stream_event, connection);
    if(bufferevent_enable(connection->stream, EV_READ | EV_WRITE)) close_connection(connection);
}

static void stop(evutil_socket_t signum, short events, void *context)
{
    (void)signum;
    (void)events;
    event_base_loopbreak(context);
}

static void listener_error(struct evconnlistener *listener, void *context)
{
    (void)listener;
    ArchiveService *service = context;
    fputs("Command center RPC listener failed.\n", stderr);
    service->failed = true;
    event_base_loopbreak(service->base);
}

static bool verify_market(const CenterConfig *config, const char *digest)
{
    int64_t size;
    int fd = center_market_file(config, digest, &size);
    if(fd < 0) return false;
    EVP_MD_CTX *context = EVP_MD_CTX_new();
    bool ok = context && EVP_DigestInit_ex(context, EVP_sha256(), NULL) == 1;
    unsigned char buffer[65536], sha[EVP_MAX_MD_SIZE];
    unsigned length = 0;
    int64_t total = 0;
    while(ok) {
        const ssize_t got = read(fd, buffer, sizeof buffer);
        if(got < 0 && errno == EINTR) continue;
        if(got == 0) break;
        ok = got > 0 && got <= size - total && EVP_DigestUpdate(context, buffer, (size_t)got) == 1;
        if(ok) total += got;
    }
    ok = ok && total == size && EVP_DigestFinal_ex(context, sha, &length) == 1 && length == SHA256_DIGEST_LENGTH;
    EVP_MD_CTX_free(context);
    close(fd);
    char hex[65];
    if(ok) mgen_archive_wire_hex(sha, length, hex);
    return ok && mgen_archive_wire_matches(digest, hex);
}

static bool serve(const CenterConfig *config)
{
    static ArchiveService service;
    if(!center_store_open(&service.store, config, true)) return false;
    signal(SIGPIPE, SIG_IGN);
    service.base = event_base_new();
    if(!service.base) {
        center_store_close(&service.store);
        return false;
    }
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr = config->address, .sin_port = htons(config->rpc_port)};
    struct evconnlistener *listener = evconnlistener_new_bind(service.base, accept_connection, &service,
        LEV_OPT_CLOSE_ON_FREE | LEV_OPT_CLOSE_ON_EXEC | LEV_OPT_REUSEABLE, 32,
        (struct sockaddr *)&address, sizeof address);
    struct event *term = evsignal_new(service.base, SIGTERM, stop, service.base);
    struct event *interrupt = evsignal_new(service.base, SIGINT, stop, service.base);
    CenterHints *hints = listener ? center_hints_start(service.base, config, &service.failed) : NULL;
    bool ok = listener && hints && term && interrupt && event_add(term, NULL) == 0 && event_add(interrupt, NULL) == 0;
    if(ok) {
        evconnlistener_set_error_cb(listener, listener_error);
        fprintf(stderr, "mvGP command center ready on RPC port %u and mvHH port %u.\n", config->rpc_port, config->hints_port);
        ok = event_base_dispatch(service.base) == 0 && !service.failed;
    }
    if(listener) evconnlistener_free(listener);
    while(service.peers) close_connection(service.peers);
    center_hints_stop(hints);
    if(term) event_free(term);
    if(interrupt) event_free(interrupt);
    event_base_free(service.base);
    center_store_close(&service.store);
    return ok;
}

int main(int argc, char **argv)
{
    const char *mode = argc == 2 ? "serve" : argc == 3 ? argv[1] : "";
    bool server = !strcmp(mode, "serve"), prepare = !strcmp(mode, "prepare");
    bool view = !strcmp(mode, "status") || !strcmp(mode, "results") || !strcmp(mode, "counters");
    if((!server && !prepare && !view) || (argc != 2 && argc != 3)) {
        fputs("Usage: mvgp-center [serve|prepare|status|results|counters] CONFIG\n", stderr);
        return EXIT_FAILURE;
    }
    umask(0077);
    CenterConfig config;
    if(!center_config_load(&config, argv[argc - 1])) {
        fputs("Could not load command center configuration, contract or worker credentials.\n", stderr);
        return EXIT_FAILURE;
    }
    bool ok = false;
    if(chdir(config.state)) {
        fputs("Could not open the command center state directory.\n", stderr);
    } else if(prepare) {
        ok = verify_market(&config, config.minutes) &&
            (center_equal(config.minutes, config.signal) || verify_market(&config, config.signal)) &&
            center_store_prepare(&config) && center_hints_prepare();
    } else if(server) ok = serve(&config);
    else {
        CenterStore store = {0};
        ok = center_store_open(&store, &config, false) && center_store_print(&store, mode);
        center_store_close(&store);
    }
    if(!ok) fputs("Command center operation failed. Check the state directory, archives and configured ports.\n", stderr);
    center_config_free(&config);
    return ok ? EXIT_SUCCESS : EXIT_FAILURE;
}
