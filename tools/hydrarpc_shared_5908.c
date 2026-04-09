#define _GNU_SOURCE

#include <cpuid.h>
#include <errno.h>
#include <gem5/m5ops.h>
#include <inttypes.h>
#include <linux/mempolicy.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <x86intrin.h>

#include "hydrarpc_app_runtime.h"

#define CACHELINE_SIZE 64u
#define NOTIFY_SLOT_SIZE 64u
#define MAX_TOURNAMENT_DEPTH 64u
#define DEFAULT_REQUEST_DENSITY_PCT 100u
#define DEFAULT_SPARSE_SEND_GAP_NS 20000u

struct NotifyQueueSlot {
    volatile uint64_t word;
    volatile uint64_t meta;
} __attribute__((aligned(NOTIFY_SLOT_SIZE)));

struct CachelineWord {
    volatile uint64_t value;
    uint8_t padding[CACHELINE_SIZE - sizeof(uint64_t)];
} __attribute__((aligned(CACHELINE_SIZE)));

struct PetersonNode {
    struct CachelineWord flag[2];
    struct CachelineWord victim;
} __attribute__((aligned(CACHELINE_SIZE)));

struct PayloadLengthPlan {
    uint64_t min_size;
    uint64_t max_size;
};

struct SharedRequestState {
    volatile struct NotifyQueueSlot *request_queue;
    struct PetersonNode *request_lock_nodes;
    volatile uint64_t *request_produce_seq;
    uint64_t lock_leaf_count;
};

struct Connection {
    volatile struct NotifyQueueSlot *response_queue;
    uint8_t *request_data_area;
    uint8_t *response_data_area;
};

struct RequestTimingData {
    uint64_t *client_req_start_ts_ns;
    uint64_t *client_resp_done_ts_ns;
    uint64_t *server_req_observe_ts_ns;
    uint64_t *server_exec_done_ts_ns;
    uint64_t *server_resp_done_ts_ns;
    uint64_t *server_loop_start_ts_ns;
};

struct SharedControl {
    volatile uint64_t ready_count;
    volatile uint64_t start_flag;
    volatile uint64_t first_response_count;
    volatile int rc;
};

_Static_assert(sizeof(struct NotifyQueueSlot) == NOTIFY_SLOT_SIZE,
               "NotifyQueueSlot must occupy exactly one 16B slot");
_Static_assert(sizeof(struct CachelineWord) == CACHELINE_SIZE,
               "CachelineWord must occupy exactly one cacheline");

static inline uint64_t
round_up_u64(uint64_t value, uint64_t align)
{
    return ((value + align - 1u) / align) * align;
}

static uint64_t
page_size_u64(void)
{
    long page_size = sysconf(_SC_PAGESIZE);

    if (page_size <= 0)
        return 4096u;

    return (uint64_t)page_size;
}

static size_t
shared_mapping_size(size_t size)
{
    return (size_t)round_up_u64((uint64_t)size, page_size_u64());
}

static void *
alloc_shared_mapping(size_t size)
{
    void *ptr = mmap(NULL,
                     shared_mapping_size(size),
                     PROT_READ | PROT_WRITE,
                     MAP_SHARED | MAP_ANONYMOUS,
                     -1,
                     0);

    if (ptr == MAP_FAILED) {
        fprintf(stderr, "shared allocation failed for %zu bytes: %s\n",
                size,
                strerror(errno));
        exit(1);
    }

    return ptr;
}

static void *
alloc_shared_zeroed(size_t size)
{
    void *ptr = alloc_shared_mapping(size);

    memset(ptr, 0, shared_mapping_size(size));
    return ptr;
}

static void
bind_mapping_to_node_or_die(void *ptr, size_t size, int node)
{
    unsigned long nodemask = 0;
    long rc = 0;

    if (node < 0 || node >= (int)(sizeof(nodemask) * 8u)) {
        fprintf(stderr, "invalid numa node: %d\n", node);
        exit(2);
    }

    nodemask = 1ul << node;
    rc = syscall(SYS_mbind,
                 ptr,
                 shared_mapping_size(size),
                 MPOL_BIND,
                 &nodemask,
                 sizeof(nodemask) * 8u,
                 MPOL_MF_MOVE | MPOL_MF_STRICT);
    if (rc != 0) {
        fprintf(stderr, "mbind to node %d failed: %s\n", node, strerror(errno));
        exit(1);
    }
}

static void *
alloc_shared_cxl(size_t size, int cxl_node)
{
    void *ptr = alloc_shared_mapping(size);

    bind_mapping_to_node_or_die(ptr, size, cxl_node);
    return ptr;
}

static inline int
pin_to_cpu(int cpu_id)
{
    cpu_set_t cpu_set;

    CPU_ZERO(&cpu_set);
    CPU_SET(cpu_id, &cpu_set);
    return sched_setaffinity(0, sizeof(cpu_set), &cpu_set);
}

static inline uint64_t
m5_rpns_ns(void)
{
    return m5_rpns();
}

static inline void
clflushopt_line(const void *ptr)
{
    asm volatile("clflushopt (%0)" : : "r"(ptr) : "memory");
}

static inline void
cpu_relax(void)
{
    asm volatile("pause" : : : "memory");
}

static int
cpu_has_clflushopt(void)
{
    unsigned int eax = 0;
    unsigned int ebx = 0;
    unsigned int ecx = 0;
    unsigned int edx = 0;

    if (!__get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx))
        return 0;

    return ((ebx >> 23) & 0x1u) ? 1 : 0;
}

static uint64_t
parse_u64(const char *name, const char *value)
{
    char *end = NULL;
    unsigned long long parsed = strtoull(value, &end, 0);

    if (!value[0] || (end && *end != '\0')) {
        fprintf(stderr, "invalid %s: %s\n", name, value);
        exit(2);
    }

    return (uint64_t)parsed;
}

static void
parse_app_profile_or_die(const char *value, hydrarpc_app_profile_t *profile)
{
    if (hydrarpc_app_lookup_profile(value, profile) == 0)
        return;

    fprintf(stderr, "invalid profile: %s\n", value);
    exit(2);
}

static inline uint64_t
min_u64(uint64_t lhs, uint64_t rhs)
{
    return lhs < rhs ? lhs : rhs;
}

static inline size_t
request_result_index(uint64_t client_id, uint64_t req_id, uint64_t request_count)
{
    return (size_t)(client_id * request_count + req_id);
}

static inline uint64_t
payload_span_u64(uint64_t payload_len)
{
    if (payload_len == 0)
        return CACHELINE_SIZE;

    return round_up_u64(payload_len, CACHELINE_SIZE);
}

static inline uint64_t
data_offset(uint64_t slot, uint64_t stride_bytes)
{
    return slot * stride_bytes;
}

static inline volatile struct NotifyQueueSlot *
notify_queue_slot_at(volatile struct NotifyQueueSlot *queue, uint64_t slot)
{
    return &queue[slot];
}

static inline uint64_t
make_notify_word(uint64_t offset)
{
    return offset | 0x1u;
}

static inline int
notify_is_valid(uint64_t word)
{
    return (int)(word & 0x1u);
}

static inline uint64_t
notify_offset(uint64_t word)
{
    return word & ~0x1ull;
}

static inline uint8_t *
request_at_offset(struct Connection *connection, uint64_t offset)
{
    return connection->request_data_area + offset;
}

static inline uint8_t *
response_at_offset(struct Connection *connection, uint64_t offset)
{
    return connection->response_data_area + offset;
}

__attribute__((noinline)) static void
copy_bytes_to_remote(void *dst, const void *src, size_t len)
{
    memcpy(dst, src, len);
}

__attribute__((noinline)) static void
copy_bytes_from_remote(void *dst, const void *src, size_t len)
{
    volatile const uint8_t *src_bytes =
        (volatile const uint8_t *)(const void *)src;
    uint8_t *dst_bytes = (uint8_t *)dst;

    for (size_t i = 0; i < len; i++)
        dst_bytes[i] = src_bytes[i];
}

static inline void
flush_remote_range(const void *ptr, uint64_t len)
{
    uintptr_t begin = (uintptr_t)ptr & ~((uintptr_t)CACHELINE_SIZE - 1u);
    uintptr_t end = round_up_u64((uint64_t)((uintptr_t)ptr + len),
                                 CACHELINE_SIZE);

    if (len == 0)
        return;

    for (uintptr_t cursor = begin; cursor < end; cursor += CACHELINE_SIZE)
        clflushopt_line((const void *)cursor);
}

static inline uint64_t
read_remote_u64(volatile uint64_t *ptr)
{
    clflushopt_line((const void *)ptr);
    _mm_mfence();
    return __atomic_load_n((const uint64_t *)ptr, __ATOMIC_RELAXED);
}

static inline void
write_remote_u64(volatile uint64_t *ptr, uint64_t value)
{
    __atomic_store_n((uint64_t *)ptr, value, __ATOMIC_RELAXED);
    clflushopt_line((const void *)ptr);
    _mm_sfence();
}

static inline void
store_payload_remote(void *dst, const void *src, uint64_t payload_len)
{
    if (payload_len == 0)
        return;

    copy_bytes_to_remote(dst, src, payload_len);
    flush_remote_range(dst, payload_len);
    _mm_sfence();
}

static inline void
load_payload_remote(void *dst, const void *src, uint64_t payload_len)
{
    if (payload_len == 0)
        return;

    flush_remote_range(src, payload_len);
    _mm_mfence();
    copy_bytes_from_remote(dst, src, payload_len);
}

