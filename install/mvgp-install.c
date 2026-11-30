#define _GNU_SOURCE
#include "mgen-archive-wire.h"
#include "mgen-hints-wire.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <grp.h>
#include <json-c/json.h>
#include <pwd.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

enum { WORKER_COUNT = 4, TOKEN_BYTES = 64 };
static const char systemd_directory[] = "/etc/systemd/system";

typedef struct {
    const char *account, *prefix, *state, *unit;
    uid_t uid;
    gid_t gid;
    char root[PATH_MAX], release[PATH_MAX];
} Installation;

typedef struct {
    const char *address;
    unsigned rpc_port, hints_port;
    char tokens[WORKER_COUNT][TOKEN_BYTES + 1];
} CenterSettings;

static int usage(void)
{
    fputs("Usage: sudo ./install/mvgp-install center INPUTS [LISTEN_IPV4 ID TOKEN_FILE ...]\n"
          "       sudo ./install/mvgp-install worker CENTER_IPV4 ID TOKEN_FILE [COMPUTE_LIMIT_PCT] [--cuda]\n",
          stderr);
    return 2;
}

static bool problem(const char *message, const char *name)
{
    fprintf(stderr, "%s: %s\n", message, name);
    return false;
}

static bool path(char out[PATH_MAX], const char *directory, const char *name)
{
    const int size = snprintf(out, PATH_MAX, "%s/%s", directory, name);
    return size > 0 && size < PATH_MAX;
}

static bool source_root(char out[PATH_MAX])
{
    const ssize_t size = readlink("/proc/self/exe", out, PATH_MAX - 1);
    if(size < 0 || size == PATH_MAX - 1) return false;
    out[size] = '\0';
    char *file = strrchr(out, '/');
    if(!file) return false;
    *file = '\0';
    char *directory = strrchr(out, '/');
    if(!directory || strcmp(directory + 1, "install")) return false;
    *directory = '\0';
    return true;
}

