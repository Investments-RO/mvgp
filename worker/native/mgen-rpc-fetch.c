#define _POSIX_C_SOURCE 200809L
#include "mgen-rpc-client.h"
#include "mgen-rpc-ops.h"
#include "mvgp-worker-config.h"

#include <inttypes.h>

enum { MARKET_CHUNK = 4 * 1024 * 1024 };

static bool fetch_contract(MgenRpcPeer *peer, unsigned engine, const char *key)
{
    unsigned status = 0;
    size_t bytes = 0;
    char *reply = mgen_rpc_call(peer, MGEN_RPC_OP_CONTRACT, (uint8_t)engine, 0,
        key, "{}", 2, 1024*1024, 30000, NULL, &bytes, &status);
    const bool ok = reply && status == 200 && bytes && fwrite(reply, 1, bytes, stdout) == bytes;
    free(reply);
    return ok;
}

static bool fetch_market(MgenRpcPeer *peer, unsigned engine, const char *key, const char *digest)
{
    if(!mgen_archive_wire_is_hex(digest, 64)) return false;
    EVP_MD_CTX *identity = EVP_MD_CTX_new();
    uint64_t offset = 0;
    bool ok = identity && EVP_DigestInit_ex(identity, EVP_sha256(), NULL) == 1;
    while(ok) {
        char request[160];
        int size = snprintf(request, sizeof(request), "{\"sha256\":\"%s\",\"offset\":%" PRIu64 ",\"size\":%d}",
                            digest, offset, MARKET_CHUNK);
        if(size <= 0 || size >= (int)sizeof(request)) {
            ok = false;
            break;
        }
        unsigned status = 0;
        size_t bytes = 0;
        char *reply = mgen_rpc_call(peer, MGEN_RPC_OP_MARKET, (uint8_t)engine, 0, key,
            request, (size_t)size, MARKET_CHUNK, 45000, NULL, &bytes, &status);
        if(reply && status == 416 && offset && !bytes) {
            free(reply);
            break;
        }
        ok = reply && status == 200 && bytes && offset <= INT64_MAX-bytes &&
             EVP_DigestUpdate(identity, reply, bytes) == 1 && fwrite(reply, 1, bytes, stdout) == bytes;
        offset += bytes;
        free(reply);
        if(bytes < MARKET_CHUNK) break;
    }
    if(ok) {
        unsigned char sha[EVP_MAX_MD_SIZE];
        unsigned bytes = 0;
        char text[65];
        ok = EVP_DigestFinal_ex(identity, sha, &bytes) == 1 && bytes == SHA256_DIGEST_LENGTH;
        if(ok) {
            mgen_archive_wire_hex(sha, bytes, text);
            ok = !strcmp(text, digest);
        }
    }
    EVP_MD_CTX_free(identity);
    return ok;
}

int main(int argc, char **argv)
{
    if(!((argc == 3 && !strcmp(argv[2], "contract")) || (argc == 4 && !strcmp(argv[2], "market")))) {
        fprintf(stderr, "Usage: %s WORKER_CONFIG {contract | market SHA256}\n", argv[0]);
        return 2;
    }
    if(!mvgp_worker_config_load(argv[1], NULL)) return 1;
    MgenRpcPeer peer;
    const char *key = mvgp_worker_config.token;
    const bool ready = mgen_rpc_peer_init(&peer, mvgp_worker_config.center_host, mvgp_worker_config.center_port);
    const bool ok = ready && (argc == 3 ? fetch_contract(&peer, MVGP_WIRE_ENGINE, key) :
        fetch_market(&peer, MVGP_WIRE_ENGINE, key, argv[3]));
    mgen_rpc_peer_close(&peer);
    OPENSSL_cleanse(mvgp_worker_config.token, sizeof mvgp_worker_config.token);
    if(!ok || fflush(stdout)) {
        fputs("The native mGen request failed.\n", stderr);
        return 1;
    }
    return 0;
}
