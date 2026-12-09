use std::collections::{BTreeSet, HashMap};
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::ptr;

pub const ABI_VERSION: u32 = (1 << 16) | 1;
pub const OK: i32 = 0;
pub const ERR_INVALID: i32 = 1;
pub const ERR_STALE: i32 = 2;
pub const ERR_CONFLICT: i32 = 3;
pub const ERR_CYCLE: i32 = 4;
pub const ERR_NOT_FOUND: i32 = 5;
pub const ERR_PANIC: i32 = 6;

pub const MODE_NATIVE: u8 = 0;
pub const MODE_FALLBACK: u8 = 1;
pub const MODE_SHARED_READ: u8 = 2;

#[derive(Clone, Copy, PartialEq, Eq, Hash, Debug)]
pub struct TemplateKey {
    pub pass_hash: u64,
    pub pipeline_hash: u64,
    pub layout_hash: u64,
    pub feature_hash: u64,
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Binding {
    pub slot_generation: u32,
    pub offset: u64,
}

pub fn validate_bindings(expected: &[u32], actual: &[Binding]) -> bool {
    if expected.len() != actual.len() {
        return false;
    }
    expected
        .iter()
        .zip(actual.iter())
        .all(|(generation, binding)| *generation == binding.slot_generation)
}

#[derive(Default)]
pub struct TemplateCache {
    entries: HashMap<TemplateKey, u64>,
}

impl TemplateCache {
    pub fn new() -> Self {
        Self::default()
    }
    pub fn put(&mut self, key: TemplateKey, template_id: u64) {
        self.entries.insert(key, template_id);
    }
    pub fn get(&self, key: &TemplateKey, expected: &[u32], actual: &[Binding]) -> Option<u64> {
        if !validate_bindings(expected, actual) {
            return None;
        }
        self.entries.get(key).copied()
    }
    pub fn len(&self) -> usize {
        self.entries.len()
    }
}

#[derive(Default)]
pub struct ShaderCatalog {
    entries: HashMap<u64, u64>,
}

impl ShaderCatalog {
    pub fn new() -> Self {
        Self::default()
    }
    pub fn put(&mut self, guest_hash: u64, variant: u32, entry_id: u64) {
        let key = guest_hash ^ ((variant as u64).wrapping_mul(0x9e37_79b9_7f4a_7c15));
        self.entries.insert(key, entry_id);
    }
    pub fn get(&self, guest_hash: u64, variant: u32) -> Option<u64> {
        let key = guest_hash ^ ((variant as u64).wrapping_mul(0x9e37_79b9_7f4a_7c15));
        self.entries.get(&key).copied()
    }
    pub fn len(&self) -> usize {
        self.entries.len()
    }
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum SlotState {
    Free,
    Exclusive(u8),
    SharedRead(u32),
}

struct Slot {
    generation: u32,
    state: SlotState,
}

struct TokenRecord {
    slot_index: u32,
    generation: u32,
    mode: u8,
    active: bool,
    epoch: u32,
}

pub struct LifetimePolicy {
    slots: Vec<Slot>,
    tokens: Vec<TokenRecord>,
    free_tokens: Vec<usize>,
}

pub fn pack_id(index: u32, generation: u32) -> u64 {
    ((generation as u64) << 32) | index as u64
}

pub fn unpack_id(packed: u64) -> (u32, u32) {
    ((packed & 0xffff_ffff) as u32, (packed >> 32) as u32)
}

impl LifetimePolicy {
    pub fn new(capacity: usize) -> Self {
        Self {
            slots: (0..capacity)
                .map(|_| Slot {
                    generation: 0,
                    state: SlotState::Free,
                })
                .collect(),
            tokens: Vec::new(),
            free_tokens: Vec::new(),
        }
    }

