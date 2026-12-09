use crate::catalog::{Catalog, CatalogEntry, LARGE_SPIRV_WORDS};
use crate::json::{parse, Value};
use std::collections::{BTreeMap, BTreeSet};

pub fn classify_invalidation(old: &CatalogEntry, new: &CatalogEntry) -> Vec<String> {
    let mut why = Vec::new();
    if old.scope_title != new.scope_title {
        why.push("scope: title/APP_VER mismatch".to_string());
    }
    if old.device_digest != new.device_digest {
        why.push("device: vendor/device/driver/feature change".to_string());
    }
    if old.compiler_stamp != new.compiler_stamp {
        why.push("compiler: recompiler/profile/subgroup stamp change".to_string());
    }
    if old.float_modes != new.float_modes {
        why.push("float: float-mode change".to_string());
    }
    if old.module_key() != new.module_key() {
        why.push("module: guest/variant identity change".to_string());
    }
    if !old.pipeline.is_empty()
        && !new.pipeline.is_empty()
        && old.pipeline_key() != new.pipeline_key()
    {
        why.push("pipeline: pipeline-state change".to_string());
    }
    why
}

pub fn schedule_aot(
    entries: &[CatalogEntry],
    max_modules: usize,
    max_code_words: i64,
) -> (Vec<CatalogEntry>, Vec<CatalogEntry>) {
    let valid: Vec<&CatalogEntry> = entries.iter().filter(|e| e.validate().is_empty()).collect();
    let large: Vec<CatalogEntry> = valid
        .iter()
        .filter(|e| e.is_large_compute())
        .map(|e| (*e).clone())
        .collect();
    let mut rest: Vec<&CatalogEntry> = valid
        .iter()
        .filter(|e| !e.is_large_compute())
        .copied()
        .collect();
    rest.sort_by(|a, b| {
        (!a.referenced_by_pipeline)
            .cmp(&(!b.referenced_by_pipeline))
            .then_with(|| (!a.mesh_as_compute).cmp(&(!b.mesh_as_compute)))
            .then_with(|| a.use_rank.cmp(&b.use_rank))
            .then_with(|| a.code_words.cmp(&b.code_words))
            .then_with(|| a.catalog_key().cmp(&b.catalog_key()))
    });
    let mut graphics: Vec<CatalogEntry> = Vec::new();
    let mut words: i64 = 0;
    for entry in &rest {
        if entry.stage == "cs" {
            continue;
        }
        if graphics.len() >= max_modules {
            break;
        }
        if max_code_words != 0 && entry.code_words != 0 && words + entry.code_words > max_code_words {
            continue;
        }
        graphics.push((*entry).clone());
        words += entry.code_words;
    }
    let small_compute: Vec<CatalogEntry> = rest
        .iter()
        .filter(|e| e.stage == "cs")
        .map(|e| (*e).clone())
        .collect();
    graphics.extend(small_compute);
    (graphics, large)
}

#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct GateEvent {
    pub kind: String,
    pub catalog_key: String,
    pub pass_id: String,
    pub late: bool,
    pub foreground: bool,
    pub spirv_words: i64,
}

impl GateEvent {
    pub fn from_value(value: &Value) -> Result<GateEvent, String> {
        if value.as_object().is_none() {
            return Err("gate event must be a JSON object".to_string());
        }
        let get_str = |name: &str| -> Result<String, String> {
            match value.get(name) {
                None => Ok(String::new()),
                Some(Value::Str(s)) => Ok(s.clone()),
                Some(other) => Err(format!(
                    "field '{}' must be a string, got {}",
                    name,
                    other.type_name()
                )),
            }
        };
        let get_bool = |name: &str| -> Result<bool, String> {
            match value.get(name) {
                None => Ok(false),
                Some(Value::Bool(b)) => Ok(*b),
                Some(other) => Err(format!(
                    "field '{}' must be a bool, got {}",
                    name,
                    other.type_name()
                )),
            }
        };
        let spirv_words = match value.get("spirv_words") {
            None => 0,
            Some(Value::Int(n)) => *n,
            Some(other) => {
                return Err(format!(
                    "field 'spirv_words' must be an integer, got {}",
                    other.type_name()
                ))
            }
        };
        Ok(GateEvent {
            kind: get_str("kind")?,
            catalog_key: get_str("catalog_key")?,
            pass_id: get_str("pass_id")?,
            late: get_bool("late")?,
            foreground: get_bool("foreground")?,
            spirv_words,
        })
    }

