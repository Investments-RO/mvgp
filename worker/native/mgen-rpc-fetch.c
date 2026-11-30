#define _POSIX_C_SOURCE 200809L
#include "mvgp-fetch.h"

#include <openssl/crypto.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv)
{
    if(!((argc == 3 && !strcmp(argv[2], "contract")) || (argc == 4 && !strcmp(argv[2], "market")))) {
        fprintf(stderr, "Usage: %s WORKER_CONFIG {contract | market SHA256}\n", argv[0]);
        return 2;
    }
    if(!mvgp_worker_config_load(argv[1], NULL)) return 1;
    bool ok;
    if(argc == 3) {
        size_t bytes;
        char *reply = mvgp_fetch_contract(&mvgp_worker_config, &bytes, NULL);
        ok = reply && fwrite(reply, 1, bytes, stdout) == bytes;
        free(reply);
    } else {
        ok = mvgp_fetch_market(&mvgp_worker_config, argv[3], stdout, NULL);
    }
    OPENSSL_cleanse(mvgp_worker_config.token, sizeof mvgp_worker_config.token);
    if(!ok || fflush(stdout)) {
        fputs("The native mvGP request failed.\n", stderr);
        return 1;
    }
    return 0;
}
