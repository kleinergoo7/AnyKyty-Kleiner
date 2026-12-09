use rage_catalog::catalog::{parse_catalog_text, Catalog, CatalogEntry};
use rage_catalog::gates::{classify_invalidation, evaluate_gate, schedule_aot, GateEvent};
use rage_catalog::json::{canon, parse, Value};
use std::collections::BTreeSet;
use std::process::Command;

fn vectors() -> Value {
    parse(include_str!("vectors.json")).expect("vectors.json must parse")
}

fn entries_of(value: &Value) -> Vec<CatalogEntry> {
    value
        .as_array()
        .expect("array")
        .iter()
        .map(|item| CatalogEntry::from_value(item).expect("entry"))
        .collect()
}

fn strings(value: &Value) -> Vec<String> {
    value
        .as_array()
        .expect("array")
        .iter()
        .map(|item| item.as_str().expect("string").to_string())
        .collect()
}

#[test]
fn digest_parity_for_all_entry_vectors() {
    let v = vectors();
    let entries = v.get("entries").expect("entries").as_array().unwrap();
    assert!(!entries.is_empty());
    for (index, item) in entries.iter().enumerate() {
        let entry = CatalogEntry::from_value(item.get("entry").unwrap()).unwrap();
        assert!(entry.validate().is_empty(), "entry {} invalid", index);
        assert_eq!(
            entry.module_key(),
            item.get("module_key").unwrap().as_str().unwrap(),
            "module_key entry {}",
            index
        );
        assert_eq!(
            entry.pipeline_key(),
            item.get("pipeline_key").unwrap().as_str().unwrap(),
            "pipeline_key entry {}",
            index
        );
        assert_eq!(
            entry.catalog_key(),
            item.get("catalog_key").unwrap().as_str().unwrap(),
            "catalog_key entry {}",
            index
        );
    }
}

#[test]
fn catalog_text_parity_byte_for_byte() {
    let v = vectors();
    let mut cat = Catalog::new();
    for raw in v.get("catalog_subset").unwrap().as_array().unwrap() {
        cat.add(CatalogEntry::from_value(raw).unwrap()).unwrap();
    }
    let expected = v.get("catalog_text").unwrap().as_str().unwrap();
    assert_eq!(cat.dumps(), expected);
    let loaded = Catalog::loads(expected).unwrap();
    assert_eq!(loaded.dumps(), expected);
    assert_eq!(
        rage_catalog::sha256::sha256_hex(expected.as_bytes()),
        v.get("catalog_text_sha256").unwrap().as_str().unwrap()
    );
}

#[test]
fn schedule_parity() {
    let v = vectors();
    let schedule = v.get("schedule").unwrap();
    let input = entries_of(schedule.get("input").unwrap());
    let (gfx, large) = schedule_aot(&input, 2048, 0);
    let gfx_hashes: Vec<String> = gfx.iter().map(|e| e.guest_hash.clone()).collect();
    let large_hashes: Vec<String> = large.iter().map(|e| e.guest_hash.clone()).collect();
    assert_eq!(gfx_hashes, strings(schedule.get("graphics_guest_hashes").unwrap()));
    assert_eq!(large_hashes, strings(schedule.get("large_guest_hashes").unwrap()));
    let budget_input = entries_of(schedule.get("budget_input").unwrap());
    let max_words = schedule.get("budget_max_code_words").unwrap().as_i64().unwrap();
    let (budget_gfx, _) = schedule_aot(&budget_input, 2048, max_words);
    let budget_hashes: Vec<String> = budget_gfx.iter().map(|e| e.guest_hash.clone()).collect();
    assert_eq!(
        budget_hashes,
        strings(schedule.get("budget_graphics_guest_hashes").unwrap())
    );
}

#[test]
fn gate_parity() {
    let v = vectors();
    for (index, case) in v.get("gates").unwrap().as_array().unwrap().iter().enumerate() {
        let events: Vec<GateEvent> = case
            .get("events")
            .unwrap()
            .as_array()
            .unwrap()
            .iter()
            .map(|item| GateEvent::from_value(item).unwrap())
            .collect();
        let covered: BTreeSet<String> = strings(case.get("covered").unwrap()).into_iter().collect();
        let report = evaluate_gate(&BTreeSet::new(), &events, &covered);
        assert_eq!(
            canon(&report.to_value()),
            canon(case.get("expected").unwrap()),
            "gate case {}",
            index
        );
    }
}

#[test]
fn invalidation_parity() {
    let v = vectors();
    let first = entries_of(v.get("catalog_subset").unwrap());
    let old = &first[0];
    for (index, case) in v.get("invalidation").unwrap().as_array().unwrap().iter().enumerate() {
        let new = CatalogEntry::from_value(case.get("new").unwrap()).unwrap();
        assert_eq!(
            classify_invalidation(old, &new),
            strings(case.get("expected").unwrap()),
            "invalidation case {}",
            index
        );
    }
}

