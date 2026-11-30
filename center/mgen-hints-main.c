#define _GNU_SOURCE
#include "center.h"
#include "mgen-hints-catalog.h"
#include "mgen-hints-core.h"
#include "mgen-hints-wire.h"

#include <event2/buffer.h>
#include <event2/bufferevent.h>
#include <event2/event.h>
#include <event2/listener.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <openssl/rand.h>
#include <time.h>
#include <unistd.h>

enum { WORKERS = HH_WORKERS, NATIVE_PEERS = 24, OUTPUT_LIMIT = 65536,
       HASH_TEXT = SHA256_DIGEST_LENGTH * 2 + 1 };
typedef CenterHints Server;
typedef struct NativePeer {
    Server *server;
    struct NativePeer *next;
    struct bufferevent *bev;
    HhChannel wire;
    void *stream;
    unsigned engine, lane;
    char generation[37], context[65];
    bool closing;
} NativePeer;

struct CenterHints {
    struct event_base *base;
    HhCore *core;
    sqlite3 *admissions;
    char relay_binary[65];
    const CenterConfig *config;
    struct evconnlistener *listener;
    bool *failed;
    NativePeer *peers;
    unsigned peer_count;
    unsigned char keys[WORKERS][HH_WIRE_TAG];
    bool key_loaded[WORKERS];
};

static void hex_digest(const unsigned char bytes[SHA256_DIGEST_LENGTH], char text[HASH_TEXT])
{
    const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < SHA256_DIGEST_LENGTH; ++i) {
        text[i * 2] = hex[bytes[i] >> 4];
        text[i * 2 + 1] = hex[bytes[i] & 15];
    }
    text[HASH_TEXT - 1] = '\0';
}

static bool relay_executable_digest(char text[HASH_TEXT])
{
    FILE *file = fopen("/proc/self/exe", "rb");
    if (!file) return false;
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    bool ok = ctx && EVP_DigestInit_ex(ctx, EVP_sha256(), NULL) == 1;
    unsigned char buffer[16384], digest[SHA256_DIGEST_LENGTH];
    for (size_t size; ok && (size = fread(buffer, 1, sizeof buffer, file));)
        ok = EVP_DigestUpdate(ctx, buffer, size) == 1;
    unsigned int length = 0;
    ok = ok && !ferror(file) && EVP_DigestFinal_ex(ctx, digest, &length) == 1 && length == sizeof digest;
    EVP_MD_CTX_free(ctx);
    fclose(file);
    if (ok) hex_digest(digest, text);
    return ok;
}

static const char *field(json_object *object, const char *name)
{
    json_object *value = json_object_object_get(object, name);
    if (!json_object_is_type(value, json_type_string)) return "";
    const char *text = json_object_get_string(value);
    return strlen(text) == (size_t)json_object_get_string_len(value) ? text : "";
}

static bool same(const char *left, const char *right)
{
    return left && right && !strcmp(left, right);
}

static bool sha256(const char *value)
{
    return value && strlen(value) == 64 && strspn(value, "0123456789abcdef") == 64;
}

static bool timestamp(const char *text, int64_t *value)
{
    struct tm clock = {0};
    char *end = strptime(text, "%Y-%m-%d", &clock);
    if (!end) return false;
    if (*end == 'T' || *end == ' ') end = strptime(end + 1, "%H:%M:%S", &clock);
    if (!end || (*end && strcmp(end, "Z") && strcmp(end, "+00:00"))) return false;
    *value = timegm(&clock);
    return *value >= 0;
}

static bool scope_value(json_object *array, json_object *value)
{
    if (value && json_object_array_add(array, value) == 0) return true;
    json_object_put(value);
    return false;
}

static bool scope_text(json_object *array, const char *text)
{
    return scope_value(array, json_object_new_string(text));
}