    pub fn acquire(&mut self, packed_id: u64, mode: u8) -> Result<u64, i32> {
        if mode > MODE_SHARED_READ {
            return Err(ERR_INVALID);
        }
        let (index, generation) = unpack_id(packed_id);
        let slot = self.slots.get_mut(index as usize).ok_or(ERR_INVALID)?;
        if slot.generation != generation {
            return Err(ERR_STALE);
        }
        match (slot.state, mode) {
            (SlotState::Free, MODE_SHARED_READ) => slot.state = SlotState::SharedRead(1),
            (SlotState::Free, m) => slot.state = SlotState::Exclusive(m),
            (SlotState::SharedRead(count), MODE_SHARED_READ) => {
                slot.state = SlotState::SharedRead(count.saturating_add(1))
            }
            _ => return Err(ERR_CONFLICT),
        }
        let token_index = match self.free_tokens.pop() {
            Some(existing) => existing,
            None => {
                self.tokens.push(TokenRecord {
                    slot_index: 0,
                    generation: 0,
                    mode: 0,
                    active: false,
                    epoch: 0,
                });
                self.tokens.len() - 1
            }
        };
        let record = &mut self.tokens[token_index];
        record.slot_index = index;
        record.generation = generation;
        record.mode = mode;
        record.active = true;
        record.epoch = record.epoch.wrapping_add(1).max(1);
        Ok(((record.epoch as u64) << 32) | token_index as u64)
    }

    pub fn release(&mut self, token: u64) -> Result<(), i32> {
        let token_index = (token & 0xffff_ffff) as usize;
        let epoch = (token >> 32) as u32;
        let record = self.tokens.get_mut(token_index).ok_or(ERR_STALE)?;
        if !record.active || record.epoch != epoch {
            return Err(ERR_STALE);
        }
        let (slot_index, generation, mode) = (record.slot_index, record.generation, record.mode);
        record.active = false;
        self.free_tokens.push(token_index);
        let slot = self
            .slots
            .get_mut(slot_index as usize)
            .ok_or(ERR_INVALID)?;
        if slot.generation != generation {
            return Err(ERR_STALE);
        }
        match (slot.state, mode) {
            (SlotState::Exclusive(held), m) if held == m => slot.state = SlotState::Free,
            (SlotState::SharedRead(count), MODE_SHARED_READ) => {
                slot.state = if count <= 1 {
                    SlotState::Free
                } else {
                    SlotState::SharedRead(count - 1)
                };
            }
            _ => return Err(ERR_STALE),
        }
        Ok(())
    }

    pub fn retire(&mut self, packed_id: u64) -> Result<(), i32> {
        let (index, generation) = unpack_id(packed_id);
        let slot = self.slots.get_mut(index as usize).ok_or(ERR_INVALID)?;
        if slot.generation != generation {
            return Err(ERR_STALE);
        }
        if slot.state != SlotState::Free {
            return Err(ERR_CONFLICT);
        }
        slot.generation = slot.generation.wrapping_add(1);
        Ok(())
    }

    pub fn generation(&self, index: u32) -> Option<u32> {
        self.slots.get(index as usize).map(|slot| slot.generation)
    }

