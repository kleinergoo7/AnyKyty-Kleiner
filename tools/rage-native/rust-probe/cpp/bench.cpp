#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <unordered_map>
#include <vector>

struct Key {
    uint64_t a, b, c, d;
    bool operator==(const Key &other) const {
        return a == other.a && b == other.b && c == other.c && d == other.d;
    }
};

struct KeyHash {
    size_t operator()(const Key &k) const {
        uint64_t h = k.a ^ 0x9e3779b97f4a7c15ULL;
        h ^= k.b + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        h ^= k.c + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        h ^= k.d + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        return static_cast<size_t>(h);
    }
};

struct Slot {
    uint32_t generation = 0;
    int32_t state = 0;
    uint64_t active_token = 0;
};

static double median_ns(std::vector<double> samples, uint64_t iterations) {
    std::sort(samples.begin(), samples.end());
    return samples[samples.size() / 2] / static_cast<double>(iterations);
}

template <typename F>
static void bench(const char *name, uint64_t iterations, F body) {
    std::vector<double> samples;
    uint64_t sink = 0;
    for (int run = 0; run < 5; run++) {
        auto start = std::chrono::steady_clock::now();
        for (uint64_t i = 0; i < iterations; i++) {
            sink += body();
        }
        auto end = std::chrono::steady_clock::now();
        samples.push_back(static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count()));
    }
    std::printf("%s median_ns_per_op=%.2f sink=%llu\n", name, median_ns(samples, iterations), static_cast<unsigned long long>(sink));
}

int main(int argc, char **argv) {
    uint64_t iterations = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 200000;
    std::unordered_map<Key, uint64_t, KeyHash> cache;
    cache.reserve(10000);
    for (uint64_t i = 0; i < 10000; i++) {
        cache.insert({Key{i ^ 0xa5a5, i * 3, i * 5, 7}, i});
    }
    uint32_t expected[8];
    uint32_t generations[8];
    for (uint32_t i = 0; i < 8; i++) {
        expected[i] = i;
        generations[i] = i;
    }
    uint64_t cursor = 0;
    bench("template_cache_get_hit_10k", iterations, [&]() -> uint64_t {
        cursor = (cursor + 1) % 10000;
        bool valid = true;
        for (uint32_t i = 0; i < 8; i++) {
            valid = valid && expected[i] == generations[i];
        }
        if (!valid) return 0;
        auto found = cache.find(Key{cursor ^ 0xa5a5, cursor * 3, cursor * 5, 7});
        return found == cache.end() ? 0 : found->second;
    });

    std::unordered_map<uint64_t, uint64_t> catalog;
    catalog.reserve(10000);
    for (uint64_t i = 0; i < 10000; i++) {
        uint64_t key = i * 0x9e3779b97f4a7c15ULL ^ (static_cast<uint64_t>(i % 4) * 0x9e3779b97f4a7c15ULL);
        catalog.insert({key, i});
    }
    cursor = 0;
    bench("shader_catalog_get_hit_10k", iterations, [&]() -> uint64_t {
        cursor = (cursor + 1) % 10000;
        uint64_t key = cursor * 0x9e3779b97f4a7c15ULL ^ (static_cast<uint64_t>(cursor % 4) * 0x9e3779b97f4a7c15ULL);
        auto found = catalog.find(key);
        return found == catalog.end() ? 0 : found->second;
    });

    std::vector<Slot> slots(1024);
    uint64_t next_token = 1;
    cursor = 0;
    bench("lifetime_acquire_release", iterations, [&]() -> uint64_t {
        cursor = (cursor + 1) % 1024;
        Slot &slot = slots[cursor];
        if (slot.state != 0) return 0;
        slot.state = 1;
        slot.active_token = next_token++;
        uint64_t token = slot.active_token;
        if (slot.active_token == token) slot.state = 0;
        return token;
    });

    const size_t nodes = 1000;
    std::vector<std::vector<size_t>> edges(nodes);
    for (size_t i = 0; i + 1 < nodes; i++) edges[i].push_back(i + 1);
    uint64_t topo_iterations = std::max<uint64_t>(iterations / 100, 100);
    bench("pass_graph_topo_1000_nodes", topo_iterations, [&]() -> uint64_t {
        std::vector<size_t> indegree(nodes, 0);
        for (auto &targets : edges) {
            for (size_t target : targets) indegree[target]++;
        }
        std::set<size_t> ready;
        for (size_t i = 0; i < nodes; i++) {
            if (indegree[i] == 0) ready.insert(i);
        }
        size_t count = 0;
        while (!ready.empty()) {
            size_t node = *ready.begin();
            ready.erase(ready.begin());
            count++;
            for (size_t target : edges[node]) {
                if (--indegree[target] == 0) ready.insert(target);
            }
        }
        return count;
    });
    return 0;
}