static json_object *authorize_live(const Server *server, unsigned engine, const char *const fields[], char scope[65])
{
    const CenterConfig *config = server->config;
    json_object *rules = json_object_object_get(config->profile, "rules");
    json_object *market = json_object_object_get(rules, "market");
    json_object *data = json_object_object_get(config->manifest, "data_manifest");
    const char *boundary = field(config->split, "development_to_exclusive"), *first = field(data, "first_m1_open");
    const char *semantic = field(data, "semantic_digest");
    const char *context = field(config->manifest, "evaluation_context_id");
    const char *signal = field(market, "signal_timeframe");
    unsigned edges;
    int64_t from, until;
    if (!same(fields[HH_GEN], config->generation) ||
        !same(fields[HH_POLICY], field(config->profile, "policy_digest")) || !sha256(fields[HH_POLICY]) ||
        !same(fields[HH_MINUTES], config->minutes) || !same(fields[HH_HOURLY], config->signal) ||
        !sha256(context) || !same(fields[HH_CONTEXT], context) || !same(fields[HH_COHORT], context) ||
        !same(fields[HH_MODE], "all") || !same(fields[HH_SELECTOR], "uniform") ||
        !hh_parse_edges(fields[HH_EDGES], engine, &edges) || edges != hh_default_edges(engine) || !sha256(semantic) ||
        (!same(signal, "M1") && !same(signal, "H1")) || !timestamp(first, &from) || !timestamp(boundary, &until) ||
        from >= until) return NULL;

    json_object *periods = json_object_object_get(rules, "periods");
    if (!json_object_is_type(periods, json_type_array)) return NULL;
    json_object *generations = json_object_new_object(), *authorization = NULL;
    json_object *scope_input = json_object_new_array(), *years = json_object_new_array();
    if (!generations || !scope_input || !years) goto done;
    for (unsigned i = HH_MVGP_FIRST; i < WORKERS; ++i)
        if (json_object_object_add(generations, hh_worker_name(i), json_object_new_string(config->generation))) goto done;
    for (size_t i = 0; i < json_object_array_length(periods); ++i) {
        json_object *period = json_object_array_get_idx(periods, i), *year = json_object_object_get(period, "year");
        const int y = json_object_get_int(year);
        if (!json_object_is_type(year, json_type_int) || y < 1970 || y >= 9999) goto done;
        char next[16];
        snprintf(next, sizeof next, "%04d-01-01", y + 1);
        if (strcmp(next, boundary) <= 0 && !scope_value(years, json_object_get(year))) goto done;
    }
    if (!scope_text(scope_input, "mvhh-development/1") || !scope_text(scope_input, fields[HH_POLICY]) ||
        !scope_text(scope_input, fields[HH_MINUTES]) || !scope_text(scope_input, fields[HH_HOURLY]) ||
        !scope_text(scope_input, semantic) || !scope_value(scope_input, json_object_get(market)) ||
        !scope_text(scope_input, config->manifest_id) ||
        !scope_text(scope_input, boundary) || !scope_text(scope_input, fields[HH_MODE]) ||
        !scope_text(scope_input, fields[HH_SELECTOR]) ||
        !scope_value(scope_input, json_object_get(generations))) goto done;
    size_t length = 0;
    const char *encoded = json_object_to_json_string_length(scope_input, JSON_C_TO_STRING_PLAIN, &length);
    if (!encoded || !mgen_context_key(encoded, length, scope)) goto done;
    authorization = json_object_new_object();
    if (!authorization) goto done;
    json_object_object_add(authorization, "edge_mask", json_object_new_int((int)edges));
    json_object_object_add(authorization, "signal_timeframe", json_object_new_string(signal));
    json_object_object_add(authorization, "development_from_ts", json_object_new_int64(from));
    json_object_object_add(authorization, "development_until_ts", json_object_new_int64(until));
    json_object_object_add(authorization, "development_years", json_object_get(years));
done:
    json_object_put(generations);
    json_object_put(scope_input);
    json_object_put(years);
    return authorization;
}

static void free_peer(NativePeer *peer)
{
    NativePeer **at = &peer->server->peers;
    while (*at && *at != peer) at = &(*at)->next;
    if (*at) {
        *at = peer->next;
        peer->server->peer_count--;
    }
    bufferevent_free(peer->bev);
    OPENSSL_cleanse(&peer->wire, sizeof peer->wire);
    free(peer);
}

static void transport_close(void *opaque)
{
    NativePeer *peer = opaque;
    free_peer(peer);
}

static void close_peer(NativePeer *peer)
{
    if (peer->stream) hh_core_disconnect(peer->stream);
    else free_peer(peer);
}

static bool send_packet(NativePeer *peer, unsigned kind, const void *body, size_t size)
{
    size_t length;
    unsigned char *frame = hh_wire_encode(&peer->wire, kind, body, size, &length);
    bool ok = frame && bufferevent_write(peer->bev, frame, length) == 0;
    free(frame);
    return ok;
}