static inline void
load_notify_remote(volatile struct NotifyQueueSlot *queue_slot,
                   uint64_t *word,
                   uint64_t *meta)
{
    clflushopt_line((const void *)queue_slot);
    _mm_mfence();
    if (word != NULL) {
        *word = __atomic_load_n((const uint64_t *)&queue_slot->word,
                                __ATOMIC_RELAXED);
    }
    if (meta != NULL) {
        *meta = __atomic_load_n((const uint64_t *)&queue_slot->meta,
                                __ATOMIC_RELAXED);
    }
}

static inline uint64_t
load_notify_word_remote(volatile struct NotifyQueueSlot *queue_slot)
{
    uint64_t word = 0;

    load_notify_remote(queue_slot, &word, NULL);
    return word;
}

static inline void
write_notify_remote(volatile struct NotifyQueueSlot *queue_slot,
                    uint64_t notify_word,
                    uint64_t notify_meta)
{
    __atomic_store_n((uint64_t *)&queue_slot->meta, notify_meta, __ATOMIC_RELAXED);
    __atomic_store_n((uint64_t *)&queue_slot->word, notify_word, __ATOMIC_RELAXED);
    clflushopt_line((const void *)queue_slot);
    _mm_sfence();
}

static inline void
clear_notify_remote(volatile struct NotifyQueueSlot *queue_slot)
{
    __atomic_store_n((uint64_t *)&queue_slot->word, 0, __ATOMIC_RELAXED);
    __atomic_store_n((uint64_t *)&queue_slot->meta, 0, __ATOMIC_RELAXED);
    clflushopt_line((const void *)queue_slot);
    _mm_sfence();
}

static void
init_notify_ring(volatile struct NotifyQueueSlot *queue, uint64_t slot_count)
{
    for (uint64_t slot = 0; slot < slot_count; slot++)
        clear_notify_remote(notify_queue_slot_at(queue, slot));
}

static inline void
store_request_remote(uint8_t *dst, const uint8_t *src, uint64_t payload_len)
{
    store_payload_remote(dst, src, payload_len);
}

static inline void
load_request_remote(uint8_t *dst, const uint8_t *src, uint64_t payload_len)
{
    load_payload_remote(dst, src, payload_len);
}

static inline void
store_response_remote(uint8_t *dst, const uint8_t *src, uint64_t payload_len)
{
    store_payload_remote(dst, src, payload_len);
}

static inline void
load_response_remote(uint8_t *dst, const uint8_t *src, uint64_t payload_len)
{
    load_payload_remote(dst, src, payload_len);
}

static inline uint64_t
next_power_of_two_u64(uint64_t value)
{
    uint64_t result = 1;

    while (result < value)
        result <<= 1u;

    return result;
}

static inline struct PetersonNode *
peterson_node_at(struct PetersonNode *nodes, uint64_t tree_index)
{
    return &nodes[tree_index - 1u];
}

static void
init_peterson_nodes(struct PetersonNode *nodes, uint64_t node_count)
{
    struct PetersonNode zero_node = {0};

    for (uint64_t node_id = 0; node_id < node_count; node_id++) {
        copy_bytes_to_remote(&nodes[node_id], &zero_node, sizeof(zero_node));
        flush_remote_range((const void *)&nodes[node_id], sizeof(zero_node));
        _mm_sfence();
    }
}

static void
peterson_publish_remote(struct PetersonNode *node, uint64_t side)
{
    write_remote_u64(&node->flag[side].value, 1);
    write_remote_u64(&node->victim.value, side);
}

static void
peterson_clear_remote(struct PetersonNode *node, uint64_t side)
{
    write_remote_u64(&node->flag[side].value, 0);
}

static void
peterson_load_remote(const struct PetersonNode *node,
                     uint64_t other_side,
                     uint64_t *other_flag,
                     uint64_t *victim)
{
    clflushopt_line((const void *)&node->flag[other_side]);
    clflushopt_line((const void *)&node->victim);
    _mm_mfence();
    *other_flag =
        __atomic_load_n((const uint64_t *)&node->flag[other_side].value,
                        __ATOMIC_RELAXED);
    *victim =
        __atomic_load_n((const uint64_t *)&node->victim.value,
                        __ATOMIC_RELAXED);
}

static uint64_t
tournament_lock_acquire(struct PetersonNode *nodes,
                        uint64_t leaf_count,
                        uint64_t client_id,
                        uint64_t *path_nodes,
                        uint8_t *path_sides)
{
    uint64_t idx = 0;
    uint64_t depth = 0;

    if (nodes == NULL || leaf_count == 0)
        return 0;

    idx = leaf_count + client_id;
    while (idx > 1u) {
        uint64_t parent = idx >> 1u;
        uint64_t side = (idx & 1u) ? 1u : 0u;
        uint64_t other_side = side ^ 1u;
        struct PetersonNode *node = peterson_node_at(nodes, parent);

        path_nodes[depth] = parent;
        path_sides[depth] = (uint8_t)side;
        depth++;

        peterson_publish_remote(node, side);

        for (;;) {
            uint64_t other_flag = 0;
            uint64_t victim = 0;

            peterson_load_remote(node, other_side, &other_flag, &victim);
            if (other_flag == 0 || victim != side)
                break;
            cpu_relax();
        }

        idx = parent;
    }

    return depth;
}

static void
tournament_lock_release(struct PetersonNode *nodes,
                        const uint64_t *path_nodes,
                        const uint8_t *path_sides,
                        uint64_t depth)
{
    while (depth > 0) {
        uint64_t parent = path_nodes[depth - 1u];
        uint64_t side = path_sides[depth - 1u];
        struct PetersonNode *node = peterson_node_at(nodes, parent);

        peterson_clear_remote(node, side);
        depth--;
    }
}

static inline void
set_control_error(struct SharedControl *control)
{
    __atomic_store_n(&control->rc, 1, __ATOMIC_RELAXED);
}

static inline int
control_has_error(struct SharedControl *control)
{
    return __atomic_load_n(&control->rc, __ATOMIC_RELAXED) != 0;
}

static int
wait_for_first_round_completion(struct SharedControl *control,
                                uint64_t participant_count)
{
    while (!control_has_error(control) &&
           __atomic_load_n((const uint64_t *)&control->first_response_count,
                           __ATOMIC_ACQUIRE) < participant_count) {
        cpu_relax();
    }

    return control_has_error(control) ? -1 : 0;
}

static inline void
store_shared_u64(uint64_t *ptr, uint64_t value)
{
    __atomic_store_n(ptr, value, __ATOMIC_RELAXED);
}

static void
wait_for_start(volatile uint64_t *start_flag)
{
    while (__atomic_load_n((const uint64_t *)start_flag, __ATOMIC_ACQUIRE) == 0)
        cpu_relax();
}

static void
signal_ready_and_wait(struct SharedControl *control)
{
    __atomic_fetch_add(&control->ready_count, 1, __ATOMIC_RELEASE);
    wait_for_start(&control->start_flag);
}

static inline int
client_is_selected_evenly(uint64_t client_id,
                          uint64_t client_count,
                          uint64_t selected_client_count)
{
    if (selected_client_count == 0)
        return 0;

    if (selected_client_count >= client_count)
        return 1;

    for (uint64_t selected_index = 0;
         selected_index < selected_client_count;
         selected_index++) {
        if ((selected_index * client_count) / selected_client_count == client_id)
            return 1;
    }

    return 0;
}

static inline int
client_is_sparse(uint64_t client_id,
                 uint64_t client_count,
                 uint64_t sparse_client_count)
{
    return client_is_selected_evenly(client_id, client_count, sparse_client_count);
}

static inline uint64_t
sparse_request_count(uint64_t request_count, uint64_t request_density_pct)
{
    return (request_count * request_density_pct + 50u) / 100u;
}

static inline uint64_t
client_request_limit(uint64_t client_id,
                     uint64_t client_count,
                     uint64_t request_count,
                     uint64_t sparse_client_count,
                     uint64_t request_density_pct)
{
    if (!client_is_sparse(client_id, client_count, sparse_client_count))
        return request_count;

    return sparse_request_count(request_count, request_density_pct);
}

static uint64_t
total_request_limit(uint64_t client_count,
                    uint64_t request_count,
                    uint64_t sparse_client_count,
                    uint64_t request_density_pct)
{
    uint64_t total = 0;

    for (uint64_t client_id = 0; client_id < client_count; client_id++) {
        total += client_request_limit(client_id,
                                      client_count,
                                      request_count,
                                      sparse_client_count,
                                      request_density_pct);
    }

    return total;
}

struct AppClientWorkload {
    hydrarpc_app_operation_t *ops;
    uint64_t request_count;
};

struct AppRuntime {
    hydrarpc_app_profile_t profile;
    const char *profile_name;
    uint64_t record_count;
    uint64_t dataset_seed;
    uint64_t workload_seed;
    uint64_t client_count;
    uint64_t request_count_per_client;
    uint64_t total_request_count;
    uint64_t total_insert_count;
    uint64_t preload_count;
    size_t max_request_size;
    size_t max_response_size;
    struct AppClientWorkload *client_workloads;
    uint64_t *published_global_slots;
    hydrarpc_app_store_t store;
};

#define HYDRARPC_APP_UNSET_GLOBAL_SLOT UINT64_MAX

static const hydrarpc_app_operation_t *
app_operation_for_seq(const struct AppRuntime *runtime,
                      uint64_t client_id,
                      uint64_t req_id)
{
    if (!runtime || !runtime->client_workloads ||
        !runtime->client_workloads[client_id].ops ||
        req_id >= runtime->client_workloads[client_id].request_count) {
        return NULL;
    }

    return &runtime->client_workloads[client_id].ops[req_id];
}

