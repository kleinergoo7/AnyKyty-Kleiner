use native_backend_probe::*;
use std::time::Instant;

fn median_ns(samples: &mut Vec<f64>) -> f64 {
    samples.sort_by(|a, b| a.partial_cmp(b).unwrap());
    samples[samples.len() / 2]
}

fn bench<F: FnMut() -> u64>(name: &str, iterations: u64, mut body: F) {
    let mut samples = Vec::new();
    let mut sink = 0u64;
    for _ in 0..5 {
        let start = Instant::now();
        for _ in 0..iterations {
            sink = sink.wrapping_add(body());
        }
        samples.push(start.elapsed().as_nanos() as f64 / iterations as f64);
    }
    println!("{name} median_ns_per_op={:.2} sink={sink}", median_ns(&mut samples));
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    let iterations: u64 = args.get(1).and_then(|value| value.parse().ok()).unwrap_or(200_000);
    let mut cache = TemplateCache::new();
    let mut expected = Vec::new();
    let mut bindings = Vec::new();
    for i in 0..10_000u64 {
        cache.put(
            TemplateKey {
                pass_hash: i ^ 0xa5a5,
                pipeline_hash: i.wrapping_mul(3),
                layout_hash: i.wrapping_mul(5),
                feature_hash: 7,
            },
            i,
        );
    }
    for slot in 0..8u32 {
        expected.push(slot);
        bindings.push(Binding {
            slot_generation: slot,
            offset: 0,
        });
    }
    let mut cursor = 0u64;
    bench("template_cache_get_hit_10k", iterations, || {
        cursor = (cursor + 1) % 10_000;
        let key = TemplateKey {
            pass_hash: cursor ^ 0xa5a5,
            pipeline_hash: cursor.wrapping_mul(3),
            layout_hash: cursor.wrapping_mul(5),
            feature_hash: 7,
        };
        cache.get(&key, &expected, &bindings).unwrap_or(0)
    });

    let mut catalog = ShaderCatalog::new();
    for i in 0..10_000u64 {
        catalog.put(i.wrapping_mul(0x9e37_79b9), (i % 4) as u32, i);
    }
    let mut cursor = 0u64;
    bench("shader_catalog_get_hit_10k", iterations, || {
        cursor = (cursor + 1) % 10_000;
        catalog
            .get(cursor.wrapping_mul(0x9e37_79b9), (cursor % 4) as u32)
            .unwrap_or(0)
    });

    let mut policy = LifetimePolicy::new(1024);
    let mut cursor = 0u64;
    bench("lifetime_acquire_release", iterations, || {
        cursor = (cursor + 1) % 1024;
        let id = pack_id(cursor as u32, 0);
        let token = policy.acquire(id, MODE_NATIVE).unwrap();
        policy.release(token).unwrap();
        token
    });

    let mut graph = PassGraph::new();
    for _ in 0..1000 {
        graph.add_node();
    }
    for i in 0..999usize {
        graph.add_edge(i, i + 1).unwrap();
    }
    let topo_iterations = (iterations / 100).max(100);
    bench("pass_graph_topo_1000_nodes", topo_iterations, || {
        graph.topo_sort().map(|order| order.len() as u64).unwrap_or(0)
    });

    println!("cache_len={} catalog_len={} graph_len={}", cache.len(), catalog.len(), graph.len());
}