static bool send_reply(NativePeer *peer, unsigned status, json_object *response)
{
    unsigned char code[] = {(unsigned char)(status >> 8), (unsigned char)status};
    if (!response) return send_packet(peer, HH_WIRE_RESPONSE, code, sizeof code);
    size_t length = 0;
    const char *body = json_object_to_json_string_length(response, JSON_C_TO_STRING_PLAIN, &length);
    if (!body || length > HH_WIRE_BODY) return send_reply(peer, 503, NULL);
    unsigned char *packet = malloc(length + sizeof code);
    if (!packet) return false;
    memcpy(packet, code, sizeof code);
    memcpy(packet + sizeof code, body, length);
    bool ok = send_packet(peer, HH_WIRE_RESPONSE, packet, length + sizeof code);
    free(packet);
    return ok;
}

static bool transport_writable(void *opaque)
{
    NativePeer *peer = opaque;
    return evbuffer_get_length(bufferevent_get_output(peer->bev)) < OUTPUT_LIMIT;
}

static bool transport_send(void *opaque, const char *frame)
{
    NativePeer *peer = opaque;
    size_t length = strlen(frame);
    if (length >= 7 && !strncmp(frame, "data:", 5))
        return send_packet(peer, HH_WIRE_HINT, frame + 5, length - 7);
    return send_packet(peer, HH_WIRE_CONTROL, frame, length);
}

static bool credentials(HhWirePacket *packet, const char *fields[HH_AUTH_FIELDS], char storage[4096])
{
    size_t at = 2, used = 0;
    for (size_t i = 0; i < HH_AUTH_FIELDS; ++i) {
        if (packet->length - at < 2) return false;
        const size_t length = (size_t)packet->body[at] * 256 + packet->body[at + 1];
        at += 2;
        const size_t limit = i == HH_CATALOG_DEF ? HH_CATALOG_SIZE - 1 : 64;
        if (length > limit || length > packet->length - at || length + 1 > 4096 - used ||
            memchr(packet->body + at, 0, length) || memchr(packet->body + at, '\n', length) ||
            memchr(packet->body + at, '\r', length)) return false;
        fields[i] = length ? storage + used : NULL;
        memcpy(storage + used, packet->body + at, length);
        storage[used + length] = 0;
        used += length + 1;
        at += length;
    }
    return at == packet->length;
}

static bool admission_handshake(NativePeer *peer, const HhWirePacket *packet)
{
    if (!peer->server->admissions || peer->engine < HH_MVGP_FIRST ||
        packet->length != 2 + HH_ADMISSION_IDENTITY) return false;
    memcpy(peer->generation, packet->body + 2, 36);
    memcpy(peer->context, packet->body + 38, 64);
    const CenterConfig *config = peer->server->config;
    const bool allowed = same(config->generation, peer->generation) &&
        same(field(config->manifest, "evaluation_context_id"), peer->context);
    if (allowed) peer->lane = HH_WIRE_ADMISSION;
    else {
        peer->closing = true;
        bufferevent_disable(peer->bev, EV_READ);
    }
    return send_reply(peer, allowed ? 204 : 403, NULL);
}

static bool handshake(NativePeer *peer, HhWirePacket *packet)
{
    if (packet->type != HH_WIRE_HELLO || packet->length < 2 || packet->body[0] != peer->engine) return false;
    const unsigned lane = packet->body[1];
    if (lane == HH_WIRE_ADMISSION) return admission_handshake(peer, packet);
    if (lane == HH_WIRE_WRITER && packet->length == 2) {
        peer->lane = lane;
        return send_reply(peer, 204, NULL);
    }
    if (lane != HH_WIRE_STREAM) return false;
    char storage[4096], scope[65], welcome[448];
    const char *fields[HH_AUTH_FIELDS];
    if (!credentials(packet, fields, storage)) return false;
    json_object *authorization = authorize_live(peer->server, peer->engine, fields, scope);
    int status = 403;
    if (authorization) {
        HhCore *core = peer->server->core;
        const HhTransport transport = {peer, transport_writable, transport_send, transport_close};
        status = core ? hh_core_subscribe(core, transport, peer->engine, scope, fields, authorization, &peer->stream, welcome) : 503;
        json_object_put(authorization);
    }
    if (!send_reply(peer, (unsigned)status, NULL)) return false;
    if (status == 204) {
        peer->lane = lane;
        return transport_send(peer, welcome);
    }
    peer->closing = true;
    bufferevent_disable(peer->bev, EV_READ);
    return true;
}