static inline int
app_runtime_uses_dynamic_latest(const struct AppRuntime *runtime)
{
    return runtime != NULL &&
           hydrarpc_apprt_uses_latest_plan(runtime->profile.key_dist);
}

static inline size_t
app_published_slot_index(const struct AppRuntime *runtime,
                         uint64_t client_id,
                         uint64_t req_id)
{
    return (size_t)(client_id * runtime->request_count_per_client + req_id);
}

static inline uint64_t
app_load_published_global_slot(const struct AppRuntime *runtime,
                               uint64_t client_id,
                               uint64_t req_id)
{
    if (runtime == NULL || runtime->published_global_slots == NULL)
        return HYDRARPC_APP_UNSET_GLOBAL_SLOT;

    return __atomic_load_n(
        &runtime->published_global_slots[app_published_slot_index(runtime,
                                                                  client_id,
                                                                  req_id)],
        __ATOMIC_ACQUIRE);
}

static inline void
app_store_published_global_slot(const struct AppRuntime *runtime,
                                uint64_t client_id,
                                uint64_t req_id,
                                uint64_t global_slot)
{
    if (runtime == NULL || runtime->published_global_slots == NULL)
        return;

    __atomic_store_n(
        &runtime->published_global_slots[app_published_slot_index(runtime,
                                                                  client_id,
                                                                  req_id)],
        global_slot,
        __ATOMIC_RELEASE);
}

static int
resolve_latest_operation_for_req(const struct AppRuntime *runtime,
                                 uint64_t client_id,
                                 uint64_t req_id,
                                 int has_current_global_slot,
                                 uint64_t current_global_slot,
                                 hydrarpc_app_operation_t *out_op)
{
    uint8_t key_buf[HYDRARPC_APP_MAX_KEY_SIZE];
    uint64_t client_workload_seed = 0;
    uint64_t rng_state = 0;
    uint64_t iter = 0;
    uint64_t key_id = 0;
    uint64_t key_hash = 0;
    size_t record_key_len = 0;
    size_t record_value_len = 0;
    uint8_t op_code = 0;

    if (runtime == NULL || out_op == NULL ||
        !app_runtime_uses_dynamic_latest(runtime) ||
        req_id >= runtime->request_count_per_client) {
        return -1;
    }

    client_workload_seed = runtime->workload_seed ^ (client_id + 1u);
    rng_state = client_workload_seed;
    memset(out_op, 0, sizeof(*out_op));

    for (iter = 0; iter <= req_id; iter++) {
        uint64_t global_slot = HYDRARPC_APP_UNSET_GLOBAL_SLOT;
        uint64_t inserts_before = 0;

        if (iter == req_id && has_current_global_slot) {
            global_slot = current_global_slot;
        } else {
            global_slot = app_load_published_global_slot(runtime, client_id, iter);
        }
        if (global_slot == HYDRARPC_APP_UNSET_GLOBAL_SLOT)
            return -1;

        inserts_before = hydrarpc_apprt_insert_count_before(
            global_slot,
            runtime->total_request_count,
            runtime->total_insert_count);

        if (hydrarpc_apprt_is_insert_slot(global_slot,
                                          runtime->total_request_count,
                                          runtime->total_insert_count)) {
            key_id = runtime->preload_count + inserts_before;
            op_code = HYDRARPC_APP_OP_INSERT;
        } else {
            if (hydrarpc_apprt_sample_latest_key_id(runtime->preload_count,
                                                    inserts_before,
                                                    &rng_state,
                                                    &key_id) != 0) {
                return -1;
            }
            op_code = HYDRARPC_APP_OP_GET;
        }
    }

    hydrarpc_app_record_layout(runtime->profile_name,
                               runtime->dataset_seed,
                               key_id,
                               runtime->profile.key_size,
                               runtime->profile.value_size,
                               &record_key_len,
                               &record_value_len);
    if (record_key_len == 0 || record_key_len > sizeof(key_buf) ||
        record_key_len > HYDRARPC_APP_MAX_KEY_SIZE || record_value_len == 0) {
        return -1;
    }

    hydrarpc_app_fill_key(key_buf, record_key_len, runtime->dataset_seed, key_id);
    key_hash = hydrarpc_app_hash_bytes(key_buf, record_key_len);

    out_op->op = op_code;
    out_op->key_len = (uint16_t)record_key_len;
    out_op->value_len = (uint32_t)record_value_len;
    out_op->key_id = key_id;
    out_op->key_hash = key_hash;
    out_op->value_seed =
        hydrarpc_app_value_seed(client_workload_seed, key_hash, req_id + 1u);
    out_op->request_len =
        hydrarpc_app_request_wire_size(out_op->op,
                                       out_op->key_len,
                                       out_op->value_len);
    out_op->response_len =
        hydrarpc_app_response_wire_size(HYDRARPC_APP_STATUS_OK,
                                        out_op->op,
                                        out_op->value_len);
    return 0;
}

static int
resolve_app_operation_for_req(const struct AppRuntime *runtime,
                              uint64_t client_id,
                              uint64_t req_id,
                              int has_current_global_slot,
                              uint64_t current_global_slot,
                              hydrarpc_app_operation_t *out_op)
{
    const hydrarpc_app_operation_t *static_op = NULL;

    if (runtime == NULL || out_op == NULL)
        return -1;

    if (app_runtime_uses_dynamic_latest(runtime)) {
        return resolve_latest_operation_for_req(runtime,
                                                client_id,
                                                req_id,
                                                has_current_global_slot,
                                                current_global_slot,
                                                out_op);
    }

    static_op = app_operation_for_seq(runtime, client_id, req_id);
    if (static_op == NULL)
        return -1;

    *out_op = *static_op;
    return 0;
}

static void
free_app_runtime(struct AppRuntime *runtime, uint64_t client_count)
{
    if (!runtime)
        return;

    if (runtime->client_workloads != NULL) {
        for (uint64_t client_id = 0; client_id < client_count; client_id++)
            free(runtime->client_workloads[client_id].ops);
    }
    free(runtime->client_workloads);
    if (runtime->published_global_slots != NULL) {
        munmap((void *)runtime->published_global_slots,
               shared_mapping_size(sizeof(*runtime->published_global_slots) *
                                   runtime->client_count *
                                   runtime->request_count_per_client));
    }
    hydrarpc_apprt_store_free(&runtime->store);
    memset(runtime, 0, sizeof(*runtime));
}

static int
init_app_runtime(struct AppRuntime *runtime,
                 uint64_t client_count,
                 uint64_t request_count,
                 uint64_t sparse_client_count,
                 uint64_t request_density_pct,
                 const hydrarpc_app_profile_t *profile,
                 uint64_t record_count,
                 uint64_t dataset_seed,
                 uint64_t workload_seed)
{
    size_t max_key_size = 0;
    size_t max_value_size = 0;

    if (!runtime || !profile || client_count == 0 || record_count == 0)
        return -1;

    memset(runtime, 0, sizeof(*runtime));
    runtime->profile = *profile;
    runtime->profile_name = profile->name;
    runtime->record_count = record_count;
    runtime->dataset_seed = dataset_seed;
    runtime->workload_seed = workload_seed;
    runtime->client_count = client_count;
    runtime->request_count_per_client = request_count;
    max_key_size = hydrarpc_app_profile_max_key_size(profile->name,
                                                     profile->key_size);
    max_value_size = hydrarpc_app_profile_max_value_size(profile->name,
                                                         profile->value_size);
    runtime->max_request_size =
        hydrarpc_app_request_wire_size(HYDRARPC_APP_OP_PUT,
                                       max_key_size,
                                       max_value_size);
    runtime->max_response_size =
        hydrarpc_app_response_wire_size(HYDRARPC_APP_STATUS_OK,
                                        HYDRARPC_APP_OP_GET,
                                        max_value_size);

    runtime->client_workloads =
        calloc((size_t)client_count, sizeof(*runtime->client_workloads));
    if (runtime->client_workloads == NULL)
        goto fail;

    runtime->total_request_count = client_count * request_count;
    runtime->total_insert_count = hydrarpc_apprt_total_insert_count(
        runtime->total_request_count, profile->insert_ratio);
    runtime->preload_count =
        (hydrarpc_apprt_uses_latest_plan(profile->key_dist) &&
         runtime->total_insert_count < record_count) ?
            (record_count - runtime->total_insert_count) :
            record_count;
    runtime->published_global_slots =
        alloc_shared_mapping(sizeof(*runtime->published_global_slots) *
                             client_count * request_count);
    memset(runtime->published_global_slots,
           0xff,
           shared_mapping_size(sizeof(*runtime->published_global_slots) *
                               client_count * request_count));

    if (hydrarpc_apprt_store_init(&runtime->store,
                                  profile->name,
                                  (size_t)record_count,
                                  (size_t)runtime->preload_count,
                                  profile->key_size,
                                  profile->value_size,
                                  max_key_size,
                                  max_value_size,
                                  dataset_seed) != 0) {
        goto fail;
    }

    for (uint64_t client_id = 0; client_id < client_count; client_id++) {
        uint64_t client_request_count = client_request_limit(client_id,
                                                             client_count,
                                                             request_count,
                                                             sparse_client_count,
                                                             request_density_pct);

        runtime->client_workloads[client_id].request_count = client_request_count;
        if (client_request_count == 0)
            continue;

        runtime->client_workloads[client_id].ops =
            calloc((size_t)client_request_count,
                   sizeof(*runtime->client_workloads[client_id].ops));
        if (runtime->client_workloads[client_id].ops == NULL)
            goto fail;

        if (hydrarpc_apprt_build_operations(
                runtime->client_workloads[client_id].ops,
                client_request_count,
                profile->name,
                record_count,
                client_count,
                request_count,
                client_id,
                profile->key_size,
                profile->value_size,
                max_key_size,
                profile->read_ratio,
                profile->update_ratio,
                profile->rmw_ratio,
                profile->insert_ratio,
                profile->key_dist,
                profile->zipf_theta,
                dataset_seed,
                workload_seed ^ (client_id + 1u)) != 0) {
            goto fail;
        }
    }

    if (hydrarpc_apprt_store_preload(&runtime->store) != 0) {
        goto fail;
    }

    return 0;

fail:
    free_app_runtime(runtime, client_count);
    return -1;
}