#[test]
fn binary_normalize_check_keys_and_gate_exit_codes() {
    let v = vectors();
    let subset = v.get("catalog_subset").unwrap().as_array().unwrap();
    let mut raw = String::new();
    for item in subset {
        raw.push_str(&canon(item));
        raw.push('\n');
    }
    let dir = std::env::temp_dir().join(format!("rage-catalog-test-{}", std::process::id()));
    std::fs::create_dir_all(&dir).unwrap();
    let input = dir.join("raw.jsonl");
    let output = dir.join("normalized.jsonl");
    std::fs::write(&input, &raw).unwrap();
    let bin = env!("CARGO_BIN_EXE_rage-catalog");

    let status = Command::new(bin)
        .args(["normalize", input.to_str().unwrap(), output.to_str().unwrap()])
        .status()
        .unwrap();
    assert!(status.success());
    let normalized = std::fs::read_to_string(&output).unwrap();
    assert_eq!(normalized, v.get("catalog_text").unwrap().as_str().unwrap());

    let check = Command::new(bin)
        .args(["check", output.to_str().unwrap()])
        .output()
        .unwrap();
    assert!(check.status.success(), "{}", String::from_utf8_lossy(&check.stderr));
    assert!(String::from_utf8_lossy(&check.stdout).contains("ok: 2 entries"));

    let keys = Command::new(bin)
        .args(["keys", output.to_str().unwrap()])
        .output()
        .unwrap();
    assert!(keys.status.success());
    let keys_text = String::from_utf8_lossy(&keys.stdout);
    for line in keys_text.lines() {
        let parsed = parse(line).unwrap();
        assert_eq!(parsed.get("catalog_key").unwrap().as_str().unwrap().len(), 16);
    }
    assert_eq!(keys_text.lines().count(), 2);

    let corrupted = normalized.replace("R8G8B8A8Unorm", "X8G8B8A8Unorm");
    let corrupt_path = dir.join("corrupt.jsonl");
    std::fs::write(&corrupt_path, &corrupted).unwrap();
    let bad = Command::new(bin)
        .args(["check", corrupt_path.to_str().unwrap()])
        .output()
        .unwrap();
    assert_eq!(bad.status.code(), Some(2));
    assert!(String::from_utf8_lossy(&bad.stderr).contains("checksum mismatch"));

    let events_path = dir.join("events.jsonl");
    let mut events_text = String::new();
    for _ in 0..6 {
        events_text.push_str("{\"kind\":\"graphics_compile\",\"late\":true,\"pass_id\":\"pass-a\",\"foreground\":false,\"spirv_words\":5000}\n");
    }
    std::fs::write(&events_path, &events_text).unwrap();
    let gate = Command::new(bin)
        .args([
            "gate",
            output.to_str().unwrap(),
            "--events",
            events_path.to_str().unwrap(),
            "--covered",
            "pass-a",
        ])
        .output()
        .unwrap();
    assert_eq!(gate.status.code(), Some(1));
    let gate_text = String::from_utf8_lossy(&gate.stdout);
    assert!(gate_text.contains("\"late_graphics_compiles\":6"), "{}", gate_text);
    assert!(gate_text.contains("\"G-E3\""), "{}", gate_text);
    assert!(gate_text.contains("\"elapsed_ms\""), "{}", gate_text);

    let clean_events = dir.join("clean-events.jsonl");
    std::fs::write(&clean_events, "{\"kind\":\"graphics_compile\",\"late\":false,\"pass_id\":\"pass-a\"}\n").unwrap();
    let clean_gate = Command::new(bin)
        .args([
            "gate",
            output.to_str().unwrap(),
            "--events",
            clean_events.to_str().unwrap(),
            "--covered",
            "pass-a",
        ])
        .output()
        .unwrap();
    assert_eq!(clean_gate.status.code(), Some(0), "{}", String::from_utf8_lossy(&clean_gate.stdout));

    let vectors_path = std::path::Path::new(env!("CARGO_MANIFEST_DIR"))
        .join("tests")
        .join("vectors.json");
    let parity = Command::new(bin)
        .args(["parity", vectors_path.to_str().unwrap()])
        .output()
        .unwrap();
    assert!(parity.status.success(), "{}", String::from_utf8_lossy(&parity.stderr));

    let parsed_back = parse_catalog_text(&normalized).unwrap();
    assert_eq!(parsed_back.len(), 2);
    let _ = std::fs::remove_dir_all(&dir);
}
