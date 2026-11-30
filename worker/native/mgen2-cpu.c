#define _GNU_SOURCE
#include "mgen2-cpu.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    dev_t device;
    ino_t inode;
    double quota;
    uint64_t usage_ns;
} GroupCpu;

typedef struct Mgen2CpuSample {
    uint64_t wall_ns, own_ns, total, idle;
    size_t mask_bytes, group_count;
    cpu_set_t *affinity;
    GroupCpu *groups;
} Sample;

static uint64_t clock_ns(clockid_t clock)
{
    struct timespec now;
    if(clock_gettime(clock, &now)) return 0;
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) + now.tv_nsec;
}

static unsigned compute_nodes(const char *directory, const char *prefix)
{
    DIR *dir = opendir(directory);
    if(!dir) return 0;
    const size_t length = strlen(prefix);
    unsigned count = 0;
    struct dirent *item;
    while((item = readdir(dir))) {
        if(strncmp(item->d_name, prefix, length)) continue;
        const char *id = item->d_name + length;
        if(!isdigit((unsigned char)*id) || id[strspn(id, "0123456789")]) continue;
        struct stat info;
        if(!fstatat(dirfd(dir), item->d_name, &info, 0) && S_ISCHR(info.st_mode) &&
           !faccessat(dirfd(dir), item->d_name, R_OK | W_OK, AT_EACCESS)) count++;
    }
    closedir(dir);
    return count;
}

static bool read_affinity(Sample *sample)
{
    for(size_t bits = 128; bits <= INT_MAX / 2; bits *= 2) {
        sample->mask_bytes = CPU_ALLOC_SIZE(bits);
        sample->affinity = CPU_ALLOC(bits);
        if(!sample->affinity) return false;
        CPU_ZERO_S(sample->mask_bytes, sample->affinity);
        if(!sched_getaffinity(getpid(), sample->mask_bytes, sample->affinity)) break;
        int error = errno;
        CPU_FREE(sample->affinity);
        sample->affinity = NULL;
        if(error != EINVAL) return false;
    }
    return sample->affinity != NULL;
}

#if defined(MVGP) || defined(MVGP_FINAL_BUILD)
static bool list_range(const char **list, size_t *first, size_t *last)
{
    const char *start = *list + strspn(*list, " \t");
    if(!isdigit((unsigned char)*start)) return false;
    char *end;
    const unsigned long lower = strtoul(start, &end, 10);
    unsigned long upper = lower;
    if(*end == '-') {
        if(!isdigit((unsigned char)end[1])) return false;
        upper = strtoul(end + 1, &end, 10);
    }
    if(upper < lower || upper > INT_MAX || (*end && *end != ',' && !isspace((unsigned char)*end))) return false;
    *list = *end == ',' ? end + 1 : end;
    *first = lower;
    *last = upper;
    return true;
}

static bool list_contains(const char *list, size_t id)
{
    size_t first, last;
    while(list_range(&list, &first, &last)) {
        if(id >= first && id <= last) return true;
    }
    return false;
}

static bool file_line(const char *path, char **line, size_t *capacity)
{
    FILE *file = fopen(path, "r");
    if(!file) return false;
    const bool read = getline(line, capacity, file) > 0;
    fclose(file);
    return read;
}

static int first_sibling(const Sample *sample, size_t cpu, char **line, size_t *capacity)
{
    char path[96];
    snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%zu/topology/thread_siblings_list", cpu);
    if(!file_line(path, line, capacity) || !list_contains(*line, cpu)) return -1;
    const char *range = *line;
    size_t first, last;
    while(list_range(&range, &first, &last)) {
        for(size_t sibling = first; sibling <= last && sibling <= cpu; sibling++) {
            if(CPU_ISSET_S(sibling, sample->mask_bytes, sample->affinity)) return (int)sibling;
        }
    }
    return -1;
}

static size_t read_cores(const Sample *sample, MvgpCpu *cpus)
{
    const size_t bits = sample->mask_bytes * CHAR_BIT;
    char *line = NULL;
    size_t capacity = 0, cores = 0, count = 0;
    bool measured = true;
    for(size_t cpu = 0; cpu < bits; cpu++) {
        if(!CPU_ISSET_S(cpu, sample->mask_bytes, sample->affinity)) continue;
        const int first = measured ? first_sibling(sample, cpu, &line, &capacity) : -1;
        measured = first >= 0;
        const bool primary = first == (int)cpu;
        cpus[count] = (MvgpCpu){.cpu = (int)cpu, .memory_local = true, .primary = primary};
        count++;
        cores += primary;
    }
    free(line);
    if(measured) return cores;
    for(size_t i = 0; i < count; i++) cpus[i].primary = true;
    return 0;
}

