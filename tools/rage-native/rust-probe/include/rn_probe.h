#ifndef RN_PROBE_H
#define RN_PROBE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

uint32_t rn_abi_version(void);
void *rn_lifetime_new(uint32_t capacity);
void rn_lifetime_free(void *policy);
int32_t rn_lifetime_acquire(void *policy, uint64_t packed_id, uint8_t mode, uint64_t *out_token);
int32_t rn_lifetime_release(void *policy, uint64_t token);
int32_t rn_lifetime_retire(void *policy, uint64_t packed_id);
void *rn_cache_new(void);
void rn_cache_free(void *cache);
int32_t rn_cache_put(void *cache, uint64_t pass_hash, uint64_t pipeline_hash, uint64_t layout_hash, uint64_t feature_hash, uint64_t template_id);
int32_t rn_cache_get(void *cache, uint64_t pass_hash, uint64_t pipeline_hash, uint64_t layout_hash, uint64_t feature_hash, const uint32_t *expected, uint32_t expected_count, const uint32_t *generations, uint64_t *out_template);
int32_t rn_graph_topo(uint32_t node_count, const uint32_t *edges, uint32_t edge_count, uint32_t *out_order, uint32_t *out_len);

#ifdef __cplusplus
}
#endif

#endif
