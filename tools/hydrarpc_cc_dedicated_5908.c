#define _GNU_SOURCE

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

#define CACHELINE_SIZE 64u
#define NOTIFY_SLOT_SIZE 16u

struct NotifyQueueSlot {
    volatile uint64_t word;
    uint64_t reserved;
} __attribute__((aligned(NOTIFY_SLOT_SIZE)));

struct RequestLine {
    uint8_t payload[CACHELINE_SIZE];
} __attribute__((aligned(CACHELINE_SIZE)));

struct ResponseLine {
    uint8_t payload[CACHELINE_SIZE];
} __attribute__((aligned(CACHELINE_SIZE)));

struct Connection {
    volatile struct NotifyQueueSlot *request_queue;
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
_Static_assert(sizeof(struct RequestLine) == CACHELINE_SIZE,
               "RequestLine must occupy exactly one cacheline");
_Static_assert(sizeof(struct ResponseLine) == CACHELINE_SIZE,
               "ResponseLine must occupy exactly one cacheline");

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
cpu_relax(void)
{
    asm volatile("pause" : : : "memory");
}

static uint64_t
parse_u64(const char *name, const char *value)
{
    char *end = NULL;
    unsigned long long parsed = strtoull(value, &end, 10);

    if (!value[0] || (end && *end != '\0')) {
        fprintf(stderr, "invalid %s: %s\n", name, value);
        exit(2);
    }

    return (uint64_t)parsed;
}

static inline size_t
request_result_index(uint64_t client_id, uint64_t req_id, uint64_t request_count)
{
    return (size_t)(client_id * request_count + req_id);
}

static inline uint64_t
data_offset(uint64_t slot)
{
    return slot * CACHELINE_SIZE;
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

static inline uint64_t
load_notify_word_remote(volatile struct NotifyQueueSlot *queue_slot)
{
    return __atomic_load_n((const uint64_t *)&queue_slot->word, __ATOMIC_ACQUIRE);
}

static inline void
write_notify_word_remote(volatile struct NotifyQueueSlot *queue_slot,
                         uint64_t notify_word)
{
    __atomic_store_n((uint64_t *)&queue_slot->word, notify_word, __ATOMIC_RELEASE);
}

static inline void
clear_notify_word_remote(volatile struct NotifyQueueSlot *queue_slot)
{
    __atomic_store_n((uint64_t *)&queue_slot->word, 0, __ATOMIC_RELEASE);
}

static void
init_notify_ring(volatile struct NotifyQueueSlot *queue, uint64_t slot_count)
{
    for (uint64_t slot = 0; slot < slot_count; slot++)
        clear_notify_word_remote(notify_queue_slot_at(queue, slot));
}

static inline struct RequestLine *
request_at_offset(struct Connection *connection, uint64_t offset)
{
    return (struct RequestLine *)(void *)(connection->request_data_area + offset);
}

static inline struct ResponseLine *
response_at_offset(struct Connection *connection, uint64_t offset)
{
    return (struct ResponseLine *)(void *)(connection->response_data_area + offset);
}

static inline void
store_request_remote(struct RequestLine *dst, const struct RequestLine *src)
{
    memcpy(dst, src, sizeof(*src));
}

static inline void
load_request_remote(struct RequestLine *dst, const struct RequestLine *src)
{
    memcpy(dst, src, sizeof(*src));
}

static inline void
store_response_remote(struct ResponseLine *dst, const struct ResponseLine *src)
{
    memcpy(dst, src, sizeof(*src));
}

static inline void
load_response_remote(struct ResponseLine *dst, const struct ResponseLine *src)
{
    memcpy(dst, src, sizeof(*src));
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

static void
fill_payload(uint64_t client_id, uint64_t req_id, uint8_t *payload)
{
    uint64_t seed = (client_id + 1u) * 0x9e3779b97f4a7c15ull;
    seed ^= (req_id + 1u) * 0xbf58476d1ce4e5b9ull;

    for (size_t i = 0; i < CACHELINE_SIZE; i++) {
        seed ^= seed >> 12;
        seed ^= seed << 25;
        seed ^= seed >> 27;
        payload[i] = (uint8_t)((seed * 0x2545f4914f6cdd1dull) >> 56);
    }
}

static int
run_server(struct Connection *connections,
           uint64_t client_count,
           uint64_t request_count,
           uint64_t slot_count,
           int server_cpu,
           struct RequestTimingData *timing,
           struct SharedControl *control)
{
    uint64_t *next_seq = calloc((size_t)client_count, sizeof(*next_seq));
    uint64_t completed_total = 0;
    uint64_t next_client_hint = 0;
    struct RequestLine request_local;
    struct ResponseLine response_local;

    if (next_seq == NULL) {
        fprintf(stderr, "server tracking allocation failed\n");
        set_control_error(control);
        free(next_seq);
        return 1;
    }

    if (pin_to_cpu(server_cpu) != 0) {
        fprintf(stderr, "failed to pin server to cpu %d\n", server_cpu);
        set_control_error(control);
        free(next_seq);
        return 1;
    }

    signal_ready_and_wait(control);
    store_shared_u64(timing->server_loop_start_ts_ns, m5_rpns_ns());

    while (completed_total < client_count * request_count &&
           !control_has_error(control)) {
        int made_progress = 0;

        for (uint64_t scanned = 0;
             scanned < client_count &&
             completed_total < client_count * request_count;
             scanned++) {
            uint64_t client_id = (next_client_hint + scanned) % client_count;
            uint64_t seq = next_seq[client_id];
            uint64_t slot = 0;
            uint64_t request_notify = 0;
            uint64_t request_offset = 0;
            uint64_t response_offset = 0;
            uint64_t server_req_observe_ts = 0;
            uint64_t server_exec_done_ts = 0;
            uint64_t server_resp_done_ts = 0;
            size_t index = 0;
            struct Connection *connection = &connections[client_id];
            volatile struct NotifyQueueSlot *request_queue_slot = NULL;
            volatile struct NotifyQueueSlot *response_queue_slot = NULL;
            struct RequestLine *request = NULL;
            struct ResponseLine *response = NULL;

            if (seq >= request_count)
                continue;

            slot = seq % slot_count;
            request_queue_slot =
                notify_queue_slot_at(connection->request_queue, slot);
            response_queue_slot =
                notify_queue_slot_at(connection->response_queue, slot);
            request_notify = load_notify_word_remote(request_queue_slot);
            if (!notify_is_valid(request_notify))
                continue;
            if (notify_is_valid(load_notify_word_remote(response_queue_slot)))
                continue;

            index = request_result_index(client_id, seq, request_count);
            server_req_observe_ts = m5_rpns_ns();
            request_offset = notify_offset(request_notify);
            response_offset = data_offset(slot);
            request = request_at_offset(connection, request_offset);
            response = response_at_offset(connection, response_offset);
            load_request_remote(&request_local, request);
            server_exec_done_ts = m5_rpns_ns();

            clear_notify_word_remote(request_queue_slot);
            memcpy(response_local.payload,
                   request_local.payload,
                   sizeof(response_local.payload));
            store_response_remote(response, &response_local);
            write_notify_word_remote(response_queue_slot,
                                     make_notify_word(response_offset));
            server_resp_done_ts = m5_rpns_ns();
            store_shared_u64(&timing->server_req_observe_ts_ns[index],
                             server_req_observe_ts);
            store_shared_u64(&timing->server_exec_done_ts_ns[index],
                             server_exec_done_ts);
            store_shared_u64(&timing->server_resp_done_ts_ns[index],
                             server_resp_done_ts);

            next_seq[client_id]++;
            completed_total++;
            next_client_hint = (client_id + 1) % client_count;
            made_progress = 1;
            break;
        }

        if (!made_progress)
            cpu_relax();
    }

    free(next_seq);
    return control_has_error(control) ? 1 : 0;
}

static int
run_client(struct Connection *connection,
           uint64_t client_count,
           uint64_t client_id,
           uint64_t request_count,
           uint64_t window_size,
           uint64_t slot_count,
           struct RequestTimingData *timing,
           struct SharedControl *control)
{
    uint64_t sent = 0;
    uint64_t completed = 0;
    int first_response_counted = 0;
    struct RequestLine request_local;
    struct ResponseLine response_local;

    if (pin_to_cpu((int)client_id) != 0) {
        fprintf(stderr, "failed to pin client %" PRIu64 " to cpu %" PRIu64 "\n",
                client_id,
                client_id);
        set_control_error(control);
        return 1;
    }

    signal_ready_and_wait(control);

    while (completed < request_count && !control_has_error(control)) {
        int made_progress = 0;
        uint64_t first_round_done =
            __atomic_load_n((const uint64_t *)&control->first_response_count,
                            __ATOMIC_ACQUIRE);
        uint64_t active_window_size =
            (first_round_done >= client_count) ? window_size : 1u;

        if (sent < request_count && (sent - completed) < active_window_size) {
            uint64_t slot = sent % slot_count;
            uint64_t request_offset = data_offset(slot);
            volatile struct NotifyQueueSlot *request_queue_slot =
                notify_queue_slot_at(connection->request_queue, slot);

            if (!notify_is_valid(load_notify_word_remote(request_queue_slot))) {
                size_t index = request_result_index(client_id, sent, request_count);

                store_shared_u64(&timing->client_req_start_ts_ns[index],
                                 m5_rpns_ns());
                fill_payload(client_id, sent, request_local.payload);
                store_request_remote(request_at_offset(connection, request_offset),
                                     &request_local);
                write_notify_word_remote(request_queue_slot,
                                         make_notify_word(request_offset));
                sent++;
                made_progress = 1;
            }
        }

        if (completed < sent) {
            uint64_t slot = completed % slot_count;
            volatile struct NotifyQueueSlot *response_queue_slot =
                notify_queue_slot_at(connection->response_queue, slot);
            uint64_t response_notify = load_notify_word_remote(response_queue_slot);

            if (notify_is_valid(response_notify)) {
                size_t index =
                    request_result_index(client_id, completed, request_count);
                uint64_t response_offset = notify_offset(response_notify);

                load_response_remote(&response_local,
                                     response_at_offset(connection, response_offset));
                store_shared_u64(&timing->client_resp_done_ts_ns[index],
                                 m5_rpns_ns());
                clear_notify_word_remote(response_queue_slot);
                completed++;
                made_progress = 1;

                if (!first_response_counted && completed == 1) {
                    __atomic_fetch_add(&control->first_response_count,
                                       1,
                                       __ATOMIC_RELEASE);
                    first_response_counted = 1;
                }
            }
        }

        if (!made_progress)
            cpu_relax();
    }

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

int
main(int argc, char **argv)
{
    uint64_t client_count = 1;
    uint64_t request_count = 30;
    uint64_t window_size = 1;
    uint64_t slot_count = 1024;
    int cxl_node = 1;
    int server_cpu = -1;
    long online_cpus = sysconf(_SC_NPROCESSORS_ONLN);
    size_t request_queue_size = 0;
    size_t response_queue_size = 0;
    size_t request_data_size = 0;
    size_t response_data_size = 0;
    uint64_t total_requests = 0;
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
        } else if (strcmp(argv[i], "--cxl-node") == 0 && i + 1 < argc) {
            cxl_node = (int)parse_u64("cxl-node", argv[++i]);
        } else if (strcmp(argv[i], "--server-cpu") == 0 && i + 1 < argc) {
            server_cpu = (int)parse_u64("server-cpu", argv[++i]);
        } else if (strcmp(argv[i], "--help") == 0 ||
                   strcmp(argv[i], "-h") == 0) {
            printf("Usage: %s [--client-count N] [--count-per-client N] "
                   "[--window-size N] [--slot-count N] "
                   "[--cxl-node N] [--server-cpu N]\n",
                   argv[0]);
            return 0;
        } else {
            fprintf(stderr, "unknown argument: %s\n", argv[i]);
            return 2;
        }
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
    request_queue_size = sizeof(struct NotifyQueueSlot) * slot_count;
    response_queue_size = sizeof(struct NotifyQueueSlot) * slot_count;
    request_data_size = sizeof(struct RequestLine) * slot_count;
    response_data_size = sizeof(struct ResponseLine) * slot_count;

    connections = calloc((size_t)client_count, sizeof(*connections));
    child_pids = calloc((size_t)(client_count + 1), sizeof(*child_pids));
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

    for (uint64_t client_id = 0; client_id < client_count; client_id++) {
        connections[client_id].request_queue =
            alloc_shared_cxl(request_queue_size, cxl_node);
        connections[client_id].response_queue =
            alloc_shared_cxl(response_queue_size, cxl_node);
        connections[client_id].request_data_area =
            alloc_shared_cxl(request_data_size, cxl_node);
        connections[client_id].response_data_area =
            alloc_shared_cxl(response_data_size, cxl_node);
        init_notify_ring(connections[client_id].request_queue, slot_count);
        init_notify_ring(connections[client_id].response_queue, slot_count);
    }

    for (uint64_t child_index = 0; child_index < client_count + 1; child_index++) {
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

            if (child_index == 0) {
                child_rc = run_server(connections,
                                      client_count,
                                      request_count,
                                      slot_count,
                                      server_cpu,
                                      &timing,
                                      control);
            } else {
                uint64_t client_id = child_index - 1u;

                child_rc = run_client(&connections[client_id],
                                      client_count,
                                      client_id,
                                      request_count,
                                      window_size,
                                      slot_count,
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

    write_results(stdout, rc == 0 ? 0 : 1, client_count, request_count,
                  &timing);

cleanup:
    if (connections != NULL) {
        for (uint64_t client_id = 0; client_id < client_count; client_id++) {
            if (connections[client_id].request_queue != NULL) {
                munmap((void *)connections[client_id].request_queue,
                       shared_mapping_size(request_queue_size));
            }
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