static char *allowed_memory(void)
{
    static const char key[] = "Mems_allowed_list:";
    FILE *file = fopen("/proc/self/status", "r");
    if(!file) return NULL;
    char *line = NULL, *result = NULL;
    size_t capacity = 0;
    while(getline(&line, &capacity, file) > 0) {
        if(strncmp(line, key, sizeof(key) - 1)) continue;
        result = strdup(line + sizeof(key) - 1);
        break;
    }
    free(line);
    fclose(file);
    return result;
}

static int cpu_memory_node(int cpu)
{
    char path[64];
    snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d", cpu);
    DIR *directory = opendir(path);
    if(!directory) return -1;
    int node = -1;
    struct dirent *entry;
    while((entry = readdir(directory))) {
        if(strncmp(entry->d_name, "node", 4) || !isdigit((unsigned char)entry->d_name[4])) continue;
        char *end;
        const unsigned long id = strtoul(entry->d_name + 4, &end, 10);
        if(*end || id > INT_MAX) continue;
        node = (int)id;
        break;
    }
    closedir(directory);
    return node;
}

static bool classify_memory(MvgpCpuTopology *topology)
{
    char *allowed = allowed_memory(), *has_memory = NULL;
    size_t capacity = 0, first, last;
    const char *range = allowed;
    bool measured = allowed && list_range(&range, &first, &last) &&
        file_line("/sys/devices/system/node/has_memory", &has_memory, &capacity);
    range = has_memory;
    measured = measured && list_range(&range, &first, &last);
    for(size_t i = 0; measured && i < topology->count; i++) {
        MvgpCpu *cpu = &topology->cpus[i];
        const int node = cpu_memory_node(cpu->cpu);
        if(node < 0) {
            measured = false;
            break;
        }
        cpu->memory_local = list_contains(allowed, (size_t)node) && list_contains(has_memory, (size_t)node);
    }
    free(has_memory);
    free(allowed);
    if(!measured) {
        for(size_t i = 0; i < topology->count; i++) topology->cpus[i].memory_local = true;
    }
    return measured;
}

static int prefer_cpu(const void *left, const void *right)
{
    const MvgpCpu *a = left, *b = right;
    const int a_rank = 2 * !a->primary + !a->memory_local, b_rank = 2 * !b->primary + !b->memory_local;
    if(a_rank != b_rank) return a_rank - b_rank;
    return (a->cpu > b->cpu) - (a->cpu < b->cpu);
}

bool mvgp_cpu_topology_read(MvgpCpuTopology *topology)
{
    *topology = (MvgpCpuTopology){0};
    Sample sample = {0};
    if(!read_affinity(&sample)) return false;
    const size_t count = CPU_COUNT_S(sample.mask_bytes, sample.affinity);
    MvgpCpu *cpus = count ? calloc(count, sizeof(*cpus)) : NULL;
    const size_t cores = cpus ? read_cores(&sample, cpus) : 0;
    CPU_FREE(sample.affinity);
    if(!cpus) return false;

    *topology = (MvgpCpuTopology){.cpus = cpus, .count = count, .cores = cores};
    const bool measured = cores && classify_memory(topology);
    for(size_t i = 0; i < count; i++) {
        const MvgpCpu *cpu = &cpus[i];
        topology->local_threads += cpu->memory_local;
        topology->local_cores += cores && cpu->primary && cpu->memory_local;
    }
    topology->remote_threads = count - topology->local_threads;
    topology->remote_cores = cores - topology->local_cores;
    topology->asymmetric = measured && topology->local_threads && topology->remote_threads;
    if(topology->asymmetric) qsort(cpus, count, sizeof(*cpus), prefer_cpu);
    return true;
}

void mvgp_cpu_topology_close(MvgpCpuTopology *topology)
{
    free(topology->cpus);
    *topology = (MvgpCpuTopology){0};
}

