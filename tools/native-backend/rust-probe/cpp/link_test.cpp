#include "rn_probe.h"

#include <cstdint>
#include <cstdio>
#include <vector>

static int failures = 0;

static void check(bool condition, const char *name) {
    if (!condition) {
        std::fprintf(stderr, "FAIL %s\n", name);
        failures++;
    }
}

int main() {
    check(rn_abi_version() == ((1u << 16) | 1u), "abi_version");
    void *policy = rn_lifetime_new(4);
    check(policy != nullptr, "lifetime_new");
    uint64_t token = 0;
    uint64_t id = 1;
    check(rn_lifetime_acquire(policy, id, 0, &token) == 0, "acquire");
    check(rn_lifetime_acquire(policy, id, 1, nullptr) == 1, "null_out_rejected");
    uint64_t second = 0;
    check(rn_lifetime_acquire(policy, id, 1, &second) == 3, "conflict");
    check(rn_lifetime_release(policy, token) == 0, "release");
    check(rn_lifetime_release(policy, token) == 2, "double_release_stale");
    check(rn_lifetime_retire(policy, id) == 0, "retire");
    check(rn_lifetime_acquire(policy, id, 0, &second) == 2, "stale_generation");
    rn_lifetime_free(policy);

    void *cache = rn_cache_new();
    check(cache != nullptr, "cache_new");
    check(rn_cache_put(cache, 1, 2, 3, 4, 77) == 0, "cache_put");
    uint32_t expected[2] = {5, 9};
    uint32_t generations[2] = {5, 9};
    uint64_t found = 0;
    check(rn_cache_get(cache, 1, 2, 3, 4, expected, 2, generations, &found) == 0 && found == 77, "cache_get");
    generations[1] = 8;
    check(rn_cache_get(cache, 1, 2, 3, 4, expected, 2, generations, &found) == 5, "cache_stale_binding");
    rn_cache_free(cache);

    uint32_t edges[] = {0, 2, 1, 2, 2, 3};
    uint32_t order[4] = {0, 0, 0, 0};
    uint32_t length = 0;
    check(rn_graph_topo(4, edges, 6, order, &length) == 0 && length == 4, "graph_topo");
    check(order[0] == 0 && order[1] == 1 && order[2] == 2 && order[3] == 3, "graph_order");
    uint32_t cycle[] = {0, 1, 1, 0};
    check(rn_graph_topo(2, cycle, 4, order, &length) == 4, "graph_cycle");
    std::vector<uint32_t> unused;
    check(rn_graph_topo(0, nullptr, 0, nullptr, &length) == 1, "graph_invalid");
    std::printf(failures == 0 ? "LINK_TEST_PASS\n" : "LINK_TEST_FAIL %d\n", failures);
    return failures == 0 ? 0 : 1;
}