static bool run(const char *const arguments[], const Installation *identity)
{
    const pid_t child = fork();
    if(child < 0) return problem("Could not start command", arguments[0]);
    if(child == 0) {
        if(identity && (initgroups(identity->account, identity->gid) ||
                       setgid(identity->gid) || setuid(identity->uid))) {
            perror("Could not become the mvGP service account");
            _exit(126);
        }
        execvp(arguments[0], (char *const *)arguments);
        perror(arguments[0]);
        _exit(127);
    }
    int status;
    pid_t waited;
    do { waited = waitpid(child, &status, 0); } while(waited < 0 && errno == EINTR);
    return waited == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static bool account(Installation *install)
{
    const struct passwd *user = getpwnam(install->account);
    if(!user) {
        const char *const create[] = {"useradd", "--system", "--user-group", "--no-create-home",
            "--home-dir", install->state, "--shell", "/usr/sbin/nologin", install->account, NULL};
        if(!run(create, NULL)) return false;
        user = getpwnam(install->account);
    }
    const struct group *group = getgrnam(install->account);
    if(!user || !group || !user->pw_uid || !user->pw_gid || user->pw_gid != group->gr_gid)
        return problem("Invalid mvGP service account", install->account);
    install->uid = user->pw_uid;
    install->gid = user->pw_gid;
    return true;
}

static bool directory(const char *name, mode_t mode, uid_t owner, gid_t group)
{
    if(mkdir(name, mode) && errno != EEXIST) return problem("Could not create directory", name);
    const int fd = open(name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    const bool ok = fd >= 0 && fchown(fd, owner, group) == 0 && fchmod(fd, mode) == 0;
    if(fd >= 0) close(fd);
    return ok || problem("Could not secure directory", name);
}

static int remove_entry(const char *name, const struct stat *info, int type, struct FTW *walk)
{
    (void)info;
    (void)type;
    (void)walk;
    return remove(name);
}

static bool remove_tree(const char *name)
{
    return nftw(name, remove_entry, 16, FTW_DEPTH | FTW_PHYS) == 0 ||
           problem("Could not remove staged files", name);
}

static int regular_file(const char *name)
{
    int fd = open(name, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if(fd < 0) return -1;
    struct stat file;
    if(fstat(fd, &file) == 0 && S_ISREG(file.st_mode)) return fd;
    close(fd);
    return -1;
}

static bool write_bytes(int fd, const void *buffer, size_t size)
{
    const char *bytes = buffer;
    while(size) {
        const ssize_t count = write(fd, bytes, size);
        if(count < 0 && errno == EINTR) continue;
        if(count <= 0) return false;
        bytes += count;
        size -= (size_t)count;
    }
    return true;
}

static bool copy_bytes(int output, const char *source)
{
    const int input = regular_file(source);
    if(input < 0) return problem("Could not read input file", source);
    char buffer[65536];
    bool ok = true;
    while(ok) {
        const ssize_t count = read(input, buffer, sizeof buffer);
        if(count < 0 && errno == EINTR) continue;
        if(!count) break;
        ok = count > 0 && write_bytes(output, buffer, (size_t)count);
    }
    close(input);
    return ok;
}

static int new_file(const char *name, mode_t mode, gid_t group)
{
    const int fd = open(name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, mode);
    if(fd < 0) return -1;
    if(fchown(fd, 0, group) == 0 && fchmod(fd, mode) == 0) return fd;
    close(fd);
    unlink(name);
    return -1;
}

static bool finish_file(int fd, const char *name, bool ok)
{
    if(ok) ok = fsync(fd) == 0;
    if(close(fd)) ok = false;
    if(!ok) unlink(name);
    return ok || problem("Could not write file", name);
}

static bool copy_file(const char *source, const char *target, mode_t mode, gid_t group)
{
    const int fd = new_file(target, mode, group);
    if(fd < 0) return problem("Could not create file", target);
    return finish_file(fd, target, copy_bytes(fd, source));
}

static bool write_file(const char *name, const void *data, size_t size, mode_t mode, gid_t group)
{
    const int fd = new_file(name, mode, group);
    if(fd < 0) return problem("Could not create file", name);
    return finish_file(fd, name, write_bytes(fd, data, size));
}

static bool load_token(const char *source, char token[TOKEN_BYTES + 1])
{
    const int fd = regular_file(source);
    if(fd < 0) return problem("Could not read token file", source);
    char bytes[TOKEN_BYTES + 2] = {0};
    size_t used = 0;
    bool ok = true;
    while(used < sizeof bytes) {
        const ssize_t count = read(fd, bytes + used, sizeof bytes - used);
        if(count < 0 && errno == EINTR) continue;
        if(count <= 0) { ok = count == 0; break; }
        used += (size_t)count;
    }
    close(fd);
    ok = ok && (used == TOKEN_BYTES || (used == TOKEN_BYTES + 1 && bytes[TOKEN_BYTES] == '\n'));
    bytes[TOKEN_BYTES] = '\0';
    ok = ok && mgen_archive_wire_is_hex(bytes, TOKEN_BYTES);
    if(ok) memcpy(token, bytes, TOKEN_BYTES + 1);
    OPENSSL_cleanse(bytes, sizeof bytes);
    return ok || problem("Expected a 64-character lowercase hexadecimal token", source);
}

static bool save_token(const char *target, const char token[TOKEN_BYTES + 1], gid_t group)
{
    char data[TOKEN_BYTES + 1];
    memcpy(data, token, TOKEN_BYTES);
    data[TOKEN_BYTES] = '\n';
    const bool ok = write_file(target, data, sizeof data, 0640, group);
    OPENSSL_cleanse(data, sizeof data);
    return ok;
}

static int worker_index(const char *id)
{
    return id && id[0] >= '1' && id[0] <= '4' && !id[1] ? id[0] - '1' : -1;
}

static bool add_token(CenterSettings *settings, const char *id, const char *source)
{
    const int index = worker_index(id);
    if(index < 0 || settings->tokens[index][0])
        return problem("Expected a distinct worker ID between 1 and 4", id);
    if(!load_token(source, settings->tokens[index])) return false;
    for(int i = 0; i < WORKER_COUNT; ++i) {
        if(i != index && !CRYPTO_memcmp(settings->tokens[i], settings->tokens[index], TOKEN_BYTES))
            return problem("Worker tokens must be distinct for each ID", id);
    }
    return true;
}

static const char *text(json_object *object, const char *name)
{
    json_object *value = json_object_object_get(object, name);
    if(!json_object_is_type(value, json_type_string)) return NULL;
    const char *string = json_object_get_string(value);
    return strlen(string) == (size_t)json_object_get_string_len(value) ? string : NULL;
}

static bool put(json_object *object, const char *name, json_object *value)
{
    if(value && json_object_object_add(object, name, value) == 0) return true;
    json_object_put(value);
    return false;
}

static bool save_config(const Installation *install, json_object *config)
{
    char name[PATH_MAX];
    size_t size = 0;
    const char *data = json_object_to_json_string_length(config, JSON_C_TO_STRING_PRETTY, &size);
    return data && path(name, install->release, "config.json") && write_file(name, data, size, 0640, install->gid);
}

static json_object *load_config(const char *name)
{
    const int fd = regular_file(name);
    if(fd < 0) return NULL;
    struct stat info;
    json_object *object = fstat(fd, &info) == 0 && info.st_size > 0 && info.st_size <= 1024 * 1024 ?
        json_object_from_fd_ex(fd, 128) : NULL;
    close(fd);
    if(json_object_is_type(object, json_type_object)) return object;
    json_object_put(object);
    return NULL;
}

static bool port(json_object *object, const char *name, unsigned *value)
{
    json_object *field = json_object_object_get(object, name);
    if(!json_object_is_type(field, json_type_int)) return false;
    const int64_t number = json_object_get_int64(field);
    if(number < 1 || number > UINT16_MAX) return false;
    *value = (unsigned)number;
    return true;
}

static bool ipv4(const char *address)
{
    struct in_addr ip;
    return address && inet_pton(AF_INET, address, &ip) == 1;
}

static bool center_settings(CenterSettings *settings, json_object *previous, int count, char **args)
{
    if(count) {
        settings->address = args[0];
        for(int i = 1; i < count; i += 2)
            if(!add_token(settings, args[i], args[i + 1])) return false;
    } else {
        settings->address = text(previous, "listen");
        json_object *workers = json_object_object_get(previous, "workers");
        if(!port(previous, "rpc_port", &settings->rpc_port) || !port(previous, "hints_port", &settings->hints_port) ||
           settings->rpc_port == settings->hints_port ||
           !json_object_is_type(workers, json_type_object) || !json_object_object_length(workers)) return false;
        json_object_object_foreach(workers, id, value) {
            (void)value;
            const char *token = text(workers, id);
            if(!token || token[0] != '/' || !add_token(settings, id, token)) return false;
        }
    }
    return ipv4(settings->address) || problem("Expected a center IPv4 address", settings->address ? settings->address : "");
}

static bool copy_archive(const Installation *install, const char *inputs, const char *market, const char *digest)
{
    char name[69], source[PATH_MAX], target[PATH_MAX];
    snprintf(name, sizeof name, "%s.bin", digest);
    return path(source, inputs, name) && path(target, market, name) && copy_file(source, target, 0640, install->gid);
}

static bool stage_bundle(const Installation *install, const char *inputs, const char *market, const char *bundle)
{
    char source[PATH_MAX];
    if(!path(source, inputs, "contract.json")) return false;
    json_object *document = load_config(source);
    json_object *contract = json_object_object_get(document, "contract");
    const char *generator = text(contract, "generator");
    const char *minutes = text(json_object_object_get(document, "source"), "file_sha256");
    const char *signal = text(json_object_object_get(contract, "final_validation"), "hourly_sha256");
    bool ok = generator && !strcmp(generator, "mvgp") &&
        mgen_archive_wire_is_hex(minutes, 64) && mgen_archive_wire_is_hex(signal, 64);
    if(ok) ok = copy_file(source, bundle, 0640, install->gid) &&
        copy_archive(install, inputs, market, minutes) &&
        (!strcmp(minutes, signal) || copy_archive(install, inputs, market, signal));
    else problem("Expected an mvGP contract with both archive SHA-256 digests", source);
    json_object_put(document);
    return ok;
}

static bool center_config(const Installation *install, const CenterSettings *settings, const char *market,
                          const char *bundle, const char *tokens)
{
    json_object *config = json_object_new_object(), *workers = json_object_new_object();
    bool ok = config && workers &&
        put(config, "listen", json_object_new_string(settings->address)) &&
        put(config, "rpc_port", json_object_new_int((int)settings->rpc_port)) &&
        put(config, "hints_port", json_object_new_int((int)settings->hints_port)) &&
        put(config, "contract", json_object_new_string(bundle)) &&
        put(config, "market_dir", json_object_new_string(market)) &&
        put(config, "state_dir", json_object_new_string(install->state));
    for(int i = 0; ok && i < WORKER_COUNT; ++i) {
        if(!settings->tokens[i][0]) continue;
        const char id[] = {(char)('1' + i), '\0'};
        char token[PATH_MAX];
        ok = path(token, tokens, id) && save_token(token, settings->tokens[i], install->gid) &&
            put(workers, id, json_object_new_string(token));
    }
    if(ok) ok = put(config, "workers", json_object_get(workers)) && save_config(install, config);
    json_object_put(workers);
    json_object_put(config);
    return ok;
}

static bool stage_center(const Installation *install, int count, char **args)
{
    char inputs[PATH_MAX], previous_file[PATH_MAX], market[PATH_MAX], tokens[PATH_MAX], bundle[PATH_MAX];
    char source[PATH_MAX], built[PATH_MAX], binary[PATH_MAX], config[PATH_MAX];
    if(!realpath(args[0], inputs)) return problem("Could not resolve the prepared input directory", args[0]);
    if(!path(previous_file, install->prefix, "current/config.json") ||
       !path(market, install->release, "market") || !path(tokens, install->release, "tokens") ||
       !path(bundle, install->release, "contract.json") || !path(source, install->root, "center") ||
       !path(built, source, "mvgp-center") || !path(binary, install->release, "mvgp-center") ||
       !path(config, install->release, "config.json")) return false;
    json_object *previous = count == 1 ? load_config(previous_file) : NULL;
    if(count == 1 && !previous)
        return problem("Install the command center with its address and worker tokens first", previous_file);
    CenterSettings settings = {.rpc_port=MGEN_RPC_PORT, .hints_port=HH_WIRE_PORT};
    bool ok = center_settings(&settings, previous, count - 1, args + 1) &&
        directory(market, 0750, 0, install->gid) && directory(tokens, 0750, 0, install->gid) &&
        stage_bundle(install, inputs, market, bundle) && center_config(install, &settings, market, bundle, tokens);
    OPENSSL_cleanse(settings.tokens, sizeof settings.tokens);
    json_object_put(previous);
    const char *const build[] = {"make", "-C", source, NULL};
    const char *const prepare[] = {binary, "prepare", config, NULL};
    if(ok) ok = run(build, NULL) && copy_file(built, binary, 0755, 0) && run(prepare, install);
    return ok;
}

static bool compute_settings(const Installation *install, long limit)
{
    char name[PATH_MAX], data[80] = "[Service]\n";
    if(limit < 100) {
        const long processors = sysconf(_SC_NPROCESSORS_ONLN);
        if(processors < 1 || processors > LONG_MAX / limit) return false;
        const int size = snprintf(data, sizeof data, "[Service]\nCPUQuota=%ld%%\n", processors * limit);
        if(size <= 0 || (size_t)size >= sizeof data) return false;
    }
    return path(name, install->release, "compute.conf") && write_file(name, data, strlen(data), 0640, install->gid);
}

static bool worker_config(const Installation *install, char **args, long limit)
{
    char token_path[PATH_MAX], token[TOKEN_BYTES + 1] = {0};
    bool ok = path(token_path, install->release, "worker.token") && load_token(args[2], token) &&
        save_token(token_path, token, install->gid);
    OPENSSL_cleanse(token, sizeof token);
    if(!ok) return false;
    json_object *config = json_object_new_object();
    ok = config && put(config, "center_host", json_object_new_string(args[0])) &&
        put(config, "center_port", json_object_new_int(MGEN_RPC_PORT)) &&
        put(config, "hints_port", json_object_new_int(HH_WIRE_PORT)) &&
        put(config, "worker_id", json_object_new_string(args[1])) &&
        put(config, "token_file", json_object_new_string(token_path)) &&
        put(config, "compute_limit_pct", json_object_new_int((int)limit)) &&
        save_config(install, config);
    json_object_put(config);
    return ok;
}

static bool stage_worker(const Installation *install, int count, char **args, bool cuda)
{
    const char *amount = count == 4 ? args[3] : "100";
    if(!ipv4(args[0])) return problem("Expected a center IPv4 address", args[0]);
    if(worker_index(args[1]) < 0) return problem("Expected a worker ID between 1 and 4", args[1]);
    if(amount[0] < '1' || amount[0] > '9' || strlen(amount) > 3 || amount[strspn(amount, "0123456789")])
        return problem("Expected an integer compute limit between 1 and 100", amount);
    const long limit = strtol(amount, NULL, 10);
    if(limit > 100) return problem("Expected an integer compute limit between 1 and 100", amount);

    char source[PATH_MAX], build[PATH_MAX], bin[PATH_MAX], assignment[PATH_MAX + 11];
    if(!path(source, install->root, "worker") || !path(build, install->release, "build") ||
       !path(bin, install->release, "bin")) return false;
    snprintf(assignment, sizeof assignment, "BUILD_DIR=%s", build);
    const char *const command[] = {"make", "-C", source, assignment, "all", cuda ? "cuda" : NULL, NULL};
    if(!worker_config(install, args, limit) || !compute_settings(install, limit) ||
       !run(command, NULL) || !directory(bin, 0755, 0, 0)) return false;
    const char *const files[] = {"mvgp", "mvgp-fetch", "mvgp-supervisor", "mvgp-cuda.so"};
    const size_t total = sizeof files / sizeof *files - (size_t)!cuda;
    for(size_t i = 0; i < total; ++i) {
        char from[PATH_MAX], to[PATH_MAX];
        if(!path(from, build, files[i]) || !path(to, bin, files[i]) || !copy_file(from, to, 0755, 0)) return false;
    }
    return remove_tree(build);
}

static bool read_link(const char *name, char target[PATH_MAX])
{
    const ssize_t length = readlink(name, target, PATH_MAX - 1);
    if(length < 0 && errno == ENOENT) {
        target[0] = '\0';
        return true;
    }
    if(length < 0 || length == PATH_MAX - 1) return problem("Could not read release link", name);
    target[length] = '\0';
    return true;
}

static bool switch_link(const char *link, const char *temporary, const char *target)
{
    if(symlink(target, temporary)) return problem("Could not stage release link", temporary);
    if(rename(temporary, link) == 0) return true;
    unlink(temporary);
    return problem("Could not activate release link", link);
}

static bool unit_file(const char *source, const char *target)
{
    char temporary[PATH_MAX];
    if(!path(temporary, systemd_directory, ".mvgp-unit.XXXXXXXX")) return false;
    const int fd = mkostemp(temporary, O_CLOEXEC);
    if(fd < 0) return problem("Could not stage the systemd unit", target);
    if(!finish_file(fd, temporary, copy_bytes(fd, source) && fchmod(fd, 0644) == 0)) return false;
    if(rename(temporary, target) == 0) return true;
    unlink(temporary);
    return problem("Could not install the systemd unit", target);
}

static bool worker_dropin(const Installation *install, char name[PATH_MAX], bool *created)
{
    char directory_name[PATH_MAX], target[PATH_MAX], previous[PATH_MAX];
    if(!path(directory_name, systemd_directory, "mvgp-worker.service.d") ||
       !directory(directory_name, 0755, 0, 0) || !path(name, directory_name, "compute.conf") ||
       !path(target, install->prefix, "current/compute.conf") || !read_link(name, previous)) return false;
    if(*previous) return !strcmp(previous, target) || problem("Unexpected worker compute link", name);
    if(symlink(target, name)) return problem("Could not install worker compute link", name);
    *created = true;
    return true;
}

static bool activate(const Installation *install, bool center, bool *keep)
{
    char current[PATH_MAX], next[PATH_MAX], previous[PATH_MAX], source[PATH_MAX], target[PATH_MAX], backup[PATH_MAX];
    char unit_source[PATH_MAX], dropin[PATH_MAX], next_name[80];
    const char *suffix = strrchr(install->release, '.');
    if(!suffix) return false;
    snprintf(next_name, sizeof next_name, ".current%s", suffix);
    if(!path(current, install->prefix, "current") || !path(next, install->prefix, next_name) ||
       !read_link(current, previous) || !path(source, install->root, "install") ||
       !path(unit_source, source, install->unit) || !path(target, systemd_directory, install->unit) ||
       !path(backup, install->release, ".previous.service")) return false;
    struct stat info;
    const int found = lstat(target, &info);
    const bool old_unit = found == 0;
    if((!old_unit && errno != ENOENT) ||
       (old_unit && (!S_ISREG(info.st_mode) || !copy_file(target, backup, 0600, 0)))) return false;

    const char *const stop[] = {"systemctl", "stop", install->unit, NULL};
    const char *const reload[] = {"systemctl", "daemon-reload", NULL};
    const char *const enable[] = {"systemctl", "enable", "--now", install->unit, NULL};
    const char *const start[] = {"systemctl", "start", install->unit, NULL};
    const char *const disable[] = {"systemctl", "disable", "--now", install->unit, NULL};
    if(*previous && !run(stop, NULL)) return problem("Could not stop service before activation", install->unit);
    bool new_dropin = false;
    const bool dropin_ready = center || worker_dropin(install, dropin, &new_dropin);
    const bool unit_changed = dropin_ready && unit_file(unit_source, target);
    const bool switched = unit_changed && switch_link(current, next, install->release);
    *keep = switched;
    const bool reloaded = switched && run(reload, NULL);
    if(reloaded && run(enable, NULL)) {
        if(old_unit) unlink(backup);
        return true;
    }

    bool recovered = true;
    if(reloaded) recovered = run(*previous ? stop : disable, NULL);
    if(switched) {
        const bool link = *previous ? switch_link(current, next, previous) : unlink(current) == 0;
        *keep = !link;
        recovered = link && recovered;
    }
    if(unit_changed) {
        const bool unit = old_unit ? unit_file(backup, target) : unlink(target) == 0;
        recovered = unit && recovered;
    }
    if(new_dropin && unlink(dropin)) recovered = false;
    if(unit_changed || new_dropin) recovered = run(reload, NULL) && recovered;
    if(*previous && !*keep) recovered = run(start, NULL) && recovered;
    if(!recovered) problem("Could not fully restore the previous systemd release", install->unit);
    return problem("Could not activate service", install->unit);
}

int main(int argc, char **argv)
{
    if(argc < 3) return usage();
    const bool center = !strcmp(argv[1], "center");
    if(!center && strcmp(argv[1], "worker")) return usage();
    int count = argc - 2;
    const bool cuda = !center && !strcmp(argv[argc - 1], "--cuda");
    if(cuda) --count;
    if(center ? count != 1 && (count < 4 || count > 10 || count % 2) : count < 3 || count > 4) return usage();
    if(geteuid() != 0) {
        fputs("The installer requires root.\n", stderr);
        return EXIT_FAILURE;
    }
    umask(0077);
    Installation install = center ?
        (Installation){.account="mvgp-center", .prefix="/opt/mvgp/center", .state="/var/lib/mvgp-center", .unit="mvgp-center.service"} :
        (Installation){.account="mvgp-worker", .prefix="/opt/mvgp/worker", .state="/var/lib/mvgp-worker", .unit="mvgp-worker.service"};
    if(!source_root(install.root)) {
        fputs("Run mvgp-install from the install directory of the source checkout.\n", stderr);
        return EXIT_FAILURE;
    }
    char lock_name[PATH_MAX];
    if(!directory("/opt/mvgp", 0755, 0, 0) || !directory(install.prefix, 0755, 0, 0) ||
       !path(lock_name, install.prefix, "install.lock") || !path(install.release, install.prefix, "release.XXXXXXXX"))
        return EXIT_FAILURE;
    const int lock = open(lock_name, O_WRONLY | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if(lock < 0 || flock(lock, LOCK_EX)) {
        problem("Could not lock installation", lock_name);
        if(lock >= 0) close(lock);
        return EXIT_FAILURE;
    }
    bool ok = account(&install) && directory(install.state, 0700, install.uid, install.gid);
    bool staged = false, keep = false;
    if(ok) {
        staged = mkdtemp(install.release) != NULL;
        ok = staged && directory(install.release, 0750, 0, install.gid);
    }
    if(ok) ok = center ? stage_center(&install, count, argv + 2) : stage_worker(&install, count, argv + 2, cuda);
    if(ok) ok = activate(&install, center, &keep);
    if(staged && !keep) remove_tree(install.release);
    close(lock);
    if(!ok) {
        problem("Installation failed", install.unit);
        return EXIT_FAILURE;
    }
    printf("Installed %s\n", install.unit);
    return EXIT_SUCCESS;
}