int mvgp_cpu_start(pthread_t *thread, const MvgpCpu *cpu, void *(*work)(void *), void *context)
{
    const size_t bits = (size_t)cpu->cpu + 1;
    const size_t bytes = CPU_ALLOC_SIZE(bits);
    cpu_set_t *mask = CPU_ALLOC(bits);
    if(!mask) return ENOMEM;
    CPU_ZERO_S(bytes, mask);
    CPU_SET_S(cpu->cpu, bytes, mask);

    pthread_attr_t attributes;
    int error = pthread_attr_init(&attributes);
    if(!error) {
        error = pthread_attr_setaffinity_np(&attributes, bytes, mask);
        if(!error) error = pthread_create(thread, &attributes, work, context);
        pthread_attr_destroy(&attributes);
    }
    CPU_FREE(mask);
    return error;
}
#endif

static bool read_host(Sample *sample)
{
    if(!read_affinity(sample)) return false;
    FILE *file = fopen("/proc/stat", "r");
    if(!file) return false;
    char line[512];
    size_t found = 0;
    while(fgets(line, sizeof(line), file) && !strncmp(line, "cpu", 3)) {
        unsigned cpu;
        unsigned long long user, nice, system, idle, wait, irq, softirq, steal;
        if(sscanf(line, "cpu%u %llu %llu %llu %llu %llu %llu %llu %llu",
                  &cpu, &user, &nice, &system, &idle, &wait, &irq, &softirq, &steal) != 9 ||
           line[3] < '0' || line[3] > '9' || cpu >= sample->mask_bytes * CHAR_BIT ||
           !CPU_ISSET_S(cpu, sample->mask_bytes, sample->affinity)) continue;
        sample->idle += idle + wait;
        sample->total += user + nice + system + idle + wait + irq + softirq + steal;
        found++;
    }
    fclose(file);
    return found && found == (size_t)CPU_COUNT_S(sample->mask_bytes, sample->affinity);
}

static bool read_quota(Sample *sample, const char *dir, bool unified, bool root)
{
    char path[PATH_MAX + 32];
    snprintf(path, sizeof(path), "%s/%s", dir, unified ? "cpu.max" : "cpu.cfs_quota_us");
    FILE *file = fopen(path, "r");
    if(!file) return errno == ENOENT && (unified || root);
    char amount[32];
    unsigned long long period = 0;
    bool parsed = unified ? fscanf(file, "%31s %llu", amount, &period) == 2 :
                            fscanf(file, "%31s", amount) == 1;
    fclose(file);
    if(!parsed) return false;
    if(!strcmp(amount, unified ? "max" : "-1")) return true;
    char *end;
    long long quota = strtoll(amount, &end, 10);
    if(*end || quota <= 0) return false;
    if(!unified) {
        snprintf(path, sizeof(path), "%s/cpu.cfs_period_us", dir);
        file = fopen(path, "r");
        if(!file) return false;
        parsed = fscanf(file, "%llu", &period) == 1;
        fclose(file);
    }
    if(!parsed || !period) return false;

    struct stat info;
    if(stat(dir, &info)) return false;
    snprintf(path, sizeof(path), "%s/%s", dir, unified ? "cpu.stat" : "cpuacct.usage");
    file = fopen(path, "r");
    if(!file) return false;
    unsigned long long usage = 0;
    if(unified) {
        char key[48];
        parsed = false;
        while(fscanf(file, "%47s %llu", key, &usage) == 2) {
            if(!strcmp(key, "usage_usec")) { parsed = true; break; }
        }
        usage *= 1000;
    } else parsed = fscanf(file, "%llu", &usage) == 1;
    fclose(file);
    if(!parsed) return false;
    GroupCpu *groups = realloc(sample->groups, (sample->group_count + 1) * sizeof(*groups));
    if(!groups) return false;
    sample->groups = groups;
    groups[sample->group_count++] = (GroupCpu){info.st_dev, info.st_ino, (double)quota / period, usage};
    return true;
}

static bool read_group_path(char relative[PATH_MAX], bool *unified)
{
    FILE *file = fopen("/proc/self/cgroup", "r");
    if(!file) return false;
    char line[PATH_MAX + 256];
    relative[0] = 0;
    *unified = false;
    while(fgets(line, sizeof(line), file)) {
        char *controllers = strchr(line, ':');
        if(!controllers) continue;
        controllers++;
        char *group = strchr(controllers, ':');
        if(!group) continue;
        *group++ = 0;
        group[strcspn(group, "\n")] = 0;
        if(*group != '/' || strlen(group) >= PATH_MAX) continue;
        if(!*controllers) {
            strcpy(relative, group);
            *unified = true;
            continue;
        }
        char *save = NULL;
        bool cpu = false;
        for(char *token = strtok_r(controllers, ",", &save); token; token = strtok_r(NULL, ",", &save))
            if(!strcmp(token, "cpu")) cpu = true;
        if(cpu) { strcpy(relative, group); *unified = false; break; }
    }
    fclose(file);
    return true;
}