static inline int
send_is_due(uint64_t send_gap_ns, uint64_t sent, uint64_t schedule_base_ns)
{
    if (send_gap_ns == 0)
        return 1;

    return m5_rpns_ns() >= schedule_base_ns + sent * send_gap_ns;
}

static inline uint64_t
sparse_send_gap_ns_from_density(uint64_t request_count,
                                uint64_t request_density_pct)
{
    uint64_t sparse_count = 0;
    uint64_t total_span_ns = 0;

    if (request_density_pct >= DEFAULT_REQUEST_DENSITY_PCT)
        return 0;

    sparse_count = sparse_request_count(request_count, request_density_pct);
    if (sparse_count <= 1u || request_count <= 1u)
        return 0;

    // Keep the total sparse-client issue window aligned with the 30-request
    // baseline span. Lower densities therefore stretch the per-request gap
    // instead of simply finishing earlier with the old fixed 20us pacing.
    total_span_ns = (request_count - 1u) * DEFAULT_SPARSE_SEND_GAP_NS;
    return (total_span_ns + (sparse_count - 2u)) / (sparse_count - 1u);
}

static inline uint64_t
payload_length_plan_stride(const struct PayloadLengthPlan *plan)
{
    return payload_span_u64(plan->max_size);
}

static inline int
payload_length_plan_is_uniform(const struct PayloadLengthPlan *plan)
{
    return plan->min_size != plan->max_size;
}

static inline uint64_t
payload_length_plan_midpoint(const struct PayloadLengthPlan *plan)
{
    return plan->min_size + ((plan->max_size - plan->min_size) / 2u);
}

static inline uint64_t
payload_length_plan_slot_index(uint64_t client_id,
                               uint64_t req_id,
                               uint64_t client_request_count)
{
    if (client_request_count <= 1)
        return 0;

    return (req_id + (client_id % client_request_count)) % client_request_count;
}

static uint64_t
payload_length_plan_len(const struct PayloadLengthPlan *plan,
                        uint64_t client_id,
                        uint64_t req_id,
                        uint64_t client_request_count)
{
    uint64_t span = 0;
    uint64_t denom = 0;
    uint64_t slot_index = 0;

    if (!payload_length_plan_is_uniform(plan))
        return plan->min_size;

    if (client_request_count <= 1)
        return payload_length_plan_midpoint(plan);

    span = plan->max_size - plan->min_size;
    denom = client_request_count - 1u;
    slot_index = payload_length_plan_slot_index(client_id,
                                                req_id,
                                                client_request_count);
    return plan->min_size +
           (uint64_t)((((__uint128_t)span * slot_index) + (denom / 2u)) / denom);
}

static inline uint64_t
request_len_for_seq(const struct PayloadLengthPlan *plan,
                    const struct AppRuntime *app_runtime,
                    uint64_t client_id,
                    uint64_t req_id,
                    uint64_t client_request_count)
{
    hydrarpc_app_operation_t op;

    if (resolve_app_operation_for_req(app_runtime,
                                      client_id,
                                      req_id,
                                      0,
                                      0,
                                      &op) == 0) {
        return op.request_len;
    }

    return payload_length_plan_len(plan, client_id, req_id, client_request_count);
}

static inline uint64_t
response_len_for_seq(const struct PayloadLengthPlan *plan,
                     const struct AppRuntime *app_runtime,
                     uint64_t client_id,
                     uint64_t req_id,
                     uint64_t client_request_count)
{
    hydrarpc_app_operation_t op;

    if (resolve_app_operation_for_req(app_runtime,
                                      client_id,
                                      req_id,
                                      0,
                                      0,
                                      &op) == 0) {
        return op.response_len;
    }

    return payload_length_plan_len(plan, client_id, req_id, client_request_count);
}

static inline uint64_t
payload_seed_base(uint64_t client_id, uint64_t req_id, uint64_t stream_id)
{
    uint64_t seed = (client_id + 1u) * 0x9e3779b97f4a7c15ull;

    seed ^= (req_id + 1u) * 0xbf58476d1ce4e5b9ull;
    seed ^= (stream_id + 1u) * 0x94d049bb133111ebull;
    return seed;
}

static void
fill_payload_from_seed(uint64_t seed, uint8_t *payload, uint64_t payload_len)
{
    for (uint64_t i = 0; i < payload_len; i++) {
        seed ^= seed >> 12;
        seed ^= seed << 25;
        seed ^= seed >> 27;
        payload[i] = (uint8_t)((seed * 0x2545f4914f6cdd1dull) >> 56);
    }
}

static void
fill_request_payload(uint64_t client_id,
                     uint64_t req_id,
                     uint8_t *payload,
                     uint64_t payload_len)
{
    fill_payload_from_seed(payload_seed_base(client_id, req_id, 0u),
                           payload,
                           payload_len);
}

static void
build_response_payload(uint64_t client_id,
                       uint64_t req_id,
                       const uint8_t *request_payload,
                       uint64_t request_len,
                       uint8_t *response_payload,
                       uint64_t response_len)
{
    uint64_t copy_len = min_u64(request_len, response_len);

    if (copy_len > 0)
        memcpy(response_payload, request_payload, (size_t)copy_len);
    if (response_len > copy_len) {
        fill_payload_from_seed(payload_seed_base(client_id, req_id, 1u),
                               response_payload + copy_len,
                               response_len - copy_len);
    }
}

static int
prepare_client_request_payload(const struct AppRuntime *app_runtime,
                               uint64_t client_id,
                               uint64_t req_id,
                               int has_current_global_slot,
                               uint64_t current_global_slot,
                               uint8_t *request_shadow,
                               uint64_t request_payload_size)
{
    hydrarpc_app_operation_t op;
    size_t built_len = 0;

    if (resolve_app_operation_for_req(app_runtime,
                                      client_id,
                                      req_id,
                                      has_current_global_slot,
                                      current_global_slot,
                                      &op) != 0) {
        fill_request_payload(client_id, req_id, request_shadow, request_payload_size);
        return 0;
    }

    built_len = hydrarpc_apprt_encode_request(request_shadow,
                                              (size_t)request_payload_size,
                                              &op,
                                              app_runtime->dataset_seed,
                                              &app_runtime->store);
    return built_len == request_payload_size ? 0 : -1;
}

static int
build_server_response_payload(struct AppRuntime *app_runtime,
                              uint64_t client_id,
                              uint64_t req_id,
                              const uint8_t *request_bytes,
                              uint64_t request_payload_size,
                              uint8_t *response_shadow,
                              uint64_t response_shadow_size,
                              uint64_t expected_response_size)
{
    size_t response_len = 0;

    if (app_runtime == NULL) {
        if (expected_response_size > response_shadow_size)
            return -1;
        build_response_payload(client_id,
                               req_id,
                               request_bytes,
                               request_payload_size,
                               response_shadow,
                               expected_response_size);
        return 0;
    }

    if (hydrarpc_apprt_store_process_request(&app_runtime->store,
                                             request_bytes,
                                             (size_t)request_payload_size,
                                             response_shadow,
                                             (size_t)response_shadow_size,
                                             &response_len) != 0) {
        return -1;
    }

    return response_len == expected_response_size ? 0 : -1;
}

static int
client_response_matches(const struct AppRuntime *app_runtime,
                        uint64_t client_id,
                        uint64_t req_id,
                        const uint8_t *response_bytes,
                        uint64_t response_payload_size,
                        const uint8_t *request_bytes,
                        uint64_t request_payload_size,
                        uint8_t *expected_response_shadow)
{
    hydrarpc_app_operation_t op;

    if (resolve_app_operation_for_req(app_runtime,
                                      client_id,
                                      req_id,
                                      0,
                                      0,
                                      &op) == 0) {
        return hydrarpc_apprt_validate_response(response_bytes,
                                                (size_t)response_payload_size,
                                                &op) == 0;
    }

    build_response_payload(client_id,
                           req_id,
                           request_bytes,
                           request_payload_size,
                           expected_response_shadow,
                           response_payload_size);
    return memcmp(response_bytes,
                  expected_response_shadow,
                  (size_t)response_payload_size) == 0;
}

