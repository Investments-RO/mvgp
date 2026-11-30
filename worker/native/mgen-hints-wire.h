#ifndef MGEN_HINTS_WIRE_H
#define MGEN_HINTS_WIRE_H

#include <openssl/crypto.h>
#include <openssl/hmac.h>
#include <openssl/sha.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

enum {
    HH_WIRE_PORT = 8666, HH_WIRE_BODY = 786432, HH_WIRE_MAX = HH_WIRE_BODY + 512,
    HH_WIRE_HEADER = 5, HH_WIRE_TAG = 32, HH_WIRE_CHALLENGE = 36,
    HH_WIRE_STREAM = 1, HH_WIRE_WRITER = 2, HH_WIRE_ADMISSION = 3,
    HH_WIRE_HELLO = 1, HH_WIRE_RESPONSE, HH_WIRE_CONTROL, HH_WIRE_HINT,
    HH_WIRE_ACK, HH_WIRE_OFFER, HH_WIRE_ATTEMPT, HH_WIRE_OUTCOME,
    HH_WIRE_OPPORTUNITIES, HH_WIRE_LOCAL_OPERATIONS, HH_WIRE_LINEAGE_RESTORE,
    HH_WIRE_RESERVE, HH_WIRE_RENEW, HH_WIRE_COMPLETE
};
enum { HH_LEGACY_WORKERS = 4, HH_WORKERS = 8, HH_MVGP_FIRST = 4, HH_MVGP_LOCAL = 7,
       HH_LEGACY_EDGES = 0x7bde, HH_MVGP_EDGES = 0x7eee0000,
       HH_ADMISSION_IDENTITY = 100, HH_ADMISSION_NONCE = 16,
       HH_ADMISSION_FINGERPRINT = 32, HH_ADMISSION_MASK = 16 };
enum {
    HH_GEN, HH_POLICY, HH_MINUTES, HH_HOURLY, HH_CONTEXT, HH_COHORT, HH_MODE, HH_SELECTOR,
    HH_INBOX, HH_BINARY, HH_LABELS, HH_FAMILY_WORK, HH_IR, HH_EDGES, HH_CATALOG, HH_CATALOG_DEF, HH_AUTH_FIELDS
};

typedef struct {
    unsigned char key[HH_WIRE_TAG], nonce[HH_WIRE_TAG];
    uint64_t sent, received;
    bool server;
} HhChannel;

typedef struct {
    unsigned type;
    unsigned char *body;
    size_t length;
} HhWirePacket;

static inline const char *hh_worker_name(unsigned slot)
{
    static const char *const names[] = {
        "mgen1", "mgen2", "mgen3", "mgen4", "mvgp-1", "mvgp-2", "mvgp-3", "mvgp-4"
    };
    return slot < HH_WORKERS ? names[slot] : "";
}

static inline const char *hh_worker_engine(unsigned slot)
{
    return slot >= HH_MVGP_FIRST && slot < HH_WORKERS ? "mvgp" : hh_worker_name(slot);
}

static inline int hh_mvgp_slot(const char *instance)
{
    if (!instance) return -1;
    for (unsigned slot = HH_MVGP_FIRST; slot < HH_WORKERS; slot++)
        if (!strcmp(hh_worker_name(slot) + 5, instance)) return (int)slot;
    return -1;
}

static inline bool hh_lstm_worker(unsigned slot)
{
    return slot >= 2 && slot < HH_LEGACY_WORKERS;
}

static inline unsigned hh_edge(unsigned source, unsigned target)
{
    if (source == target || source >= HH_WORKERS || target >= HH_WORKERS) return 0;
    if (source < HH_LEGACY_WORKERS && target < HH_LEGACY_WORKERS)
        return 1u << (source * HH_LEGACY_WORKERS + target);
    if (source < HH_MVGP_FIRST || target < HH_MVGP_FIRST) return 0;
    if (target == HH_MVGP_LOCAL) return 1u << (25 + source - HH_MVGP_FIRST);
    if (source == HH_MVGP_LOCAL) return 1u << (28 + target - HH_MVGP_FIRST);
    return 1u << (16 + (source - HH_MVGP_FIRST) * 3 + target - HH_MVGP_FIRST);
}

static inline unsigned hh_default_edges(unsigned slot)
{
    return slot < HH_MVGP_FIRST ? HH_LEGACY_EDGES : HH_MVGP_EDGES;
}

static inline bool hh_parse_edges(const char *value, unsigned slot, unsigned *edges)
{
    if (!value || !*value || strlen(value) > 10 || strspn(value, "0123456789") != strlen(value)) return false;
    const uint64_t parsed = strtoull(value, NULL, 10);
    if (parsed > UINT32_MAX || ((unsigned)parsed & ~hh_default_edges(slot))) return false;
    *edges = (unsigned)parsed;
    return true;
}

static inline void hh_wire_u32(unsigned char bytes[4], uint32_t value)
{
    bytes[0] = (unsigned char)(value >> 24);
    bytes[1] = (unsigned char)(value >> 16);
    bytes[2] = (unsigned char)(value >> 8);
    bytes[3] = (unsigned char)value;
}

