#ifndef MGEN_ARCHIVE_WIRE_H
#define MGEN_ARCHIVE_WIRE_H


#include "mgen-engine.h"

#include <limits.h>
#include <openssl/crypto.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define MGEN_ARCHIVE_DOCUMENT_BYTES (8u * 1024u * 1024u)
#define MGEN_ARCHIVE_REUSE_REPLY_BYTES (MGEN_ARCHIVE_DOCUMENT_BYTES + 4096u)

enum {
    MGEN_RPC_PORT = 8667,
    MGEN_ARCHIVE_WIRE_VERSION = 1,
    MGEN_ARCHIVE_OP_INGEST = 1,
    MGEN_ARCHIVE_OP_REPLAY = 2,
    MGEN_ARCHIVE_OP_HISTORY_EXPOSURE = 3,
    MGEN_ARCHIVE_FLAG_GZIP = 1,
    MGEN_ARCHIVE_NONCE_BYTES = 16,
    MGEN_ARCHIVE_MAC_BYTES = 32,
    MGEN_ARCHIVE_REQUEST_OP = 5,
    MGEN_ARCHIVE_REQUEST_ENGINE = 6,
    MGEN_ARCHIVE_REQUEST_FLAGS = 7,
    MGEN_ARCHIVE_REQUEST_TIMESTAMP = 8,
    MGEN_ARCHIVE_REQUEST_NONCE = 16,
    MGEN_ARCHIVE_REQUEST_SIZE = 32,
    MGEN_ARCHIVE_REQUEST_MAC = 36,
    MGEN_ARCHIVE_REQUEST_HEADER = 68,
    MGEN_ARCHIVE_REPLY_STATUS = 6,
    MGEN_ARCHIVE_REPLY_NONCE = 8,
    MGEN_ARCHIVE_REPLY_SIZE = 24,
    MGEN_ARCHIVE_REPLY_MAC = 28,
    MGEN_ARCHIVE_REPLY_HEADER = 60,
};

static inline void mgen_archive_wire_hex(const unsigned char *bytes, size_t length, char *hex)
{
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < length; i++) {
        hex[i * 2] = digits[bytes[i] >> 4];
        hex[i * 2 + 1] = digits[bytes[i] & 15];
    }
    hex[length * 2] = '\0';
}

static inline bool mgen_archive_wire_is_hex(const char *text, size_t length)
{
    return text && strlen(text) == length && strspn(text, "0123456789abcdef") == length;
}

static inline bool mgen_archive_wire_nonce(unsigned char nonce[MGEN_ARCHIVE_NONCE_BYTES])
{
    return RAND_bytes(nonce, MGEN_ARCHIVE_NONCE_BYTES) == 1;
}

static inline bool mgen_archive_wire_digest(const void *body, size_t length, char hex[65])
{
    unsigned char digest[SHA256_DIGEST_LENGTH];
    if ((!body && length) || !SHA256(body ? body : "", length, digest)) return false;
    mgen_archive_wire_hex(digest, sizeof digest, hex);
    return true;
}

static inline bool mgen_archive_wire_matches(const char *expected, const char *received)
{
    return mgen_archive_wire_is_hex(expected, 64) && mgen_archive_wire_is_hex(received, 64) &&
           CRYPTO_memcmp(expected, received, 64) == 0;
}

static inline uint16_t mgen_archive_wire_u16(const unsigned char *bytes)
{
    return (uint16_t)((uint16_t)bytes[0] << 8 | bytes[1]);
}

static inline uint32_t mgen_archive_wire_u32(const unsigned char *bytes)
{
    return (uint32_t)mgen_archive_wire_u16(bytes) << 16 | mgen_archive_wire_u16(bytes + 2);
}

static inline uint64_t mgen_archive_wire_u64(const unsigned char *bytes)
{
    return (uint64_t)mgen_archive_wire_u32(bytes) << 32 | mgen_archive_wire_u32(bytes + 4);
}