static int
run_server(const struct SharedRequestState *shared_state,
           struct Connection *connections,
           uint64_t client_count,
           uint64_t request_count,
           uint64_t total_request_count,
           uint64_t sparse_client_count,
           uint64_t request_density_pct,
           uint64_t slot_count,
           const struct PayloadLengthPlan *request_length_plan,
           const struct PayloadLengthPlan *response_length_plan,
           struct AppRuntime *app_runtime,
           uint64_t request_data_stride,
           uint64_t response_data_stride,
           int server_cpu,
           struct RequestTimingData *timing,
           struct SharedControl *control)
{
    uint64_t request_consume_seq = 0;
    uint64_t completed_total = 0;
    uint64_t *next_seq = calloc((size_t)client_count, sizeof(*next_seq));
    uint8_t *request_local = calloc((size_t)request_length_plan->max_size, 1u);
    uint8_t *response_local = calloc((size_t)response_length_plan->max_size, 1u);

    if (next_seq == NULL || request_local == NULL || response_local == NULL) {
        fprintf(stderr, "server tracking allocation failed\n");
        set_control_error(control);
        free(next_seq);
        free(request_local);
        free(response_local);
        return 1;
    }

    if (pin_to_cpu(server_cpu) != 0) {
        fprintf(stderr, "failed to pin server to cpu %d\n", server_cpu);
        set_control_error(control);
        free(next_seq);
        free(request_local);
        free(response_local);
        return 1;
    }

    signal_ready_and_wait(control);
    store_shared_u64(timing->server_loop_start_ts_ns, m5_rpns_ns());

    while (completed_total < total_request_count &&
           !control_has_error(control)) {
        uint64_t request_slot = request_consume_seq % slot_count;
        uint64_t request_word = 0;
        uint64_t request_client_id = 0;
        uint64_t request_offset = 0;
        uint64_t request_req_id = 0;
        uint64_t response_slot = 0;
        uint64_t response_offset = 0;
        uint64_t request_len = 0;
        uint64_t response_len = 0;
        uint64_t server_req_observe_ts = 0;
        uint64_t server_exec_done_ts = 0;
        uint64_t server_resp_done_ts = 0;
        size_t index = 0;
        struct Connection *connection = NULL;
        volatile struct NotifyQueueSlot *request_queue_slot = NULL;
        volatile struct NotifyQueueSlot *response_queue_slot = NULL;

        request_queue_slot =
            notify_queue_slot_at(shared_state->request_queue, request_slot);
        load_notify_remote(request_queue_slot, &request_word, &request_client_id);
        if (!notify_is_valid(request_word)) {
            cpu_relax();
            continue;
        }

        if (request_client_id >= client_count) {
            fprintf(stderr,
                    "server observed invalid request client id=%" PRIu64 "\n",
                    request_client_id);
            set_control_error(control);
            break;
        }

        request_req_id = next_seq[request_client_id];
        if (request_req_id >= client_request_limit(request_client_id,
                                                   client_count,
                                                   request_count,
                                                   sparse_client_count,
                                                   request_density_pct)) {
            fprintf(stderr,
                    "server observed unexpected request ordinal client=%" PRIu64
                    " req=%" PRIu64 "\n",
                    request_client_id,
                    request_req_id);
            set_control_error(control);
            break;
        }

        connection = &connections[request_client_id];
        response_slot = request_req_id % slot_count;
        response_queue_slot =
            notify_queue_slot_at(connection->response_queue, response_slot);
        if (notify_is_valid(load_notify_word_remote(response_queue_slot))) {
            cpu_relax();
            continue;
        }

        request_offset = notify_offset(request_word);
        response_offset = data_offset(response_slot, response_data_stride);
        if (request_offset >= data_offset(slot_count, request_data_stride)) {
            fprintf(stderr,
                    "server observed out-of-range request offset=%" PRIu64 "\n",
                    request_offset);
            set_control_error(control);
            break;
        }

        index = request_result_index(request_client_id,
                                     request_req_id,
                                     request_count);
        request_len = request_len_for_seq(request_length_plan,
                                          app_runtime,
                                          request_client_id,
                                          request_req_id,
                                          client_request_limit(request_client_id,
                                                               client_count,
                                                               request_count,
                                                               sparse_client_count,
                                                               request_density_pct));
        response_len = response_len_for_seq(response_length_plan,
                                            app_runtime,
                                            request_client_id,
                                            request_req_id,
                                            client_request_limit(request_client_id,
                                                                 client_count,
                                                                 request_count,
                                                                 sparse_client_count,
                                                                 request_density_pct));
        server_req_observe_ts = m5_rpns_ns();
        load_request_remote(request_local,
                            request_at_offset(connection, request_offset),
                            request_len);
        if (build_server_response_payload(app_runtime,
                                          request_client_id,
                                          request_req_id,
                                          request_local,
                                          request_len,
                                          response_local,
                                          response_length_plan->max_size,
                                          response_len) != 0) {
            fprintf(stderr,
                    "server failed to build response client=%" PRIu64
                    " req=%" PRIu64 "\n",
                    request_client_id,
                    request_req_id);
            set_control_error(control);
            break;
        }
        server_exec_done_ts = m5_rpns_ns();

        clear_notify_remote(request_queue_slot);
        store_response_remote(response_at_offset(connection, response_offset),
                              response_local,
                              response_len);
        write_notify_remote(response_queue_slot,
                            make_notify_word(response_offset),
                            0);
        server_resp_done_ts = m5_rpns_ns();

        store_shared_u64(&timing->server_req_observe_ts_ns[index],
                         server_req_observe_ts);
        store_shared_u64(&timing->server_exec_done_ts_ns[index],
                         server_exec_done_ts);
        store_shared_u64(&timing->server_resp_done_ts_ns[index],
                         server_resp_done_ts);

        next_seq[request_client_id]++;
        request_consume_seq++;
        completed_total++;
    }

    free(next_seq);
    free(request_local);
    free(response_local);
    return control_has_error(control) ? 1 : 0;
}

static int
run_client(const struct SharedRequestState *shared_state,
           struct Connection *connection,
           uint64_t client_count,
           uint64_t client_id,
           uint64_t request_count,
           uint64_t window_size,
           uint64_t slot_count,
           const struct PayloadLengthPlan *request_length_plan,
           const struct PayloadLengthPlan *response_length_plan,
           const struct AppRuntime *app_runtime,
           uint64_t request_data_stride,
           uint64_t response_data_stride,
           uint64_t sparse_client_count,
           uint64_t request_density_pct,
           uint64_t sparse_send_gap_ns,
           struct RequestTimingData *timing,
           struct SharedControl *control)
{
    uint64_t sent = 0;
    uint64_t completed = 0;
    uint64_t client_request_count = client_request_limit(client_id,
                                                         client_count,
                                                         request_count,
                                                         sparse_client_count,
                                                         request_density_pct);
    uint64_t schedule_base_ns = 0;
    uint64_t pending_start_ts = 0;
    uint64_t pending_request_offset = 0;
    uint64_t pending_request_len = 0;
    int pending_valid = 0;
    int first_response_counted = 0;
    uint64_t request_lock_path_nodes[MAX_TOURNAMENT_DEPTH];
    uint8_t request_lock_path_sides[MAX_TOURNAMENT_DEPTH];
    uint8_t *request_local = calloc((size_t)request_length_plan->max_size, 1u);
    uint8_t *expected_request_local =
        calloc((size_t)request_length_plan->max_size, 1u);
    uint8_t *response_local = calloc((size_t)response_length_plan->max_size, 1u);
    uint8_t *expected_response_local =
        calloc((size_t)response_length_plan->max_size, 1u);
    int use_dynamic_latest = app_runtime_uses_dynamic_latest(app_runtime);
    uint64_t request_send_gap_ns =
        client_is_sparse(client_id, client_count, sparse_client_count) ?
            sparse_send_gap_ns :
            0;

    if (request_local == NULL ||
        expected_request_local == NULL ||
        response_local == NULL ||
        expected_response_local == NULL) {
        fprintf(stderr, "client scratch allocation failed\n");
        set_control_error(control);
        free(request_local);
        free(expected_request_local);
        free(response_local);
        free(expected_response_local);
        return 1;
    }

    if (pin_to_cpu((int)client_id) != 0) {
        fprintf(stderr, "failed to pin client %" PRIu64 " to cpu %" PRIu64 "\n",
                client_id,
                client_id);
        set_control_error(control);
        free(request_local);
        free(expected_request_local);
        free(response_local);
        free(expected_response_local);
        return 1;
    }

    signal_ready_and_wait(control);
    schedule_base_ns = m5_rpns_ns();

    if (client_request_count == 0) {
        __atomic_fetch_add(&control->first_response_count, 1, __ATOMIC_RELEASE);
        free(request_local);
        free(expected_request_local);
        free(response_local);
        free(expected_response_local);
        return control_has_error(control) ? 1 : 0;
    }

