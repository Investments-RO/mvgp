#define _GNU_SOURCE
#include "mvgp-fetch.h"
#include "mgen-archive-wire.h"

#include <errno.h>
#include <fcntl.h>
#include <json-c/json.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

enum { POLL_SECONDS = 30, SCOPE_BYTES = 36 + 1 + 64 + 1 };

typedef struct {
    char generation[37], manifest[65], minutes[65], signal[65];
} ContractId;

typedef struct {
    char scope[SCOPE_BYTES], state[PATH_MAX], contract[PATH_MAX], minutes[PATH_MAX], signal[PATH_MAX];
} Run;

typedef struct {
    char worker[PATH_MAX], config[PATH_MAX], state[PATH_MAX], market[PATH_MAX], active[SCOPE_BYTES];
    pid_t worker_pid;
} Supervisor;

typedef enum { PREPARE_FAILED, PREPARE_CURRENT, PREPARE_READY } Preparation;

static volatile sig_atomic_t stopping;
static sigset_t control_signals;

static void request_stop(int signal)
{
    (void)signal;
    stopping = 1;
}

static void child_changed(int signal)
{
    (void)signal;
}

static bool register_signals(void)
{
    struct sigaction stop = {.sa_handler = request_stop};
    struct sigaction child = {.sa_handler = child_changed, .sa_flags = SA_NOCLDSTOP};
    sigemptyset(&stop.sa_mask);
    sigemptyset(&child.sa_mask);
    sigemptyset(&control_signals);
    sigaddset(&control_signals, SIGTERM);
    sigaddset(&control_signals, SIGINT);
    sigaddset(&control_signals, SIGCHLD);
    return !sigaction(SIGTERM, &stop, NULL) && !sigaction(SIGINT, &stop, NULL) &&
           !sigaction(SIGCHLD, &child, NULL);
}

static bool join(char path[PATH_MAX], const char *directory, const char *name)
{
    int n = snprintf(path, PATH_MAX, "%s/%s", directory, name);
    if(n >= 0 && n < PATH_MAX) return true;
    errno = ENAMETOOLONG;
    return false;
}

static bool ensure_directory(const char *path)
{
    if(!mkdir(path, 0700)) return true;
    if(errno != EEXIST) return false;
    struct stat info;
    return !stat(path, &info) && S_ISDIR(info.st_mode);
}

static const char *field(json_object *object, const char *key)
{
    json_object *value = json_object_object_get(object, key);
    if(!json_object_is_type(value, json_type_string)) return NULL;
    const char *text = json_object_get_string(value);
    return strlen(text) == (size_t)json_object_get_string_len(value) ? text : NULL;
}

static bool generation_valid(const char *text)
{
    if(!text || strlen(text) != 36) return false;
    for(size_t i = 0; i < 36; i++) {
        if(i == 8 || i == 13 || i == 18 || i == 23) {
            if(text[i] != '-') return false;
        } else if(!strchr("0123456789abcdef", text[i])) return false;
    }
    return true;
}

static bool read_contract(const char *body, size_t size, ContractId *id)
{
    if(!body || !size || size > INT_MAX || memchr(body, 0, size)) return false;
    json_tokener *parser = json_tokener_new();
    if(!parser) return false;
    json_tokener_set_flags(parser, JSON_TOKENER_STRICT);
    json_object *bundle = json_tokener_parse_ex(parser, body, (int)size);
    const bool parsed = json_tokener_get_error(parser) == json_tokener_success &&
        json_tokener_get_parse_end(parser) == size;
    json_tokener_free(parser);

    json_object *contract = json_object_object_get(bundle, "contract");
    json_object *manifest = json_object_object_get(contract, "experiment_manifest");
    const char *engine = field(contract, "generator");
    const char *generation = field(contract, "generation");
    const char *experiment = field(manifest, "experiment_id");
    const char *digest = field(manifest, "manifest_digest");
    const char *minutes = field(json_object_object_get(bundle, "source"), "file_sha256");
    const char *signal = field(json_object_object_get(contract, "final_validation"), "hourly_sha256");
    const bool ok = parsed && engine && !strcmp(engine, "mvgp") &&
        generation_valid(generation) && experiment && !strcmp(generation, experiment) &&
        mgen_archive_wire_is_hex(digest, 64) && mgen_archive_wire_is_hex(minutes, 64) &&
        mgen_archive_wire_is_hex(signal, 64);
    if(ok) {
        memcpy(id->generation, generation, sizeof id->generation);
        memcpy(id->manifest, digest, sizeof id->manifest);
        memcpy(id->minutes, minutes, sizeof id->minutes);
        memcpy(id->signal, signal, sizeof id->signal);
    }
    json_object_put(bundle);
    return ok;
}