static inline uint32_t hh_wire_size(const unsigned char bytes[4])
{
    return (uint32_t)bytes[0] << 24 | (uint32_t)bytes[1] << 16 | (uint32_t)bytes[2] << 8 | bytes[3];
}

static inline void hh_wire_challenge(const HhChannel *channel, unsigned char bytes[HH_WIRE_CHALLENGE])
{
    memcpy(bytes, "MHH1", 4);
    memcpy(bytes + 4, channel->nonce, HH_WIRE_TAG);
}

static inline bool hh_wire_auth_key(const char *token, unsigned char key[HH_WIRE_TAG])
{
    return token && *token && strlen(token) <= 1024 && SHA256((const unsigned char *)token, strlen(token), key);
}

static inline void hh_wire_mac_prefix(const HhChannel *channel, bool outgoing, unsigned char prefix[41])
{
    memcpy(prefix, channel->nonce, HH_WIRE_TAG);
    prefix[32] = outgoing == channel->server ? 'S' : 'C';
    const uint64_t sequence = outgoing ? channel->sent : channel->received;
    for (size_t i = 0; i < 8; ++i) prefix[33 + i] = (unsigned char)(sequence >> (56 - 8 * i));
}

static inline size_t hh_wire_frame(unsigned char header[HH_WIRE_HEADER])
{
    const uint32_t length = hh_wire_size(header);
    return length <= HH_WIRE_MAX ? HH_WIRE_HEADER + length + HH_WIRE_TAG : 0;
}

static inline unsigned char *hh_wire_encode(HhChannel *channel, unsigned kind, const void *body, size_t length,
                                             size_t *frame_size)
{
    if (!kind || kind > 127 || length > HH_WIRE_MAX || (length && !body) || channel->sent == UINT64_MAX) return NULL;
    unsigned char *compressed = NULL;
    if (kind != HH_WIRE_HELLO && kind != HH_WIRE_RESERVE && length >= 1024) {
        uLongf size = compressBound((uLong)length);
        compressed = malloc(size + 4);
        if (compressed && compress2(compressed + 4, &size, body, (uLong)length, Z_BEST_SPEED) == Z_OK &&
            size + 4 < length) {
            hh_wire_u32(compressed, (uint32_t)length);
            kind |= 128;
            body = compressed;
            length = (size_t)size + 4;
        }
    }
    const size_t span = HH_WIRE_HEADER + length;
    *frame_size = span + HH_WIRE_TAG;
    unsigned char *frame = malloc(41 + *frame_size);
    if (frame) {
        hh_wire_mac_prefix(channel, true, frame);
        hh_wire_u32(frame + 41, (uint32_t)length);
        frame[45] = (unsigned char)kind;
        if (length) memcpy(frame + 46, body, length);
        if (!HMAC(EVP_sha256(), channel->key, HH_WIRE_TAG, frame, 41 + span, frame + 41 + span, NULL)) {
            free(frame);
            frame = NULL;
        } else {
            memmove(frame, frame + 41, *frame_size);
            channel->sent++;
        }
    }
    free(compressed);
    return frame;
}

static inline bool hh_wire_decode(HhChannel *channel, unsigned char *frame, size_t frame_size, HhWirePacket *packet)
{
    if (frame_size < HH_WIRE_HEADER + HH_WIRE_TAG || hh_wire_frame(frame) != frame_size ||
        channel->received == UINT64_MAX) return false;
    const size_t span = frame_size - HH_WIRE_TAG;
    unsigned char *authenticated = malloc(41 + span);
    if (!authenticated) return false;
    hh_wire_mac_prefix(channel, false, authenticated);
    memcpy(authenticated + 41, frame, span);
    unsigned char tag[HH_WIRE_TAG];
    bool ok = HMAC(EVP_sha256(), channel->key, HH_WIRE_TAG, authenticated, 41 + span, tag, NULL) &&
        CRYPTO_memcmp(tag, frame + span, HH_WIRE_TAG) == 0;
    free(authenticated);
    unsigned kind = frame[4];
    size_t length = span - HH_WIRE_HEADER;
    unsigned char *body = frame + HH_WIRE_HEADER;
    if (!ok || !(kind & 127)) return false;
    unsigned char *plain;
    if (kind & 128) {
        if (length <= 4) return false;
        uLongf size = hh_wire_size(body), written = size;
        if (size > HH_WIRE_MAX || !size) return false;
        plain = malloc(size + 1);
        if (!plain) return false;
        uLong available = (uLong)length - 4;
        if (uncompress2(plain, &written, body + 4, &available) != Z_OK || written != size || available != length - 4) {
            free(plain);
            return false;
        }
        kind &= 127;
        length = written;
    } else {
        plain = malloc(length + 1);
        if (!plain) return false;
        memcpy(plain, body, length);
    }
    plain[length] = 0;
    *packet = (HhWirePacket){.type = kind, .body = plain, .length = length};
    channel->received++;
    return true;
}

#endif