static bool dispatch_admissions(NativePeer *peer, const HhWirePacket *packet)
{
    if (packet->type < HH_WIRE_RESERVE || packet->type > HH_WIRE_COMPLETE ||
        packet->length <= HH_ADMISSION_NONCE) return false;
    const unsigned char *entries = packet->body + HH_ADMISSION_NONCE;
    const size_t length = packet->length - HH_ADMISSION_NONCE;
    unsigned char ordinals[MVHH_BATCH_SIZE];
    size_t count = 0;
    if (packet->type == HH_WIRE_RESERVE) {
        count = length / HH_ADMISSION_FINGERPRINT;
        if (length % HH_ADMISSION_FINGERPRINT || count > MVHH_BATCH_SIZE) return false;
        for (size_t i = 0; i < count; i++) ordinals[i] = (unsigned char)i;
    } else {
        if (length != HH_ADMISSION_MASK) return false;
        for (size_t i = 0; i < MVHH_BATCH_SIZE; i++)
            if (entries[i / 8] & (1u << (i % 8))) ordinals[count++] = (unsigned char)i;
    }
    if (!count) return false;
    unsigned char reply[MVHH_BATCH_SIZE + 2];
    const int status = hh_archive_admissions(peer->server->admissions, peer->engine, peer->generation,
        peer->context, packet->type, packet->body, entries, ordinals, count, reply + 2);
    if (status != 200) return send_reply(peer, (unsigned)status, NULL);
    reply[0] = 0;
    reply[1] = 200;
    return send_packet(peer, HH_WIRE_RESPONSE, reply, count + 2);
}

static bool dispatch_packet(NativePeer *peer, HhWirePacket *packet)
{
    if (!peer->lane) return handshake(peer, packet);
    if (peer->lane == HH_WIRE_ADMISSION) return dispatch_admissions(peer, packet);
    if (peer->lane != HH_WIRE_WRITER || packet->type < HH_WIRE_ACK || packet->type > HH_WIRE_LINEAGE_RESTORE ||
        packet->length < 36 || memchr(packet->body, 0, 36)) return false;
    char session[37];
    memcpy(session, packet->body, 36);
    session[36] = 0;
    Server *server = peer->server;
    HhCore *core = hh_core_session(server->core, peer->engine, session) ? server->core : NULL;
    json_object *response = NULL;
    const int status = core ? hh_core_post(core, peer->engine, packet->type, (const char *)packet->body + 36,
                                           packet->length - 36, &response) : 409;
    bool ok = send_reply(peer, (unsigned)status, response);
    json_object_put(response);
    return ok;
}

static void native_read(struct bufferevent *bev, void *opaque)
{
    NativePeer *peer = opaque;
    struct evbuffer *input = bufferevent_get_input(bev);
    while (!peer->closing && evbuffer_get_length(input) >= HH_WIRE_HEADER) {
        unsigned char header[HH_WIRE_HEADER];
        if (evbuffer_copyout(input, header, sizeof header) != (ev_ssize_t)sizeof header) break;
        const size_t length = hh_wire_frame(header);
        if (!length || (!peer->lane && (header[4] != HH_WIRE_HELLO || hh_wire_size(header) < 2 || hh_wire_size(header) > 4096))) {
            close_peer(peer);
            return;
        }
        if (evbuffer_get_length(input) < length) return;
        unsigned char *frame = evbuffer_pullup(input, (ev_ssize_t)length);
        if (!frame) break;
        if (!peer->lane) {
            peer->engine = frame[5];
            if (peer->engine >= WORKERS || !peer->server->key_loaded[peer->engine]) break;
            memcpy(peer->wire.key, peer->server->keys[peer->engine], HH_WIRE_TAG);
        }
        HhWirePacket packet = {0};
        if (!hh_wire_decode(&peer->wire, frame, length, &packet)) break;
        evbuffer_drain(input, length);
        const bool ok = dispatch_packet(peer, &packet);
        free(packet.body);
        if (!ok) {
            close_peer(peer);
            return;
        }
        if (peer->lane) {
            const struct timeval write = {30, 0};
            const struct timeval writer_idle = {120, 0};
            bufferevent_set_timeouts(bev, peer->lane != HH_WIRE_STREAM ? &writer_idle : NULL, &write);
        }
        if (evbuffer_get_length(input) < HH_WIRE_HEADER) return;
    }
    if (!peer->closing && evbuffer_get_length(input) >= HH_WIRE_HEADER) close_peer(peer);
}

static void native_write(struct bufferevent *bev, void *opaque)
{
    NativePeer *peer = opaque;
    if (peer->closing && !evbuffer_get_length(bufferevent_get_output(bev))) close_peer(peer);
    else if (peer->stream) hh_core_drained(peer->stream);
}