    while (completed < client_request_count && !control_has_error(control)) {
        int made_progress = 0;
        uint64_t first_round_done =
            __atomic_load_n((const uint64_t *)&control->first_response_count,
                            __ATOMIC_ACQUIRE);
        uint64_t active_window_size =
            (first_round_done >= client_count) ? window_size : 1u;

        if (!pending_valid &&
            sent < client_request_count &&
            send_is_due(request_send_gap_ns, sent, schedule_base_ns) &&
            (sent - completed) < active_window_size) {
            size_t index = request_result_index(client_id, sent, request_count);

            pending_start_ts = m5_rpns_ns();
            pending_request_offset =
                data_offset(sent % slot_count, request_data_stride);
            pending_request_len =
                use_dynamic_latest ?
                    request_length_plan->max_size :
                    request_len_for_seq(request_length_plan,
                                        app_runtime,
                                        client_id,
                                        sent,
                                        client_request_count);
            if (!use_dynamic_latest &&
                prepare_client_request_payload(app_runtime,
                                               client_id,
                                               sent,
                                               0,
                                               0,
                                               request_local,
                                               pending_request_len) != 0) {
                fprintf(stderr,
                        "client failed to build request client=%" PRIu64
                        " req=%" PRIu64 "\n",
                        client_id,
                        sent);
                set_control_error(control);
                break;
            }
            store_shared_u64(&timing->client_req_start_ts_ns[index],
                             pending_start_ts);
            pending_valid = 1;
            made_progress = 1;
        }

        if (pending_valid && !control_has_error(control)) {
            int published = 0;
            uint64_t lock_depth = 0;

            lock_depth = tournament_lock_acquire(shared_state->request_lock_nodes,
                                                 shared_state->lock_leaf_count,
                                                 client_id,
                                                 request_lock_path_nodes,
                                                 request_lock_path_sides);

            if (!control_has_error(control)) {
                uint64_t request_seq =
                    read_remote_u64(shared_state->request_produce_seq);
                uint64_t request_slot = request_seq % slot_count;
                volatile struct NotifyQueueSlot *request_queue_slot =
                    notify_queue_slot_at(shared_state->request_queue,
                                         request_slot);

                if (!notify_is_valid(load_notify_word_remote(request_queue_slot))) {
                    if (use_dynamic_latest) {
                        hydrarpc_app_operation_t pending_op;

                        if (resolve_app_operation_for_req(app_runtime,
                                                          client_id,
                                                          sent,
                                                          1,
                                                          request_seq,
                                                          &pending_op) != 0) {
                            fprintf(stderr,
                                    "client failed to resolve request client=%" PRIu64
                                    " req=%" PRIu64 " slot=%" PRIu64 "\n",
                                    client_id,
                                    sent,
                                    request_seq);
                            set_control_error(control);
                        } else {
                            pending_request_len = pending_op.request_len;
                            app_store_published_global_slot(app_runtime,
                                                            client_id,
                                                            sent,
                                                            request_seq);
                            if (prepare_client_request_payload(app_runtime,
                                                               client_id,
                                                               sent,
                                                               1,
                                                               request_seq,
                                                               request_local,
                                                               pending_request_len) != 0) {
                                fprintf(stderr,
                                        "client failed to build request client=%" PRIu64
                                        " req=%" PRIu64 " slot=%" PRIu64 "\n",
                                        client_id,
                                        sent,
                                        request_seq);
                                set_control_error(control);
                            }
                        }
                    }

                    if (control_has_error(control)) {
                        published = 0;
                    } else {
                        store_request_remote(
                            request_at_offset(connection, pending_request_offset),
                            request_local,
                            pending_request_len
                        );
                    }

                    if (!control_has_error(control)) {
                    write_notify_remote(request_queue_slot,
                                        make_notify_word(pending_request_offset),
                                        client_id);
                    write_remote_u64(shared_state->request_produce_seq,
                                     request_seq + 1u);
                    published = 1;
                    }
                }
            }

            tournament_lock_release(shared_state->request_lock_nodes,
                                    request_lock_path_nodes,
                                    request_lock_path_sides,
                                    lock_depth);

            if (published) {
                pending_valid = 0;
                sent++;
                made_progress = 1;
            }
        }

        if (completed < sent) {
            uint64_t response_slot = completed % slot_count;
            uint64_t request_len = 0;
            uint64_t response_len = 0;
            volatile struct NotifyQueueSlot *response_queue_slot =
                notify_queue_slot_at(connection->response_queue, response_slot);
            uint64_t response_notify = load_notify_word_remote(response_queue_slot);

            if (notify_is_valid(response_notify)) {
                size_t index =
                    request_result_index(client_id, completed, request_count);
                uint64_t response_offset = notify_offset(response_notify);

                if (response_offset >= data_offset(slot_count, response_data_stride)) {
                    fprintf(stderr,
                            "client %" PRIu64
                            " observed out-of-range response offset=%" PRIu64 "\n",
                            client_id,
                            response_offset);
                    set_control_error(control);
                    break;
                }

                request_len = request_len_for_seq(request_length_plan,
                                                  app_runtime,
                                                  client_id,
                                                  completed,
                                                  client_request_count);
                response_len = response_len_for_seq(response_length_plan,
                                                    app_runtime,
                                                    client_id,
                                                    completed,
                                                    client_request_count);
                load_response_remote(response_local,
                                     response_at_offset(connection,
                                                        response_offset),
                                     response_len);
                if (prepare_client_request_payload(app_runtime,
                                                   client_id,
                                                   completed,
                                                   0,
                                                   0,
                                                   expected_request_local,
                                                   request_len) != 0) {
                    fprintf(stderr,
                            "client failed to rebuild request client=%" PRIu64
                            " req=%" PRIu64 "\n",
                            client_id,
                            completed);
                    set_control_error(control);
                    break;
                }
                if (!client_response_matches(app_runtime,
                                             client_id,
                                             completed,
                                             response_local,
                                             response_len,
                                             expected_request_local,
                                             request_len,
                                             expected_response_local)) {
                    fprintf(stderr,
                            "client response payload mismatch client=%" PRIu64
                            " req=%" PRIu64 "\n",
                            client_id,
                            completed);
                    set_control_error(control);
                    break;
                }

                store_shared_u64(&timing->client_resp_done_ts_ns[index],
                                 m5_rpns_ns());
                clear_notify_remote(response_queue_slot);
                completed++;
                made_progress = 1;

                if (!first_response_counted && completed == 1u) {
                    __atomic_fetch_add(&control->first_response_count,
                                       1,
                                       __ATOMIC_RELEASE);
                    first_response_counted = 1;
                    if (wait_for_first_round_completion(control,
                                                        client_count) != 0) {
                        break;
                    }
                }
            }
        }

        if (!made_progress)
            cpu_relax();
    }

    free(request_local);
    free(expected_request_local);
    free(response_local);
    free(expected_response_local);
    return control_has_error(control) ? 1 : 0;
}

static void
kill_children(pid_t *child_pids, uint64_t child_count)
{
    for (uint64_t i = 0; i < child_count; i++) {
        if (child_pids[i] > 0)
            kill(child_pids[i], SIGKILL);
    }
}

static void
mark_child_reaped(pid_t *child_pids, uint64_t child_count, pid_t pid)
{
    for (uint64_t i = 0; i < child_count; i++) {
        if (child_pids[i] == pid) {
            child_pids[i] = 0;
            return;
        }
    }
}

static void
write_results(FILE *stream,
              int rc,
              uint64_t client_count,
              uint64_t request_count,
              struct RequestTimingData *timing)
{
    fprintf(stream, "benchmark_rc=%d\n", rc);
    fprintf(stream, "guest_command_rc=%d\n", rc);
    fprintf(stream,
            "server_loop_start_ts_ns=%" PRIu64 "\n",
            *timing->server_loop_start_ts_ns);
    for (uint64_t client_id = 0; client_id < client_count; client_id++) {
        for (uint64_t req_id = 0; req_id < request_count; req_id++) {
            size_t index = request_result_index(client_id, req_id, request_count);

            fprintf(stream,
                    "client_%" PRIu64 "_req_%" PRIu64
                    "_client_req_start_ts_ns=%" PRIu64 "\n",
                    client_id,
                    req_id,
                    timing->client_req_start_ts_ns[index]);
            fprintf(stream,
                    "client_%" PRIu64 "_req_%" PRIu64
                    "_client_resp_done_ts_ns=%" PRIu64 "\n",
                    client_id,
                    req_id,
                    timing->client_resp_done_ts_ns[index]);
            fprintf(stream,
                    "client_%" PRIu64 "_req_%" PRIu64
                    "_server_req_observe_ts_ns=%" PRIu64 "\n",
                    client_id,
                    req_id,
                    timing->server_req_observe_ts_ns[index]);
            fprintf(stream,
                    "client_%" PRIu64 "_req_%" PRIu64
                    "_server_exec_done_ts_ns=%" PRIu64 "\n",
                    client_id,
                    req_id,
                    timing->server_exec_done_ts_ns[index]);
            fprintf(stream,
                    "client_%" PRIu64 "_req_%" PRIu64
                    "_server_resp_done_ts_ns=%" PRIu64 "\n",
                    client_id,
                    req_id,
                    timing->server_resp_done_ts_ns[index]);
        }
    }
}

static int
write_host_result_log(const char *host_filename,
                      int rc,
                      uint64_t client_count,
                      uint64_t request_count,
                      struct RequestTimingData *timing)
{
    enum { WRITEFILE_CHUNK_BYTES = 256 * 1024 };
    char *buffer = NULL;
    size_t buffer_len = 0;
    FILE *stream = open_memstream(&buffer, &buffer_len);
    size_t offset = 0;
    int failed = 0;

    if (stream == NULL) {
        fprintf(stderr, "open_memstream failed: %s\n", strerror(errno));
        return 1;
    }

    write_results(stream, rc, client_count, request_count, timing);

    if (fclose(stream) != 0) {
        fprintf(stderr, "closing result memstream failed: %s\n", strerror(errno));
        free(buffer);
        return 1;
    }

    while (offset < buffer_len) {
        size_t chunk_len = buffer_len - offset;

        if (chunk_len > WRITEFILE_CHUNK_BYTES)
            chunk_len = WRITEFILE_CHUNK_BYTES;

        if (m5_write_file(buffer + offset,
                          chunk_len,
                          offset,
                          host_filename) != chunk_len) {
            fprintf(stderr,
                    "m5_write_file short write at offset=%zu chunk=%zu\n",
                    offset,
                    chunk_len);
            failed = 1;
            break;
        }

        offset += chunk_len;
    }