    pub fn to_value(&self) -> Value {
        Value::Object(vec![
            ("kind".into(), Value::Str(self.kind.clone())),
            ("catalog_key".into(), Value::Str(self.catalog_key.clone())),
            ("pass_id".into(), Value::Str(self.pass_id.clone())),
            ("late".into(), Value::Bool(self.late)),
            ("foreground".into(), Value::Bool(self.foreground)),
            ("spirv_words".into(), Value::Int(self.spirv_words)),
        ])
    }
}

pub fn parse_events(text: &str) -> Result<Vec<GateEvent>, String> {
    let mut events = Vec::new();
    for (index, line) in text.lines().enumerate() {
        if line.trim().is_empty() {
            continue;
        }
        let value = parse(line).map_err(|e| format!("line {}: {}", index + 1, e))?;
        events.push(
            GateEvent::from_value(&value).map_err(|e| format!("line {}: {}", index + 1, e))?,
        );
    }
    Ok(events)
}

#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct GateReport {
    pub late_translations: i64,
    pub late_graphics_compiles: i64,
    pub late_compute_compiles: i64,
    pub foreground_large_compute: i64,
    pub uncovered_passes: Vec<String>,
    pub ok: bool,
}

impl GateReport {
    pub fn to_value(&self) -> Value {
        Value::Object(vec![
            ("late_translations".into(), Value::Int(self.late_translations)),
            (
                "late_graphics_compiles".into(),
                Value::Int(self.late_graphics_compiles),
            ),
            (
                "late_compute_compiles".into(),
                Value::Int(self.late_compute_compiles),
            ),
            (
                "foreground_large_compute".into(),
                Value::Int(self.foreground_large_compute),
            ),
            (
                "uncovered_passes".into(),
                Value::Array(
                    self.uncovered_passes
                        .iter()
                        .map(|p| Value::Str(p.clone()))
                        .collect(),
                ),
            ),
            ("ok".into(), Value::Bool(self.ok)),
        ])
    }
}

pub fn evaluate_gate(
    catalog_keys: &BTreeSet<String>,
    events: &[GateEvent],
    covered_passes: &BTreeSet<String>,
) -> GateReport {
    let _ = catalog_keys;
    let mut rep = GateReport::default();
    let mut uncovered: BTreeSet<String> = BTreeSet::new();
    for ev in events {
        if !ev.late {
            continue;
        }
        if !covered_passes.contains(&ev.pass_id) {
            uncovered.insert(ev.pass_id.clone());
            continue;
        }
        match ev.kind.as_str() {
            "translate" => rep.late_translations += 1,
            "graphics_compile" => rep.late_graphics_compiles += 1,
            "compute_compile" => {
                rep.late_compute_compiles += 1;
                if ev.foreground && ev.spirv_words > LARGE_SPIRV_WORDS {
                    rep.foreground_large_compute += 1;
                }
            }
            _ => {}
        }
    }
    rep.uncovered_passes = uncovered.into_iter().collect();
    rep.ok = rep.late_translations == 0
        && rep.late_graphics_compiles == 0
        && rep.late_compute_compiles == 0
        && rep.foreground_large_compute == 0
        && rep.uncovered_passes.is_empty();
    rep
}

fn status_value(status: &str, extra: Vec<(String, Value)>) -> Value {
    let mut pairs = vec![("status".into(), Value::Str(status.to_string()))];
    pairs.extend(extra);
    Value::Object(pairs)
}