    pub fn is_free(&self, index: u32) -> Option<bool> {
        self.slots
            .get(index as usize)
            .map(|slot| slot.state == SlotState::Free)
    }
}

#[derive(Default)]
pub struct PassGraph {
    edges: Vec<Vec<usize>>,
}

impl PassGraph {
    pub fn new() -> Self {
        Self::default()
    }
    pub fn add_node(&mut self) -> usize {
        self.edges.push(Vec::new());
        self.edges.len() - 1
    }
    pub fn add_edge(&mut self, from: usize, to: usize) -> Result<(), i32> {
        if from >= self.edges.len() || to >= self.edges.len() || from == to {
            return Err(ERR_INVALID);
        }
        if !self.edges[from].contains(&to) {
            self.edges[from].push(to);
        }
        Ok(())
    }
    pub fn len(&self) -> usize {
        self.edges.len()
    }
    pub fn topo_sort(&self) -> Result<Vec<usize>, i32> {
        let mut indegree = vec![0usize; self.edges.len()];
        for targets in &self.edges {
            for target in targets {
                indegree[*target] += 1;
            }
        }
        let mut ready: BTreeSet<usize> = indegree
            .iter()
            .enumerate()
            .filter(|(_, degree)| **degree == 0)
            .map(|(node, _)| node)
            .collect();
        let mut order = Vec::with_capacity(self.edges.len());
        while let Some(node) = ready.iter().next().copied() {
            ready.remove(&node);
            order.push(node);
            for target in &self.edges[node] {
                indegree[*target] -= 1;
                if indegree[*target] == 0 {
                    ready.insert(*target);
                }
            }
        }
        if order.len() != self.edges.len() {
            return Err(ERR_CYCLE);
        }
        Ok(order)
    }
}

fn guard<T, F: FnOnce() -> Result<T, i32>>(body: F) -> (i32, Option<T>) {
    match catch_unwind(AssertUnwindSafe(body)) {
        Ok(Ok(value)) => (OK, Some(value)),
        Ok(Err(code)) => (code, None),
        Err(_) => (ERR_PANIC, None),
    }
}

#[no_mangle]
pub extern "C" fn rn_abi_version() -> u32 {
    ABI_VERSION
}

#[no_mangle]
pub extern "C" fn rn_lifetime_new(capacity: u32) -> *mut LifetimePolicy {
    if capacity == 0 {
        return ptr::null_mut();
    }
    match catch_unwind(AssertUnwindSafe(|| LifetimePolicy::new(capacity as usize))) {
        Ok(policy) => Box::into_raw(Box::new(policy)),
        Err(_) => ptr::null_mut(),
    }
}

#[no_mangle]
pub extern "C" fn rn_lifetime_free(policy: *mut LifetimePolicy) {
    if !policy.is_null() {
        let _ = catch_unwind(AssertUnwindSafe(|| {
            unsafe { drop(Box::from_raw(policy)) };
        }));
    }
}

#[no_mangle]
pub extern "C" fn rn_lifetime_acquire(
    policy: *mut LifetimePolicy,
    packed_id: u64,
    mode: u8,
    out_token: *mut u64,
) -> i32 {
    if policy.is_null() || out_token.is_null() {
        return ERR_INVALID;
    }
    let (code, token) = guard(|| unsafe { &mut *policy }.acquire(packed_id, mode));
    if let Some(token) = token {
        unsafe { *out_token = token };
    }
    code
}

#[no_mangle]
pub extern "C" fn rn_lifetime_release(policy: *mut LifetimePolicy, token: u64) -> i32 {
    if policy.is_null() {
        return ERR_INVALID;
    }
    guard(|| unsafe { &mut *policy }.release(token)).0
}

#[no_mangle]
pub extern "C" fn rn_lifetime_retire(policy: *mut LifetimePolicy, packed_id: u64) -> i32 {
    if policy.is_null() {
        return ERR_INVALID;
    }
    guard(|| unsafe { &mut *policy }.retire(packed_id)).0
}

#[no_mangle]
pub extern "C" fn rn_cache_new() -> *mut TemplateCache {
    match catch_unwind(AssertUnwindSafe(TemplateCache::new)) {
        Ok(cache) => Box::into_raw(Box::new(cache)),
        Err(_) => ptr::null_mut(),
    }
}

#[no_mangle]
pub extern "C" fn rn_cache_free(cache: *mut TemplateCache) {
    if !cache.is_null() {
        let _ = catch_unwind(AssertUnwindSafe(|| {
            unsafe { drop(Box::from_raw(cache)) };
        }));
    }
}

#[no_mangle]
pub extern "C" fn rn_cache_put(
    cache: *mut TemplateCache,
    pass_hash: u64,
    pipeline_hash: u64,
    layout_hash: u64,
    feature_hash: u64,
    template_id: u64,
) -> i32 {
    if cache.is_null() {
        return ERR_INVALID;
    }
    guard::<(), _>(|| {
        unsafe { &mut *cache }.put(
            TemplateKey {
                pass_hash,
                pipeline_hash,
                layout_hash,
                feature_hash,
            },
            template_id,
        );
        Ok(())
    })
    .0
}

#[no_mangle]
pub extern "C" fn rn_cache_get(
    cache: *mut TemplateCache,
    pass_hash: u64,
    pipeline_hash: u64,
    layout_hash: u64,
    feature_hash: u64,
    expected: *const u32,
    expected_count: u32,
    generations: *const u32,
    out_template: *mut u64,
) -> i32 {
    if cache.is_null() || out_template.is_null() {
        return ERR_INVALID;
    }
    if expected_count > 0 && (expected.is_null() || generations.is_null()) {
        return ERR_INVALID;
    }
    let expected_slice: &[u32] = if expected_count == 0 {
        &[]
    } else {
        unsafe { std::slice::from_raw_parts(expected, expected_count as usize) }
    };
    let bindings: Vec<Binding> = if expected_count == 0 {
        Vec::new()
    } else {
        let actual = unsafe { std::slice::from_raw_parts(generations, expected_count as usize) };
        actual
            .iter()
            .map(|generation| Binding {
                slot_generation: *generation,
                offset: 0,
            })
            .collect()
    };
    let key = TemplateKey {
        pass_hash,
        pipeline_hash,
        layout_hash,
        feature_hash,
    };
    let (code, found) = guard(|| {
        unsafe { &*cache }
            .get(&key, expected_slice, &bindings)
            .ok_or(ERR_NOT_FOUND)
    });
    if let Some(template_id) = found {
        unsafe { *out_template = template_id };
    }
    code
}

#[no_mangle]
pub extern "C" fn rn_graph_topo(
    node_count: u32,
    edges: *const u32,
    edge_count: u32,
    out_order: *mut u32,
    out_len: *mut u32,
) -> i32 {
    if out_len.is_null() {
        return ERR_INVALID;
    }
    if node_count == 0 || (edge_count > 0 && edges.is_null()) {
        return ERR_INVALID;
    }
    let edge_slice: &[u32] = if edge_count == 0 {
        &[]
    } else {
        unsafe { std::slice::from_raw_parts(edges, edge_count as usize) }
    };
    let (code, order) = guard(|| {
        let mut graph = PassGraph::new();
        for _ in 0..node_count {
            graph.add_node();
        }
        for pair in edge_slice.chunks_exact(2) {
            graph.add_edge(pair[0] as usize, pair[1] as usize)?;
        }
        graph.topo_sort()
    });
    match order {
        None => code,
        Some(order) => {
            unsafe { *out_len = order.len() as u32 };
            if !out_order.is_null() {
                let count = order.len().min(usize::MAX);
                for (slot, node) in unsafe { std::slice::from_raw_parts_mut(out_order, count) }
                    .iter_mut()
                    .zip(order.iter())
                {
                    *slot = *node as u32;
                }
            }
            OK
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    struct XorShift(u64);

    impl XorShift {
        fn next(&mut self) -> u64 {
            self.0 ^= self.0 << 13;
            self.0 ^= self.0 >> 7;
            self.0 ^= self.0 << 17;
            self.0
        }
    }

    #[test]
    fn lifetime_exclusive_and_stale() {
        let mut policy = LifetimePolicy::new(4);
        let id = pack_id(1, 0);
        let token = policy.acquire(id, MODE_NATIVE).unwrap();
        assert_eq!(policy.acquire(id, MODE_FALLBACK), Err(ERR_CONFLICT));
        assert_eq!(policy.acquire(id, MODE_SHARED_READ), Err(ERR_CONFLICT));
        policy.release(token).unwrap();
        assert_eq!(policy.release(token), Err(ERR_STALE));
        policy.retire(id).unwrap();
        assert_eq!(policy.acquire(id, MODE_NATIVE), Err(ERR_STALE));
        let next = pack_id(1, policy.generation(1).unwrap());
        assert!(policy.acquire(next, MODE_NATIVE).is_ok());
    }

    #[test]
    fn lifetime_shared_read_counts() {
        let mut policy = LifetimePolicy::new(2);
        let id = pack_id(0, 0);
        let first = policy.acquire(id, MODE_SHARED_READ).unwrap();
        let second = policy.acquire(id, MODE_SHARED_READ).unwrap();
        assert_eq!(policy.acquire(id, MODE_NATIVE), Err(ERR_CONFLICT));
        policy.release(first).unwrap();
        assert_eq!(policy.acquire(id, MODE_NATIVE), Err(ERR_CONFLICT));
        policy.release(second).unwrap();
        assert!(policy.acquire(id, MODE_NATIVE).is_ok());
    }

    #[test]
    fn lifetime_random_invariants() {
        let mut policy = LifetimePolicy::new(16);
        let mut live: Vec<u64> = Vec::new();
        let mut rng = XorShift(0x1234_5678_9abc_def1);
        for _ in 0..50_000 {
            let index = (rng.next() % 16) as u32;
            let generation = policy.generation(index).unwrap();
            let id = pack_id(index, generation);
            match rng.next() % 3 {
                0 => {
                    if let Ok(token) = policy.acquire(id, MODE_NATIVE) {
                        assert!(!live.contains(&token));
                        live.push(token);
                    }
                }
                1 => {
                    if !live.is_empty() {
                        let at = (rng.next() as usize) % live.len();
                        let token = live.remove(at);
                        assert!(policy.release(token).is_ok());
                        assert_eq!(policy.release(token), Err(ERR_STALE));
                    }
                }
                _ => {
                    let _ = policy.retire(id);
                }
            }
        }
    }

    #[test]
    fn cache_rejects_stale_binding() {
        let mut cache = TemplateCache::new();
        let key = TemplateKey {
            pass_hash: 1,
            pipeline_hash: 2,
            layout_hash: 3,
            feature_hash: 4,
        };
        cache.put(key, 77);
        let expected = [5, 9];
        let fresh = [
            Binding {
                slot_generation: 5,
                offset: 0,
            },
            Binding {
                slot_generation: 9,
                offset: 16,
            },
        ];
        let stale = [
            Binding {
                slot_generation: 5,
                offset: 0,
            },
            Binding {
                slot_generation: 8,
                offset: 16,
            },
        ];
        assert_eq!(cache.get(&key, &expected, &fresh), Some(77));
        assert_eq!(cache.get(&key, &expected, &stale), None);
        assert_eq!(cache.get(&key, &expected[..1], &fresh), None);
    }

    #[test]
    fn graph_orders_and_detects_cycle() {
        let mut graph = PassGraph::new();
        for _ in 0..4 {
            graph.add_node();
        }
        graph.add_edge(0, 2).unwrap();
        graph.add_edge(1, 2).unwrap();
        graph.add_edge(2, 3).unwrap();
        assert_eq!(graph.topo_sort().unwrap(), vec![0, 1, 2, 3]);
        graph.add_edge(3, 0).unwrap();
        assert_eq!(graph.topo_sort(), Err(ERR_CYCLE));
    }

    #[test]
    fn catalog_distinguishes_variant() {
        let mut catalog = ShaderCatalog::new();
        catalog.put(0xdead, 0, 10);
        catalog.put(0xdead, 1, 11);
        assert_eq!(catalog.get(0xdead, 0), Some(10));
        assert_eq!(catalog.get(0xdead, 1), Some(11));
        assert_eq!(catalog.get(0xdead, 2), None);
    }

    #[test]
    fn abi_version_is_stable() {
        assert_eq!(rn_abi_version(), ABI_VERSION);
        let mut policy = rn_lifetime_new(2);
        assert!(!policy.is_null());
        let mut token = 0u64;
        assert_eq!(
            rn_lifetime_acquire(policy, pack_id(0, 0), MODE_NATIVE, &mut token),
            OK
        );
        assert_eq!(rn_lifetime_release(policy, token), OK);
        assert_eq!(rn_lifetime_release(policy, token), ERR_STALE);
        rn_lifetime_free(policy);
        policy = ptr::null_mut();
        assert!(policy.is_null());
    }
}