    free(buffer);
    return failed;
}

int
main(int argc, char **argv)
{
    static const char result_log_name[] = "hydrarpc_shared.result.log";
    uint64_t client_count = 1;
    uint64_t request_count = 30;
    uint64_t window_size = 1;
    uint64_t slot_count = 1024;
    struct PayloadLengthPlan request_length_plan = {64u, 64u};
    struct PayloadLengthPlan response_length_plan = {64u, 64u};
    hydrarpc_app_profile_t app_profile = {0};
    struct AppRuntime app_runtime = {0};
    uint64_t app_record_count = HYDRARPC_APP_DEFAULT_RECORD_COUNT;
    uint64_t app_dataset_seed = HYDRARPC_APP_DEFAULT_DATASET_SEED;
    uint64_t app_workload_seed = HYDRARPC_APP_DEFAULT_WORKLOAD_SEED;
    int app_profile_enabled = 0;
    uint64_t sparse_client_count = 0;
    uint64_t request_density_pct = DEFAULT_REQUEST_DENSITY_PCT;
    uint64_t request_data_stride = 0;
    uint64_t response_data_stride = 0;
    uint64_t sparse_send_gap_ns = 0;
    int cxl_node = 1;
    int server_cpu = -1;
    long online_cpus = sysconf(_SC_NPROCESSORS_ONLN);
    uint64_t total_requests = 0;
    uint64_t total_request_count = 0;
    uint64_t lock_leaf_count = 0;
    size_t request_queue_size = 0;
    size_t response_queue_size = 0;
    size_t request_data_size = 0;
    size_t response_data_size = 0;
    size_t request_lock_nodes_size = 0;
    size_t request_produce_seq_size = 0;
    struct SharedRequestState shared_request = {0};
    struct Connection *connections = NULL;
    struct SharedControl *control = NULL;
    struct RequestTimingData timing = {0};
    pid_t *child_pids = NULL;
    uint64_t created_children = 0;
    int rc = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--client-count") == 0 && i + 1 < argc) {
            client_count = parse_u64("client-count", argv[++i]);
        } else if (strcmp(argv[i], "--count-per-client") == 0 &&
                   i + 1 < argc) {
            request_count = parse_u64("count-per-client", argv[++i]);
        } else if (strcmp(argv[i], "--window-size") == 0 && i + 1 < argc) {
            window_size = parse_u64("window-size", argv[++i]);
        } else if (strcmp(argv[i], "--slot-count") == 0 && i + 1 < argc) {
            slot_count = parse_u64("slot-count", argv[++i]);
        } else if (strcmp(argv[i], "--req-bytes") == 0 && i + 1 < argc) {
            request_length_plan.min_size = parse_u64("req-bytes", argv[++i]);
            request_length_plan.max_size = request_length_plan.min_size;
        } else if (strcmp(argv[i], "--resp-bytes") == 0 && i + 1 < argc) {
            response_length_plan.min_size = parse_u64("resp-bytes", argv[++i]);
            response_length_plan.max_size = response_length_plan.min_size;
        } else if (strcmp(argv[i], "--req-min-bytes") == 0 && i + 1 < argc) {
            request_length_plan.min_size = parse_u64("req-min-bytes", argv[++i]);
        } else if (strcmp(argv[i], "--req-max-bytes") == 0 && i + 1 < argc) {
            request_length_plan.max_size = parse_u64("req-max-bytes", argv[++i]);
        } else if (strcmp(argv[i], "--resp-min-bytes") == 0 && i + 1 < argc) {
            response_length_plan.min_size = parse_u64("resp-min-bytes", argv[++i]);
        } else if (strcmp(argv[i], "--resp-max-bytes") == 0 && i + 1 < argc) {
            response_length_plan.max_size = parse_u64("resp-max-bytes", argv[++i]);
        } else if (strcmp(argv[i], "--profile") == 0 && i + 1 < argc) {
            parse_app_profile_or_die(argv[++i], &app_profile);
            app_profile_enabled = 1;
        } else if (strcmp(argv[i], "--record-count") == 0 && i + 1 < argc) {
            app_record_count = parse_u64("record-count", argv[++i]);
        } else if (strcmp(argv[i], "--dataset-seed") == 0 && i + 1 < argc) {
            app_dataset_seed = parse_u64("dataset-seed", argv[++i]);
        } else if (strcmp(argv[i], "--workload-seed") == 0 && i + 1 < argc) {
            app_workload_seed = parse_u64("workload-seed", argv[++i]);
        } else if (strcmp(argv[i], "--sparse-client-count") == 0 &&
                   i + 1 < argc) {
            sparse_client_count = parse_u64("sparse-client-count", argv[++i]);
        } else if (strcmp(argv[i], "--request-density-pct") == 0 &&
                   i + 1 < argc) {
            request_density_pct = parse_u64("request-density-pct", argv[++i]);
        } else if (strcmp(argv[i], "--cxl-node") == 0 && i + 1 < argc) {
            cxl_node = (int)parse_u64("cxl-node", argv[++i]);
        } else if (strcmp(argv[i], "--server-cpu") == 0 && i + 1 < argc) {
            server_cpu = (int)parse_u64("server-cpu", argv[++i]);
        } else if (strcmp(argv[i], "--help") == 0 ||
                   strcmp(argv[i], "-h") == 0) {
            printf("Usage: %s [--client-count N] [--count-per-client N] "
                   "[--window-size N] [--slot-count N] "
                   "[--req-bytes N] [--resp-bytes N] "
                   "[--req-min-bytes N] [--req-max-bytes N] "
                   "[--resp-min-bytes N] [--resp-max-bytes N] "
                   "[--profile ycsb_a_1k|ycsb_b_1k|ycsb_c_1k|ycsb_d_1k|udb_a|udb_b|udb_c|udb_d] "
                   "[--record-count N] [--dataset-seed N] [--workload-seed N] "
                   "[--sparse-client-count N] [--request-density-pct N] "
                   "[--cxl-node N] [--server-cpu N]\n"
                   "  without --profile, run the bare shared/classic RPC microbenchmark\n"
                   "  with --profile, run the baseline-style application RPC path\n",
                   argv[0]);
            return 0;
        } else {
            fprintf(stderr, "unknown argument: %s\n", argv[i]);
            return 2;
        }
    }

    if (!cpu_has_clflushopt()) {
        fprintf(stderr, "clflushopt is required for hydrarpc_shared_5908\n");
        return 2;
    }
    if (client_count == 0) {
        fprintf(stderr, "client-count must be positive\n");
        return 2;
    }
    if (request_count == 0) {
        fprintf(stderr, "count-per-client must be positive\n");
        return 2;
    }
    if (window_size == 0) {
        fprintf(stderr, "window-size must be positive\n");
        return 2;
    }
    if (slot_count == 0) {
        fprintf(stderr, "slot-count must be positive\n");
        return 2;
    }
    if (slot_count < window_size) {
        fprintf(stderr,
                "slot-count (%" PRIu64 ") must be >= window-size (%" PRIu64 ")\n",
                slot_count,
                window_size);
        return 2;
    }
    if (sparse_client_count > client_count) {
        fprintf(stderr,
                "sparse-client-count (%" PRIu64 ") must be <= client-count (%" PRIu64 ")\n",
                sparse_client_count,
                client_count);
        return 2;
    }
    if (request_density_pct > 100u) {
        fprintf(stderr, "request-density-pct must be in [0, 100]\n");
        return 2;
    }

    if (app_profile_enabled) {
        if (app_record_count == 0 || app_dataset_seed == 0 || app_workload_seed == 0) {
            fprintf(stderr,
                    "record-count/dataset-seed/workload-seed must be positive\n");
            return 2;
        }
        if (init_app_runtime(&app_runtime,
                             client_count,
                             request_count,
                             sparse_client_count,
                             request_density_pct,
                             &app_profile,
                             app_record_count,
                             app_dataset_seed,
                             app_workload_seed) != 0) {
            fprintf(stderr, "failed to initialize application runtime\n");
            return 1;
        }
        request_length_plan.min_size = app_runtime.max_request_size;
        request_length_plan.max_size = app_runtime.max_request_size;
        response_length_plan.min_size = app_runtime.max_response_size;
        response_length_plan.max_size = app_runtime.max_response_size;
    }

    if (request_length_plan.min_size > request_length_plan.max_size) {
        fprintf(stderr, "request payload range is invalid\n");
        return 2;
    }
    if (response_length_plan.min_size > response_length_plan.max_size) {
        fprintf(stderr, "response payload range is invalid\n");
        return 2;
    }
    if (request_length_plan.max_size == 0) {
        fprintf(stderr, "request payload size must be positive\n");
        return 2;
    }
    if (response_length_plan.max_size == 0) {
        fprintf(stderr, "response payload size must be positive\n");
        return 2;
    }

    if (server_cpu < 0)
        server_cpu = (int)client_count;

    if (server_cpu < (int)client_count) {
        fprintf(stderr,
                "server-cpu (%d) must not overlap client cpus [0, %" PRIu64 ")\n",
                server_cpu,
                client_count);
        return 2;
    }
    if (online_cpus <= server_cpu || online_cpus < (long)client_count) {
        fprintf(stderr,
                "need online cpus > max(server-cpu, client-count-1), got %ld\n",
                online_cpus);
        return 2;
    }

    total_requests = client_count * request_count;
    total_request_count = total_request_limit(client_count,
                                              request_count,
                                              sparse_client_count,
                                              request_density_pct);
    lock_leaf_count = (client_count > 1u) ? next_power_of_two_u64(client_count) : 0u;
    request_data_stride = payload_length_plan_stride(&request_length_plan);
    response_data_stride = payload_length_plan_stride(&response_length_plan);
    sparse_send_gap_ns =
        sparse_send_gap_ns_from_density(request_count, request_density_pct);
    request_queue_size = sizeof(struct NotifyQueueSlot) * slot_count;
    response_queue_size = sizeof(struct NotifyQueueSlot) * slot_count;
    request_data_size = (size_t)(request_data_stride * slot_count);
    response_data_size = (size_t)(response_data_stride * slot_count);
    request_lock_nodes_size =
        (lock_leaf_count > 0u)
            ? sizeof(struct PetersonNode) * (lock_leaf_count - 1u)
            : 0u;
    request_produce_seq_size = sizeof(uint64_t);

    connections = calloc((size_t)client_count, sizeof(*connections));
    child_pids = calloc((size_t)(client_count + 1u), sizeof(*child_pids));
    control = alloc_shared_zeroed(sizeof(*control));
    timing.client_req_start_ts_ns =
        alloc_shared_zeroed(sizeof(*timing.client_req_start_ts_ns) *
                            total_requests);
    timing.client_resp_done_ts_ns =
        alloc_shared_zeroed(sizeof(*timing.client_resp_done_ts_ns) *
                            total_requests);
    timing.server_req_observe_ts_ns =
        alloc_shared_zeroed(sizeof(*timing.server_req_observe_ts_ns) *
                            total_requests);
    timing.server_exec_done_ts_ns =
        alloc_shared_zeroed(sizeof(*timing.server_exec_done_ts_ns) *
                            total_requests);
    timing.server_resp_done_ts_ns =
        alloc_shared_zeroed(sizeof(*timing.server_resp_done_ts_ns) *
                            total_requests);
    timing.server_loop_start_ts_ns =
        alloc_shared_zeroed(sizeof(*timing.server_loop_start_ts_ns));

    if (connections == NULL || child_pids == NULL || control == NULL ||
        timing.client_req_start_ts_ns == NULL ||
        timing.client_resp_done_ts_ns == NULL ||
        timing.server_req_observe_ts_ns == NULL ||
        timing.server_exec_done_ts_ns == NULL ||
        timing.server_resp_done_ts_ns == NULL ||
        timing.server_loop_start_ts_ns == NULL) {
        fprintf(stderr, "allocation failed\n");
        rc = 1;
        goto cleanup;
    }

    shared_request.request_queue = alloc_shared_cxl(request_queue_size, cxl_node);
    if (request_lock_nodes_size > 0u) {
        shared_request.request_lock_nodes =
            alloc_shared_cxl(request_lock_nodes_size, cxl_node);
    }
    shared_request.request_produce_seq =
        alloc_shared_cxl(request_produce_seq_size, cxl_node);
    shared_request.lock_leaf_count = lock_leaf_count;

    if (shared_request.request_queue == NULL ||
        shared_request.request_produce_seq == NULL ||
        (request_lock_nodes_size > 0u &&
         shared_request.request_lock_nodes == NULL)) {
        fprintf(stderr, "shared request allocation failed\n");
        rc = 1;
        goto cleanup;
    }

    init_notify_ring(shared_request.request_queue, slot_count);
    if (request_lock_nodes_size > 0u) {
        init_peterson_nodes(shared_request.request_lock_nodes,
                            lock_leaf_count - 1u);
    }
    write_remote_u64(shared_request.request_produce_seq, 0);

    for (uint64_t client_id = 0; client_id < client_count; client_id++) {
        connections[client_id].response_queue =
            alloc_shared_cxl(response_queue_size, cxl_node);
        connections[client_id].request_data_area =
            alloc_shared_cxl(request_data_size, cxl_node);
        connections[client_id].response_data_area =
            alloc_shared_cxl(response_data_size, cxl_node);
        init_notify_ring(connections[client_id].response_queue, slot_count);
    }

    for (uint64_t child_index = 0; child_index < client_count + 1u; child_index++) {
        pid_t pid = fork();

        if (pid < 0) {
            fprintf(stderr, "fork failed: %s\n", strerror(errno));
            rc = 1;
            set_control_error(control);
            kill_children(child_pids, created_children);
            break;
        }

        if (pid == 0) {
            int child_rc = 0;

            if (child_index == 0u) {
                child_rc = run_server(&shared_request,
                                      connections,
                                      client_count,
                                      request_count,
                                      total_request_count,
                                      sparse_client_count,
                                      request_density_pct,
                                      slot_count,
                                      &request_length_plan,
                                      &response_length_plan,
                                      app_profile_enabled ? &app_runtime : NULL,
                                      request_data_stride,
                                      response_data_stride,
                                      server_cpu,
                                      &timing,
                                      control);
            } else {
                uint64_t client_id = child_index - 1u;

                child_rc = run_client(&shared_request,
                                      &connections[client_id],
                                      client_count,
                                      client_id,
                                      request_count,
                                      window_size,
                                      slot_count,
                                      &request_length_plan,
                                      &response_length_plan,
                                      app_profile_enabled ? &app_runtime : NULL,
                                      request_data_stride,
                                      response_data_stride,
                                      sparse_client_count,
                                      request_density_pct,
                                      sparse_send_gap_ns,
                                      &timing,
                                      control);
            }
            _exit(child_rc == 0 ? 0 : 1);
        }

        child_pids[created_children++] = pid;
    }

    if (rc != 0)
        goto wait_children;

    while (__atomic_load_n((const uint64_t *)&control->ready_count,
                           __ATOMIC_ACQUIRE) < client_count + 1u) {
        if (control_has_error(control)) {
            rc = 1;
            break;
        }
        cpu_relax();
    }

    __atomic_store_n((uint64_t *)&control->start_flag, 1, __ATOMIC_RELEASE);