static bool read_groups(Sample *sample)
{
    char relative[PATH_MAX];
    bool unified;
    if(!read_group_path(relative, &unified)) return false;
    if(!relative[0]) return true;
    const char *base = unified ? "/sys/fs/cgroup" : "/sys/fs/cgroup/cpu";
    if(!unified && access(base, F_OK)) base = "/sys/fs/cgroup/cpu,cpuacct";
    char dir[PATH_MAX];
    const size_t root = strlen(base);
    if(snprintf(dir, sizeof(dir), "%s%s", base, strcmp(relative, "/") ? relative : "") >= (int)sizeof(dir)) return false;
    for(;;) {
        bool at_root = dir[root] == 0;
        if(!read_quota(sample, dir, unified, at_root)) return false;
        if(at_root) return true;
        *strrchr(dir, '/') = 0;
    }
}

static double quota_available(const GroupCpu *current, const Sample *prior, double elapsed, double own)
{
    for(size_t i = 0; i < prior->group_count; i++) {
        const GroupCpu *old = &prior->groups[i];
        if(old->device != current->device || old->inode != current->inode) continue;
        if(current->usage_ns < old->usage_ns) break;
        const double group_used = (current->usage_ns - old->usage_ns) / elapsed;
        return fmax(0, current->quota - fmax(0, group_used - own));
    }
    return 0;
}

static void free_sample(Sample *sample)
{
    if(!sample) return;
    CPU_FREE(sample->affinity);
    free(sample->groups);
    free(sample);
}

size_t mgen2_cpu_limit(Mgen2CpuBudget *budget, size_t pool_capacity)
{
    uint64_t now = clock_ns(CLOCK_MONOTONIC);
    if(now && (!budget->gpu_probed || now - budget->last_gpu_ns >= UINT64_C(30000000000))) {
        budget->gpu_nodes = compute_nodes("/dev/dri", "renderD") + compute_nodes("/dev", "nvidia") +
                            compute_nodes("/dev/accel", "accel");
        budget->gpu_probed = true;
        budget->gpu_probes++;
        budget->last_gpu_ns = now;
    }
    Sample *prior = budget->sample;
    if(prior && now >= prior->wall_ns && now - prior->wall_ns < UINT64_C(2000000000)) return budget->limit;
    Sample *current = calloc(1, sizeof(*current));
    budget->limit = 0;
    budget->measured = false;
    budget->available = budget->external = budget->own = 0;
    if(current && now && read_host(current) && read_groups(current)) {
        current->wall_ns = now;
        current->own_ns = clock_ns(CLOCK_PROCESS_CPUTIME_ID);
        if(prior && now > prior->wall_ns && current->own_ns >= prior->own_ns &&
           current->mask_bytes == prior->mask_bytes &&
           CPU_EQUAL_S(current->mask_bytes, current->affinity, prior->affinity) &&
           current->total > prior->total && current->idle >= prior->idle) {
            const double elapsed = (double)(now - prior->wall_ns);
            double cpus = CPU_COUNT_S(current->mask_bytes, current->affinity);
            double idle = cpus * (current->idle - prior->idle) / (current->total - prior->total);
            budget->own = fmin(cpus, (current->own_ns - prior->own_ns) / elapsed);
            budget->external = fmax(0, cpus - idle - budget->own);
            budget->available = cpus - budget->external;
            for(size_t i = 0; i < current->group_count; i++)
                budget->available = fmin(budget->available, quota_available(&current->groups[i], prior, elapsed, budget->own));
#ifdef MVGP
            const double slots = budget->available > 0 ? fmax(1, floor(budget->available)) : 0;
            budget->limit = (size_t)fmin(pool_capacity, slots);
#else
            budget->limit = (size_t)fmin(pool_capacity, fmax(0, floor(budget->available) - 1));
#endif
            budget->measured = true;
            budget->cpu_samples++;
        }
        budget->sample = current;
    } else {
        free_sample(current);
        budget->sample = NULL;
    }
    free_sample(prior);
    return budget->limit;
}

void mgen2_cpu_close(Mgen2CpuBudget *budget)
{
    free_sample(budget->sample);
    *budget = (Mgen2CpuBudget){0};
}