static FILE *stage_file(const char *destination, char temp[PATH_MAX])
{
    int n = snprintf(temp, PATH_MAX, "%s.XXXXXX", destination);
    if(n < 0 || n >= PATH_MAX) {
        errno = ENAMETOOLONG;
        return NULL;
    }
    int fd = mkostemp(temp, O_CLOEXEC);
    if(fd < 0) return NULL;
    FILE *file = fdopen(fd, "wb");
    if(!file) {
        close(fd);
        unlink(temp);
    }
    return file;
}

static bool publish_file(FILE *file, bool ready, const char *temp, const char *destination)
{
    bool ok = ready && !stopping && !fflush(file) && !fsync(fileno(file));
    if(fclose(file)) ok = false;
    if(ok && !stopping && !rename(temp, destination)) return true;
    unlink(temp);
    return false;
}

static bool archive_path(char path[PATH_MAX], const Supervisor *state, const char *digest)
{
    char name[64 + sizeof ".bin"];
    snprintf(name, sizeof name, "%s.bin", digest);
    return join(path, state->market, name);
}

static bool cache_archive(const char *path, const char *digest)
{
    if(mvgp_market_matches(path, digest, &stopping)) return true;
    if(stopping) return false;
    char temp[PATH_MAX];
    FILE *file = stage_file(path, temp);
    if(!file) return false;
    bool ready = mvgp_fetch_market(&mvgp_worker_config, digest, file, &stopping);
    return publish_file(file, ready, temp, path);
}

static bool stage_contract(const Run *run, const char *body, size_t bytes)
{
    if(stopping || !ensure_directory(run->state)) return false;
    char temp[PATH_MAX];
    FILE *file = stage_file(run->contract, temp);
    if(!file) return false;
    return publish_file(file, fwrite(body, 1, bytes, file) == bytes, temp, run->contract);
}

static Preparation prepare_run(const Supervisor *state, Run *run)
{
    size_t bytes;
    ContractId id;
    char *body = mvgp_fetch_contract(&mvgp_worker_config, &bytes, &stopping);
    const bool valid = read_contract(body, bytes, &id);
    free(body);
    if(!valid) return PREPARE_FAILED;
    snprintf(run->scope, sizeof run->scope, "%s-%s", id.generation, id.manifest);
    if(!strcmp(run->scope, state->active)) return PREPARE_CURRENT;
    if(!join(run->state, state->state, run->scope) || !join(run->contract, run->state, "contract.json") ||
       !archive_path(run->minutes, state, id.minutes) || !archive_path(run->signal, state, id.signal) ||
       !cache_archive(run->minutes, id.minutes) ||
       (strcmp(id.minutes, id.signal) && !cache_archive(run->signal, id.signal))) return PREPARE_FAILED;

    ContractId confirmed;
    body = mvgp_fetch_contract(&mvgp_worker_config, &bytes, &stopping);
    const bool ready = read_contract(body, bytes, &confirmed) &&
        !strcmp(confirmed.generation, id.generation) && !strcmp(confirmed.manifest, id.manifest) &&
        !strcmp(confirmed.minutes, id.minutes) && !strcmp(confirmed.signal, id.signal) &&
        stage_contract(run, body, bytes);
    free(body);
    return ready ? PREPARE_READY : PREPARE_FAILED;
}

static bool worker_running(Supervisor *state)
{
    if(!state->worker_pid) return true;
    int status = 0;
    pid_t pid;
    do pid = waitpid(state->worker_pid, &status, WNOHANG); while(pid < 0 && errno == EINTR);
    if(pid == 0) return true;
    state->worker_pid = 0;
    if(pid < 0) perror("Could not monitor the native worker");
    else if(WIFEXITED(status)) fprintf(stderr, "The native worker exited with status %d.\n", WEXITSTATUS(status));
    else if(WIFSIGNALED(status)) fprintf(stderr, "The native worker exited on signal %d.\n", WTERMSIG(status));
    return false;
}

