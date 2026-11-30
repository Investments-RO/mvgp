#define _POSIX_C_SOURCE 200809L
#include "mvgp-fetch.h"
#include "mgen-rpc-client.h"
#include "mgen-rpc-ops.h"

#include <fcntl.h>
#include <inttypes.h>
#include <sys/stat.h>

enum { MARKET_CHUNK = 4 * 1024 * 1024 };

char *mvgp_fetch_contract(const MvgpWorkerConfig *config, size_t *size,
                          const volatile sig_atomic_t *stopping)
{
    unsigned status = 0;
    char *reply = mgen_rpc_request(config->center_host, config->center_port, MGEN_RPC_OP_CONTRACT,
        MVGP_WIRE_ENGINE, 0, config->token, "{}", 2, 1024 * 1024, 30000, stopping, size, &status);
    if(reply && status == 200 && *size) return reply;
    free(reply);
    *size = 0;
    return NULL;
}

static bool finish_digest(EVP_MD_CTX *identity, const char *digest)
{
    unsigned char sha[EVP_MAX_MD_SIZE];
    unsigned bytes = 0;
    if(EVP_DigestFinal_ex(identity, sha, &bytes) != 1 || bytes != SHA256_DIGEST_LENGTH) return false;
    char hex[65];
    mgen_archive_wire_hex(sha, bytes, hex);
    return !strcmp(hex, digest);
}

bool mvgp_fetch_market(const MvgpWorkerConfig *config, const char *digest, FILE *output,
                       const volatile sig_atomic_t *stopping)
{
    MgenRpcPeer peer;
    if(!mgen_archive_wire_is_hex(digest, 64) ||
       !mgen_rpc_peer_init(&peer, config->center_host, config->center_port)) return false;
    EVP_MD_CTX *identity = EVP_MD_CTX_new();
    uint64_t offset = 0;
    bool ok = identity && EVP_DigestInit_ex(identity, EVP_sha256(), NULL) == 1;
    while(ok) {
        char request[160];
        int size = snprintf(request, sizeof request, "{\"sha256\":\"%s\",\"offset\":%" PRIu64 ",\"size\":%d}",
                            digest, offset, MARKET_CHUNK);
        if(size <= 0 || size >= (int)sizeof request) {
            ok = false;
            break;
        }
        unsigned status = 0;
        size_t bytes = 0;
        char *reply = mgen_rpc_call(&peer, MGEN_RPC_OP_MARKET, MVGP_WIRE_ENGINE, 0, config->token,
            request, (size_t)size, MARKET_CHUNK, 45000, stopping, &bytes, &status);
        if(reply && status == 416 && offset && !bytes) {
            free(reply);
            break;
        }
        ok = reply && status == 200 && bytes && offset <= INT64_MAX-bytes &&
             EVP_DigestUpdate(identity, reply, bytes) == 1 && fwrite(reply, 1, bytes, output) == bytes;
        offset += bytes;
        free(reply);
        if(bytes < MARKET_CHUNK) break;
    }
    if(ok) ok = finish_digest(identity, digest);
    EVP_MD_CTX_free(identity);
    mgen_rpc_peer_close(&peer);
    return ok;
}

bool mvgp_market_matches(const char *file, const char *digest, const volatile sig_atomic_t *stopping)
{
    int fd = open(file, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
    if(fd < 0) return false;
    EVP_MD_CTX *identity = EVP_MD_CTX_new();
    struct stat info;
    bool ok = identity && !fstat(fd, &info) && S_ISREG(info.st_mode) && info.st_size > 0 &&
              EVP_DigestInit_ex(identity, EVP_sha256(), NULL) == 1;
    unsigned char block[65536];
    while(ok && (!stopping || !*stopping)) {
        ssize_t bytes = read(fd, block, sizeof block);
        if(bytes < 0 && errno == EINTR) continue;
        if(bytes == 0) break;
        ok = bytes > 0 && EVP_DigestUpdate(identity, block, (size_t)bytes) == 1;
    }
    ok = ok && (!stopping || !*stopping) && finish_digest(identity, digest);
    EVP_MD_CTX_free(identity);
    close(fd);
    return ok;
}