static inline void mgen_archive_wire_put_u16(unsigned char *bytes, uint16_t value)
{
    bytes[0] = (unsigned char)(value >> 8);
    bytes[1] = (unsigned char)value;
}

static inline void mgen_archive_wire_put_u32(unsigned char *bytes, uint32_t value)
{
    mgen_archive_wire_put_u16(bytes, (uint16_t)(value >> 16));
    mgen_archive_wire_put_u16(bytes + 2, (uint16_t)value);
}

static inline void mgen_archive_wire_put_u64(unsigned char *bytes, uint64_t value)
{
    mgen_archive_wire_put_u32(bytes, (uint32_t)(value >> 32));
    mgen_archive_wire_put_u32(bytes + 4, (uint32_t)value);
}

static inline bool mgen_archive_wire_mac(const char *key, const unsigned char *frame, size_t prefix,
                                          const void *body, size_t length, unsigned char signature[MGEN_ARCHIVE_MAC_BYTES])
{
    unsigned char message[MGEN_ARCHIVE_REQUEST_MAC + SHA256_DIGEST_LENGTH], calculated[EVP_MAX_MD_SIZE];
    unsigned mac_size = 0;
    size_t key_size = key ? strlen(key) : 0;
    if (!key_size || key_size > INT_MAX || prefix > MGEN_ARCHIVE_REQUEST_MAC || (!body && length)) return false;
    memcpy(message, frame, prefix);
    if (!SHA256(body ? body : "", length, message + prefix) ||
        !HMAC(EVP_sha256(), key, (int)key_size, message, prefix + SHA256_DIGEST_LENGTH, calculated, &mac_size) ||
        mac_size != MGEN_ARCHIVE_MAC_BYTES) return false;
    memcpy(signature, calculated, MGEN_ARCHIVE_MAC_BYTES);
    return true;
}

static inline bool mgen_archive_wire_request_valid(const unsigned char frame[MGEN_ARCHIVE_REQUEST_HEADER])
{
    uint8_t operation = frame[MGEN_ARCHIVE_REQUEST_OP], engine = frame[MGEN_ARCHIVE_REQUEST_ENGINE];
    return !memcmp(frame, "MGAR", 4) && frame[4] == MGEN_ARCHIVE_WIRE_VERSION && operation &&
           engine >= 1 && (engine <= 4 || engine == MVGP_WIRE_ENGINE ||
                           (engine == 5 && operation == MGEN_ARCHIVE_OP_HISTORY_EXPOSURE)) &&
           !(frame[MGEN_ARCHIVE_REQUEST_FLAGS] & ~MGEN_ARCHIVE_FLAG_GZIP) &&
           mgen_archive_wire_u64(frame + MGEN_ARCHIVE_REQUEST_TIMESTAMP) != 0;
}

static inline bool mgen_archive_wire_request(const char *key, uint8_t operation, uint8_t engine, uint8_t flags,
                                               uint64_t timestamp, const unsigned char nonce[MGEN_ARCHIVE_NONCE_BYTES],
                                               const void *body, size_t size, unsigned char frame[MGEN_ARCHIVE_REQUEST_HEADER])
{
    if (size > UINT32_MAX) return false;
    memcpy(frame, "MGAR", 4);
    frame[4] = MGEN_ARCHIVE_WIRE_VERSION;
    frame[MGEN_ARCHIVE_REQUEST_OP] = operation;
    frame[MGEN_ARCHIVE_REQUEST_ENGINE] = engine;
    frame[MGEN_ARCHIVE_REQUEST_FLAGS] = flags;
    mgen_archive_wire_put_u64(frame + MGEN_ARCHIVE_REQUEST_TIMESTAMP, timestamp);
    memcpy(frame + MGEN_ARCHIVE_REQUEST_NONCE, nonce, MGEN_ARCHIVE_NONCE_BYTES);
    mgen_archive_wire_put_u32(frame + MGEN_ARCHIVE_REQUEST_SIZE, (uint32_t)size);
    return mgen_archive_wire_request_valid(frame) &&
           mgen_archive_wire_mac(key, frame, MGEN_ARCHIVE_REQUEST_MAC, body, size, frame + MGEN_ARCHIVE_REQUEST_MAC);
}