static bool stop_worker(Supervisor *state)
{
    if(!state->worker_pid) return true;
    if(kill(state->worker_pid, SIGTERM) && errno != ESRCH) {
        perror("Could not stop the native worker");
        return false;
    }
    pid_t pid;
    do pid = waitpid(state->worker_pid, NULL, 0); while(pid < 0 && errno == EINTR);
    state->worker_pid = 0;
    if(pid > 0) return true;
    perror("Could not wait for the native worker");
    return false;
}

static void worker_exec(const Supervisor *state, const Run *run, const sigset_t *signals)
{
    struct sigaction reset = {.sa_handler = SIG_DFL};
    sigemptyset(&reset.sa_mask);
    if(!sigaction(SIGTERM, &reset, NULL) && !sigaction(SIGINT, &reset, NULL) &&
       !sigprocmask(SIG_SETMASK, signals, NULL) && !chdir(run->state))
        execl(state->worker, state->worker, run->contract, run->minutes, run->signal, run->state, state->config, (char *)NULL);
    perror("Could not execute the native worker");
    _exit(127);
}

static bool start_worker(Supervisor *state, const Run *run)
{
    sigset_t previous;
    if(sigprocmask(SIG_BLOCK, &control_signals, &previous)) return false;
    if(stopping) return !sigprocmask(SIG_SETMASK, &previous, NULL);
    pid_t pid = fork();
    if(pid == 0) worker_exec(state, run, &previous);
    if(pid > 0) {
        state->worker_pid = pid;
        memcpy(state->active, run->scope, sizeof state->active);
        printf("Starting the native worker for %s.\n", run->scope);
        fflush(stdout);
    } else if(pid < 0) perror("Could not start the native worker");
    return !sigprocmask(SIG_SETMASK, &previous, NULL) && pid >= 0;
}

static bool poll_delay(Supervisor *state)
{
    sigset_t previous;
    if(sigprocmask(SIG_BLOCK, &control_signals, &previous)) return false;
    const bool alive = stopping || worker_running(state);
    const struct timespec delay = {.tv_sec = POLL_SECONDS};
    const int result = alive && !stopping ? pselect(0, NULL, NULL, NULL, &delay, &previous) : 0;
    const int error = errno;
    if(sigprocmask(SIG_SETMASK, &previous, NULL)) return false;
    if(result < 0 && error != EINTR) {
        errno = error;
        perror("Could not wait to refresh the contract");
        return false;
    }
    return alive;
}

static bool supervise(Supervisor *state)
{
    while(!stopping) {
        if(!worker_running(state)) return false;
        Run run = {0};
        Preparation preparation = mvgp_worker_config_load(state->config, NULL)
            ? prepare_run(state, &run) : PREPARE_FAILED;
        OPENSSL_cleanse(mvgp_worker_config.token, sizeof mvgp_worker_config.token);
        if(stopping) break;
        if(preparation == PREPARE_FAILED)
            fprintf(stderr, "Could not prepare the active mvGP contract. Retrying in %d seconds.\n", POLL_SECONDS);
        if(preparation == PREPARE_READY && (!stop_worker(state) || !start_worker(state, &run))) return false;
        if(!poll_delay(state)) return false;
    }
    return true;
}

int main(int argc, char **argv)
{
    if(argc != 3) {
        fprintf(stderr, "Usage: %s RELEASE_DIRECTORY STATE_DIRECTORY\n", argv[0]);
        return 2;
    }
    umask(077);
    Supervisor state = {0};
    char release[PATH_MAX], lockpath[PATH_MAX];
    if(!realpath(argv[1], release) || !realpath(argv[2], state.state) ||
       !join(state.worker, release, "bin/mvgp") || !join(state.config, release, "config.json") ||
       !join(state.market, state.state, "market") || !join(lockpath, state.state, "supervisor.lock") ||
       access(state.worker, X_OK) || access(state.config, R_OK)) {
        perror("The worker release or state directory is incomplete");
        return EXIT_FAILURE;
    }
    int lock = open(lockpath, O_WRONLY | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if(lock < 0 || flock(lock, LOCK_EX | LOCK_NB)) {
        perror("Could not lock the worker state directory");
        if(lock >= 0) close(lock);
        return EXIT_FAILURE;
    }
    bool ok = ensure_directory(state.market) && register_signals();
    if(!ok) perror("Could not initialize the worker supervisor");
    if(ok) ok = supervise(&state);
    bool stopped = stop_worker(&state);
    close(lock);
    return ok && stopped ? EXIT_SUCCESS : EXIT_FAILURE;
}