wait_children:
    for (uint64_t remaining = created_children; remaining > 0; ) {
        int status = 0;
        pid_t pid = waitpid(-1, &status, 0);

        if (pid < 0) {
            if (errno == EINTR)
                continue;
            fprintf(stderr, "waitpid failed: %s\n", strerror(errno));
            rc = 1;
            break;
        }

        mark_child_reaped(child_pids, created_children, pid);
        remaining--;

        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            rc = 1;
            set_control_error(control);
            kill_children(child_pids, created_children);
        }
    }

    if (write_host_result_log(result_log_name,
                              rc == 0 ? 0 : 1,
                              client_count,
                              request_count,
                              &timing) != 0) {
        fprintf(stderr, "failed to write %s\n", result_log_name);
        rc = 1;
    } else {
        fprintf(stderr, "result_log_written name=%s rc=%d\n",
                result_log_name,
                rc == 0 ? 0 : 1);
    }

cleanup:
    free_app_runtime(&app_runtime, client_count);
    if (shared_request.request_queue != NULL) {
        munmap((void *)shared_request.request_queue,
               shared_mapping_size(request_queue_size));
    }
    if (shared_request.request_lock_nodes != NULL) {
        munmap((void *)shared_request.request_lock_nodes,
               shared_mapping_size(request_lock_nodes_size));
    }
    if (shared_request.request_produce_seq != NULL) {
        munmap((void *)shared_request.request_produce_seq,
               shared_mapping_size(request_produce_seq_size));
    }
    if (connections != NULL) {
        for (uint64_t client_id = 0; client_id < client_count; client_id++) {
            if (connections[client_id].response_queue != NULL) {
                munmap((void *)connections[client_id].response_queue,
                       shared_mapping_size(response_queue_size));
            }
            if (connections[client_id].request_data_area != NULL) {
                munmap(connections[client_id].request_data_area,
                       shared_mapping_size(request_data_size));
            }
            if (connections[client_id].response_data_area != NULL) {
                munmap(connections[client_id].response_data_area,
                       shared_mapping_size(response_data_size));
            }
        }
    }

    if (control != NULL)
        munmap((void *)control, shared_mapping_size(sizeof(*control)));
    if (timing.client_req_start_ts_ns != NULL) {
        munmap((void *)timing.client_req_start_ts_ns,
               shared_mapping_size(sizeof(*timing.client_req_start_ts_ns) *
                                   total_requests));
    }
    if (timing.client_resp_done_ts_ns != NULL) {
        munmap((void *)timing.client_resp_done_ts_ns,
               shared_mapping_size(sizeof(*timing.client_resp_done_ts_ns) *
                                   total_requests));
    }
    if (timing.server_req_observe_ts_ns != NULL) {
        munmap((void *)timing.server_req_observe_ts_ns,
               shared_mapping_size(sizeof(*timing.server_req_observe_ts_ns) *
                                   total_requests));
    }
    if (timing.server_exec_done_ts_ns != NULL) {
        munmap((void *)timing.server_exec_done_ts_ns,
               shared_mapping_size(sizeof(*timing.server_exec_done_ts_ns) *
                                   total_requests));
    }
    if (timing.server_resp_done_ts_ns != NULL) {
        munmap((void *)timing.server_resp_done_ts_ns,
               shared_mapping_size(sizeof(*timing.server_resp_done_ts_ns) *
                                   total_requests));
    }
    if (timing.server_loop_start_ts_ns != NULL) {
        munmap((void *)timing.server_loop_start_ts_ns,
               shared_mapping_size(sizeof(*timing.server_loop_start_ts_ns)));
    }
    free(connections);
    free(child_pids);
    return rc == 0 ? 0 : 1;
}