static void native_event(struct bufferevent *bev, short events, void *opaque)
{
    (void)bev;
    if (events & (BEV_EVENT_EOF | BEV_EVENT_ERROR | BEV_EVENT_TIMEOUT)) close_peer(opaque);
}

static void accept_native(struct evconnlistener *listener, evutil_socket_t fd, struct sockaddr *address, int length, void *opaque)
{
    (void)listener;
    (void)length;
    Server *server = opaque;
    NativePeer *peer = server->peer_count < NATIVE_PEERS ? calloc(1, sizeof *peer) : NULL;
    if (!peer) {
        evutil_closesocket(fd);
        return;
    }
    if (address && address->sa_family == AF_INET) {
        const int yes = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof yes);
    }
    peer->server = server;
    peer->wire.server = true;
    peer->bev = bufferevent_socket_new(server->base, fd, BEV_OPT_CLOSE_ON_FREE);
    if (!peer->bev) {
        evutil_closesocket(fd);
        free(peer);
        return;
    }
    if (RAND_bytes(peer->wire.nonce, sizeof peer->wire.nonce) != 1) {
        bufferevent_free(peer->bev);
        free(peer);
        return;
    }
    peer->next = server->peers;
    server->peers = peer;
    server->peer_count++;
    bufferevent_setcb(peer->bev, native_read, native_write, native_event, peer);
    const struct timeval timeout = {8, 0};
    bufferevent_set_timeouts(peer->bev, &timeout, &timeout);
    bufferevent_setwatermark(peer->bev, EV_READ, 0, HH_WIRE_HEADER + HH_WIRE_MAX + HH_WIRE_TAG);
    unsigned char challenge[HH_WIRE_CHALLENGE];
    hh_wire_challenge(&peer->wire, challenge);
    if (bufferevent_enable(peer->bev, EV_READ | EV_WRITE) || bufferevent_write(peer->bev, challenge, sizeof challenge))
        close_peer(peer);
}

bool center_hints_prepare(void)
{
    if (!hh_archive_prepare()) return false;
    sqlite3 *admissions = hh_archive_open_admission(true);
    sqlite3 *development = admissions ? hh_archive_open_live(true) : NULL;
    const bool ok = admissions && development;
    sqlite3_close(admissions);
    sqlite3_close(development);
    return ok;
}

static void native_error(struct evconnlistener *listener, void *opaque)
{
    (void)listener;
    Server *server = opaque;
    fputs("Command center mvHH listener failed.\n", stderr);
    *server->failed = true;
    event_base_loopbreak(server->base);
}

CenterHints *center_hints_start(struct event_base *base, const CenterConfig *config, bool *failed)
{
    Server *server = calloc(1, sizeof *server);
    if (!server) return NULL;
    server->base = base;
    server->config = config;
    server->failed = failed;
    if (!relay_executable_digest(server->relay_binary)) goto failed;
    for (unsigned i = 0; i < CENTER_WORKERS; ++i) {
        if (!config->keys[i][0]) continue;
        const unsigned worker = HH_MVGP_FIRST + i;
        server->key_loaded[worker] = hh_wire_auth_key(config->keys[i], server->keys[worker]);
        if (!server->key_loaded[worker]) goto failed;
    }
    server->admissions = hh_archive_open_admission(false);
    server->core = server->admissions ? hh_core_new(base, true, server->relay_binary) : NULL;
    if (!server->core) goto failed;
    struct sockaddr_in address = {.sin_family=AF_INET, .sin_addr=config->address, .sin_port=htons(config->hints_port)};
    server->listener = evconnlistener_new_bind(base, accept_native, server,
        LEV_OPT_CLOSE_ON_FREE | LEV_OPT_CLOSE_ON_EXEC | LEV_OPT_REUSEABLE, 32,
        (struct sockaddr *)&address, sizeof address);
    if (!server->listener) goto failed;
    evconnlistener_set_error_cb(server->listener, native_error);
    return server;

failed:
    center_hints_stop(server);
    return NULL;
}

void center_hints_stop(CenterHints *server)
{
    if (!server) return;
    if (server->listener) evconnlistener_free(server->listener);
    while (server->peers) close_peer(server->peers);
    hh_core_free(server->core);
    sqlite3_close(server->admissions);
    OPENSSL_cleanse(server->keys, sizeof server->keys);
    free(server);
}