static inline bool mgen_archive_wire_request_verify(const char *key, const unsigned char frame[MGEN_ARCHIVE_REQUEST_HEADER],
                                                      const void *body, size_t size)
{
    unsigned char calculated[MGEN_ARCHIVE_MAC_BYTES];
    return mgen_archive_wire_request_valid(frame) && mgen_archive_wire_u32(frame + MGEN_ARCHIVE_REQUEST_SIZE) == size &&
           mgen_archive_wire_mac(key, frame, MGEN_ARCHIVE_REQUEST_MAC, body, size, calculated) &&
           CRYPTO_memcmp(calculated, frame + MGEN_ARCHIVE_REQUEST_MAC, MGEN_ARCHIVE_MAC_BYTES) == 0;
}

static inline bool mgen_archive_wire_reply_valid(const unsigned char frame[MGEN_ARCHIVE_REPLY_HEADER],
                                                   const unsigned char nonce[MGEN_ARCHIVE_NONCE_BYTES])
{
    uint16_t status = mgen_archive_wire_u16(frame + MGEN_ARCHIVE_REPLY_STATUS);
    return !memcmp(frame, "MGAS", 4) && frame[4] == MGEN_ARCHIVE_WIRE_VERSION && !frame[5] &&
           status >= 100 && status <= 599 && !memcmp(frame + MGEN_ARCHIVE_REPLY_NONCE, nonce, MGEN_ARCHIVE_NONCE_BYTES);
}

static inline bool mgen_archive_wire_reply(const char *key, const unsigned char nonce[MGEN_ARCHIVE_NONCE_BYTES],
                                             uint16_t status, const void *body, size_t size,
                                             unsigned char frame[MGEN_ARCHIVE_REPLY_HEADER])
{
    if (size > UINT32_MAX) return false;
    memcpy(frame, "MGAS", 4);
    frame[4] = MGEN_ARCHIVE_WIRE_VERSION;
    frame[5] = 0;
    mgen_archive_wire_put_u16(frame + MGEN_ARCHIVE_REPLY_STATUS, status);
    memcpy(frame + MGEN_ARCHIVE_REPLY_NONCE, nonce, MGEN_ARCHIVE_NONCE_BYTES);
    mgen_archive_wire_put_u32(frame + MGEN_ARCHIVE_REPLY_SIZE, (uint32_t)size);
    return mgen_archive_wire_reply_valid(frame, nonce) &&
           mgen_archive_wire_mac(key, frame, MGEN_ARCHIVE_REPLY_MAC, body, size, frame + MGEN_ARCHIVE_REPLY_MAC);
}

static inline bool mgen_archive_wire_reply_verify(const char *key, const unsigned char frame[MGEN_ARCHIVE_REPLY_HEADER],
                                                    const unsigned char nonce[MGEN_ARCHIVE_NONCE_BYTES],
                                                    const void *body, size_t size)
{
    unsigned char calculated[MGEN_ARCHIVE_MAC_BYTES];
    return mgen_archive_wire_reply_valid(frame, nonce) && mgen_archive_wire_u32(frame + MGEN_ARCHIVE_REPLY_SIZE) == size &&
           mgen_archive_wire_mac(key, frame, MGEN_ARCHIVE_REPLY_MAC, body, size, calculated) &&
           CRYPTO_memcmp(calculated, frame + MGEN_ARCHIVE_REPLY_MAC, MGEN_ARCHIVE_MAC_BYTES) == 0;
}

#endif