pub fn evaluate_all_gates(
    catalog: &Catalog,
    events: Option<&[GateEvent]>,
    covered_passes: &BTreeSet<String>,
) -> Value {
    let entries: Vec<&CatalogEntry> = catalog.entries();
    let ge1 = match entries.first() {
        None => status_value(
            "not_evaluated",
            vec![("detail".into(), Value::Str("catalog is empty".into()))],
        ),
        Some(first) => {
            let mut variant = (*first).clone();
            variant.variant.push_str("\u{0001}variant-probe");
            let mut pipe_variant = (*first).clone();
            pipe_variant.pipeline.push_str("\u{0001}pipeline-probe");
            let mut back_variant = (*first).clone();
            back_variant.guest_back_hash = "00a1ceea7ec0b871".to_string();
            let checks = variant.module_key() != first.module_key()
                && variant.catalog_key() != first.catalog_key()
                && pipe_variant.module_key() == first.module_key()
                && pipe_variant.pipeline_key() != first.pipeline_key()
                && pipe_variant.catalog_key() != first.catalog_key()
                && back_variant.module_key() != first.module_key();
            status_value(
                if checks { "pass" } else { "fail" },
                vec![
                    ("checks".into(), Value::Int(6)),
                    (
                        "scope_title".into(),
                        Value::Str(first.scope_title.clone()),
                    ),
                    ("guest_hash".into(), Value::Str(first.guest_hash.clone())),
                ],
            )
        }
    };
    let mut by_state: BTreeMap<String, i64> = BTreeMap::new();
    let mut verified_or_saved: i64 = 0;
    let mut large_compute: i64 = 0;
    for entry in &entries {
        *by_state.entry(entry.state.clone()).or_insert(0) += 1;
        if matches!(entry.state.as_str(), "compiled" | "binary_saved" | "verified") {
            verified_or_saved += 1;
        }
        if entry.is_large_compute() {
            large_compute += 1;
        }
    }
    let ge2 = status_value(
        "reported",
        vec![
            ("entries".into(), Value::Int(entries.len() as i64)),
            ("verified_or_saved".into(), Value::Int(verified_or_saved)),
            ("large_compute_fifo".into(), Value::Int(large_compute)),
            (
                "by_state".into(),
                Value::Object(
                    by_state
                        .into_iter()
                        .map(|(k, v)| (k, Value::Int(v)))
                        .collect(),
                ),
            ),
            (
                "detail".into(),
                Value::Str(
                    "full coverage requires a manifest inventory to diff against; counts only"
                        .into(),
                ),
            ),
        ],
    );
    let catalog_keys: BTreeSet<String> = catalog.keys().into_iter().cloned().collect();
    let (ge3, ge4) = match events {
        None => (
            status_value(
                "not_evaluated",
                vec![("detail".into(), Value::Str("no events file supplied".into()))],
            ),
            status_value(
                "not_evaluated",
                vec![("detail".into(), Value::Str("no events file supplied".into()))],
            ),
        ),
        Some(events) => {
            let rep = evaluate_gate(&catalog_keys, events, covered_passes);
            let ge3 = status_value(
                if rep.ok { "pass" } else { "fail" },
                vec![
                    ("late_translations".into(), Value::Int(rep.late_translations)),
                    (
                        "late_graphics_compiles".into(),
                        Value::Int(rep.late_graphics_compiles),
                    ),
                    (
                        "late_compute_compiles".into(),
                        Value::Int(rep.late_compute_compiles),
                    ),
                    (
                        "uncovered_passes".into(),
                        Value::Array(
                            rep.uncovered_passes
                                .iter()
                                .map(|p| Value::Str(p.clone()))
                                .collect(),
                        ),
                    ),
                    ("ok".into(), Value::Bool(rep.ok)),
                ],
            );
            let ge4 = status_value(
                if rep.foreground_large_compute == 0 {
                    "pass"
                } else {
                    "fail"
                },
                vec![(
                    "foreground_large_compute".into(),
                    Value::Int(rep.foreground_large_compute),
                )],
            );
            (ge3, ge4)
        }
    };
    let roundtrip_ok = match Catalog::loads(&catalog.dumps()) {
        Ok(again) => {
            again.len() == catalog.len()
                && again.keys().into_iter().cloned().collect::<BTreeSet<String>>() == catalog_keys
        }
        Err(_) => false,
    };
    let ge5 = status_value(
        if roundtrip_ok { "pass" } else { "fail" },
        vec![
            ("roundtrip".into(), Value::Bool(roundtrip_ok)),
            (
                "detail".into(),
                Value::Str("checksum/count/key verification on load; fail-closed".into()),
            ),
        ],
    );
    let ge6 = status_value(
        "reported",
        vec![
            ("entries".into(), Value::Int(entries.len() as i64)),
            (
                "detail".into(),
                Value::Str("wall time is reported by the CLI driver; no threshold offline".into()),
            ),
        ],
    );
    let ge7 = status_value(
        "not_evaluated",
        vec![(
            "detail".into(),
            Value::Str("requires pixel comparison against a reference run; not computable offline".into()),
        )],
    );
    let ge1_pass = ge1.get("status") == Some(&Value::Str("pass".to_string()))
        || ge1.get("status") == Some(&Value::Str("not_evaluated".to_string()));
    let ge3_pass = ge3.get("status") != Some(&Value::Str("fail".to_string()));
    let ge4_pass = ge4.get("status") != Some(&Value::Str("fail".to_string()));
    let ge5_pass = ge5.get("status") == Some(&Value::Str("pass".to_string()));
    let ok = ge1_pass && ge3_pass && ge4_pass && ge5_pass;
    Value::Object(vec![
        ("format".into(), Value::Int(1)),
        ("entries".into(), Value::Int(entries.len() as i64)),
        ("G-E1".into(), ge1),
        ("G-E2".into(), ge2),
        ("G-E3".into(), ge3),
        ("G-E4".into(), ge4),
        ("G-E5".into(), ge5),
        ("G-E6".into(), ge6),
        ("G-E7".into(), ge7),
        ("ok".into(), Value::Bool(ok)),
    ])
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::json::parse;

    fn entry_from(text: &str) -> CatalogEntry {
        CatalogEntry::from_value(&parse(text).unwrap()).unwrap()
    }

    fn base() -> CatalogEntry {
        entry_from("{\"scope_title\":\"GAME00000_01.002.001\",\"stage\":\"ps\",\"guest_hash\":\"00400240e33f3b05\",\"variant\":\"sb=-,-,-,-,st:16383\",\"pipeline\":\"cc=1 c0=R8G8B8A8Unorm m0=f\",\"float_modes\":\"c0.0.1\",\"device_digest\":\"dev-a\",\"compiler_stamp\":\"stamp-a\",\"spirv_words\":1200,\"code_words\":900,\"source\":\"manifest\",\"referenced_by_pipeline\":true,\"use_rank\":3}")
    }

    #[test]
    fn schedule_order_and_fifo_split() {
        let unref = entry_from("{\"scope_title\":\"S\",\"stage\":\"ps\",\"guest_hash\":\"0000000000000001\",\"referenced_by_pipeline\":false,\"use_rank\":0}");
        let mesh = entry_from("{\"scope_title\":\"S\",\"stage\":\"ms\",\"guest_hash\":\"0000000000000002\",\"referenced_by_pipeline\":false,\"mesh_as_compute\":true,\"use_rank\":99}");
        let big = entry_from("{\"scope_title\":\"S\",\"stage\":\"ps\",\"guest_hash\":\"0000000000000003\",\"referenced_by_pipeline\":true,\"use_rank\":1,\"code_words\":5000}");
        let (gfx, large) = schedule_aot(&[unref, mesh, big], 2048, 0);
        let hashes: Vec<&str> = gfx.iter().map(|e| e.guest_hash.as_str()).collect();
        assert_eq!(hashes, vec!["0000000000000003", "0000000000000002", "0000000000000001"]);
        assert!(large.is_empty());
        let big_cs = entry_from("{\"scope_title\":\"S\",\"stage\":\"cs\",\"guest_hash\":\"0000000000000010\",\"spirv_words\":50001}");
        let small_cs = entry_from("{\"scope_title\":\"S\",\"stage\":\"cs\",\"guest_hash\":\"0000000000000011\",\"spirv_words\":100}");
        let (gfx, large) = schedule_aot(&[base(), big_cs.clone(), small_cs.clone()], 2048, 0);
        assert_eq!(large.len(), 1);
        assert_eq!(large[0].guest_hash, "0000000000000010");
        assert!(gfx.contains(&small_cs));
        assert!(!gfx.contains(&big_cs));
    }

    #[test]
    fn word_budget_skips_oversize() {
        let huge = entry_from("{\"scope_title\":\"S\",\"stage\":\"ps\",\"guest_hash\":\"0000000000000020\",\"use_rank\":0,\"code_words\":10000}");
        let small = entry_from("{\"scope_title\":\"S\",\"stage\":\"ps\",\"guest_hash\":\"0000000000000021\",\"use_rank\":1,\"code_words\":10}");
        let (gfx, _) = schedule_aot(&[huge, small.clone()], 2048, 100);
        assert_eq!(gfx, vec![small]);
    }

    #[test]
    fn gate_shapes() {
        let covered: BTreeSet<String> = ["pass-a".to_string()].into_iter().collect();
        let six: Vec<GateEvent> = (0..6)
            .map(|_| GateEvent {
                kind: "graphics_compile".into(),
                pass_id: "pass-a".into(),
                late: true,
                spirv_words: 5000,
                ..GateEvent::default()
            })
            .collect();
        let rep = evaluate_gate(&BTreeSet::new(), &six, &covered);
        assert_eq!(rep.late_graphics_compiles, 6);
        assert!(!rep.ok);
        let clean = evaluate_gate(
            &BTreeSet::new(),
            &[GateEvent {
                kind: "graphics_compile".into(),
                pass_id: "pass-a".into(),
                late: false,
                ..GateEvent::default()
            }],
            &covered,
        );
        assert!(clean.ok);
        let fg = evaluate_gate(
            &BTreeSet::new(),
            &[GateEvent {
                kind: "compute_compile".into(),
                pass_id: "pass-a".into(),
                late: true,
                foreground: true,
                spirv_words: LARGE_SPIRV_WORDS + 1,
                ..GateEvent::default()
            }],
            &covered,
        );
        assert_eq!(fg.foreground_large_compute, 1);
        assert!(!fg.ok);
        let mystery = evaluate_gate(
            &BTreeSet::new(),
            &[GateEvent {
                kind: "translate".into(),
                pass_id: "mystery".into(),
                late: true,
                ..GateEvent::default()
            }],
            &covered,
        );
        assert_eq!(mystery.uncovered_passes, vec!["mystery".to_string()]);
        assert!(!mystery.ok);
    }

    #[test]
    fn invalidation_reasons() {
        let entry = base();
        assert!(classify_invalidation(&entry, &entry).is_empty());
        let mut device = entry.clone();
        device.device_digest = "dev-b".into();
        assert!(classify_invalidation(&entry, &device)
            .iter()
            .any(|r| r.contains("device")));
        let mut stamp = entry.clone();
        stamp.compiler_stamp = "stamp-b".into();
        assert!(classify_invalidation(&entry, &stamp)
            .iter()
            .any(|r| r.contains("compiler")));
        let mut scope = entry.clone();
        scope.scope_title = "GAME00000_01.003.000".into();
        assert!(classify_invalidation(&entry, &scope)
            .iter()
            .any(|r| r.contains("scope")));
    }

    #[test]
    fn all_gates_report_shape() {
        let mut cat = Catalog::new();
        cat.add(base()).unwrap();
        let report = evaluate_all_gates(&cat, None, &BTreeSet::new());
        assert_eq!(report.get("G-E1").and_then(|g| g.get("status")), Some(&Value::Str("pass".into())));
        assert_eq!(report.get("G-E5").and_then(|g| g.get("status")), Some(&Value::Str("pass".into())));
        assert_eq!(report.get("G-E7").and_then(|g| g.get("status")), Some(&Value::Str("not_evaluated".into())));
        assert_eq!(report.get("ok"), Some(&Value::Bool(true)));
    }
}
