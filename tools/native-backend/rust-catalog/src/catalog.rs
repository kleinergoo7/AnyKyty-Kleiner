use crate::json::{canon, parse, py_repr, Value};
use crate::sha256::{digest_hex, sha256_hex};
use std::collections::BTreeMap;

pub const FORMAT_VERSION: i64 = 1;
pub const DOMAIN: &[u8] = b"kyty-native-backend-shader-catalog-v1\x00";
pub const LARGE_SPIRV_WORDS: i64 = 50_000;

pub const SOURCES: [&str; 6] = ["capture", "manifest", "pass", "seed", "runtime", "inventory"];
pub const STAGES: [&str; 8] = ["vs", "hs", "gs", "ps", "cs", "ms", "ts", "unknown"];
pub const STATES: [&str; 8] = [
    "discovered",
    "queued",
    "translated",
    "compiled",
    "binary_saved",
    "verified",
    "failed",
    "stale",
];

pub const ENTRY_FIELDS: [&str; 22] = [
    "scope_title",
    "stage",
    "guest_hash",
    "variant",
    "pipeline",
    "guest_back_hash",
    "user_data_count",
    "push_data_cursor",
    "float_modes",
    "plain_pixel",
    "pre_rasterization_library",
    "device_digest",
    "compiler_stamp",
    "spirv_words",
    "code_words",
    "source",
    "pass_id",
    "referenced_by_pipeline",
    "mesh_as_compute",
    "use_rank",
    "binary_ref",
    "state",
];

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct CatalogEntry {
    pub scope_title: String,
    pub stage: String,
    pub guest_hash: String,
    pub variant: String,
    pub pipeline: String,
    pub guest_back_hash: String,
    pub user_data_count: i64,
    pub push_data_cursor: i64,
    pub float_modes: String,
    pub plain_pixel: bool,
    pub pre_rasterization_library: bool,
    pub device_digest: String,
    pub compiler_stamp: String,
    pub spirv_words: i64,
    pub code_words: i64,
    pub source: String,
    pub pass_id: String,
    pub referenced_by_pipeline: bool,
    pub mesh_as_compute: bool,
    pub use_rank: i64,
    pub binary_ref: String,
    pub state: String,
}

impl Default for CatalogEntry {
    fn default() -> Self {
        CatalogEntry {
            scope_title: String::new(),
            stage: String::new(),
            guest_hash: String::new(),
            variant: String::new(),
            pipeline: String::new(),
            guest_back_hash: String::new(),
            user_data_count: 0,
            push_data_cursor: 0,
            float_modes: String::new(),
            plain_pixel: false,
            pre_rasterization_library: false,
            device_digest: String::new(),
            compiler_stamp: String::new(),
            spirv_words: 0,
            code_words: 0,
            source: "manifest".to_string(),
            pass_id: String::new(),
            referenced_by_pipeline: false,
            mesh_as_compute: false,
            use_rank: 4_294_967_295,
            binary_ref: String::new(),
            state: "discovered".to_string(),
        }
    }
}

fn field_str(obj: &Value, name: &str, default: &str) -> Result<String, String> {
    match obj.get(name) {
        None => Ok(default.to_string()),
        Some(Value::Str(s)) => Ok(s.clone()),
        Some(other) => Err(format!(
            "field '{}' must be a string, got {}",
            name,
            other.type_name()
        )),
    }
}

fn field_int(obj: &Value, name: &str, default: i64) -> Result<i64, String> {
    match obj.get(name) {
        None => Ok(default),
        Some(Value::Int(n)) => Ok(*n),
        Some(other) => Err(format!(
            "field '{}' must be an integer, got {}",
            name,
            other.type_name()
        )),
    }
}

fn field_bool(obj: &Value, name: &str, default: bool) -> Result<bool, String> {
    match obj.get(name) {
        None => Ok(default),
        Some(Value::Bool(b)) => Ok(*b),
        Some(other) => Err(format!(
            "field '{}' must be a bool, got {}",
            name,
            other.type_name()
        )),
    }
}

impl CatalogEntry {
    pub fn from_value(value: &Value) -> Result<CatalogEntry, String> {
        let pairs = value
            .as_object()
            .ok_or_else(|| "entry must be a JSON object".to_string())?;
        for (key, _) in pairs {
            if !ENTRY_FIELDS.contains(&key.as_str()) {
                return Err(format!("unknown entry field '{}'", key));
            }
        }
        let d = CatalogEntry::default();
        Ok(CatalogEntry {
            scope_title: field_str(value, "scope_title", &d.scope_title)?,
            stage: field_str(value, "stage", &d.stage)?,
            guest_hash: field_str(value, "guest_hash", &d.guest_hash)?,
            variant: field_str(value, "variant", &d.variant)?,
            pipeline: field_str(value, "pipeline", &d.pipeline)?,
            guest_back_hash: field_str(value, "guest_back_hash", &d.guest_back_hash)?,
            user_data_count: field_int(value, "user_data_count", d.user_data_count)?,
            push_data_cursor: field_int(value, "push_data_cursor", d.push_data_cursor)?,
            float_modes: field_str(value, "float_modes", &d.float_modes)?,
            plain_pixel: field_bool(value, "plain_pixel", d.plain_pixel)?,
            pre_rasterization_library: field_bool(
                value,
                "pre_rasterization_library",
                d.pre_rasterization_library,
            )?,
            device_digest: field_str(value, "device_digest", &d.device_digest)?,
            compiler_stamp: field_str(value, "compiler_stamp", &d.compiler_stamp)?,
            spirv_words: field_int(value, "spirv_words", d.spirv_words)?,
            code_words: field_int(value, "code_words", d.code_words)?,
            source: field_str(value, "source", &d.source)?,
            pass_id: field_str(value, "pass_id", &d.pass_id)?,
            referenced_by_pipeline: field_bool(
                value,
                "referenced_by_pipeline",
                d.referenced_by_pipeline,
            )?,
            mesh_as_compute: field_bool(value, "mesh_as_compute", d.mesh_as_compute)?,
            use_rank: field_int(value, "use_rank", d.use_rank)?,
            binary_ref: field_str(value, "binary_ref", &d.binary_ref)?,
            state: field_str(value, "state", &d.state)?,
        })
    }

    pub fn to_value(&self) -> Value {
        Value::Object(vec![
            ("scope_title".into(), Value::Str(self.scope_title.clone())),
            ("stage".into(), Value::Str(self.stage.clone())),
            ("guest_hash".into(), Value::Str(self.guest_hash.clone())),
            ("variant".into(), Value::Str(self.variant.clone())),
            ("pipeline".into(), Value::Str(self.pipeline.clone())),
            (
                "guest_back_hash".into(),
                Value::Str(self.guest_back_hash.clone()),
            ),
            (
                "user_data_count".into(),
                Value::Int(self.user_data_count),
            ),
            (
                "push_data_cursor".into(),
                Value::Int(self.push_data_cursor),
            ),
            ("float_modes".into(), Value::Str(self.float_modes.clone())),
            ("plain_pixel".into(), Value::Bool(self.plain_pixel)),
            (
                "pre_rasterization_library".into(),
                Value::Bool(self.pre_rasterization_library),
            ),
            (
                "device_digest".into(),
                Value::Str(self.device_digest.clone()),
            ),
            (
                "compiler_stamp".into(),
                Value::Str(self.compiler_stamp.clone()),
            ),
            ("spirv_words".into(), Value::Int(self.spirv_words)),
            ("code_words".into(), Value::Int(self.code_words)),
            ("source".into(), Value::Str(self.source.clone())),
            ("pass_id".into(), Value::Str(self.pass_id.clone())),
            (
                "referenced_by_pipeline".into(),
                Value::Bool(self.referenced_by_pipeline),
            ),
            (
                "mesh_as_compute".into(),
                Value::Bool(self.mesh_as_compute),
            ),
            ("use_rank".into(), Value::Int(self.use_rank)),
            ("binary_ref".into(), Value::Str(self.binary_ref.clone())),
            ("state".into(), Value::Str(self.state.clone())),
        ])
    }

    pub fn module_key(&self) -> String {
        let obj = Value::Object(vec![
            ("scope".into(), Value::Str(self.scope_title.clone())),
            ("stage".into(), Value::Str(self.stage.clone())),
            ("guest".into(), Value::Str(self.guest_hash.clone())),
            ("back".into(), Value::Str(self.guest_back_hash.clone())),
            ("ud".into(), Value::Int(self.user_data_count)),
            ("cursor".into(), Value::Int(self.push_data_cursor)),
            ("variant".into(), Value::Str(self.variant.clone())),
            ("float".into(), Value::Str(self.float_modes.clone())),
            ("device".into(), Value::Str(self.device_digest.clone())),
            ("stamp".into(), Value::Str(self.compiler_stamp.clone())),
        ]);
        digest_hex(&[canon(&obj).as_bytes()])
    }

    pub fn pipeline_key(&self) -> String {
        let mods = if self.pipeline.is_empty() {
            vec![Value::Str(self.module_key())]
        } else {
            Vec::new()
        };
        let obj = Value::Object(vec![
            ("scope".into(), Value::Str(self.scope_title.clone())),
            ("pipeline".into(), Value::Str(self.pipeline.clone())),
            ("plain".into(), Value::Bool(self.plain_pixel)),
            (
                "prlib".into(),
                Value::Bool(self.pre_rasterization_library),
            ),
            ("float".into(), Value::Str(self.float_modes.clone())),
            ("device".into(), Value::Str(self.device_digest.clone())),
            ("stamp".into(), Value::Str(self.compiler_stamp.clone())),
            ("mods".into(), Value::Array(mods)),
        ]);
        digest_hex(&[canon(&obj).as_bytes()])
    }

    pub fn catalog_key(&self) -> String {
        let obj = Value::Object(vec![
            ("m".into(), Value::Str(self.module_key())),
            ("p".into(), Value::Str(self.pipeline_key())),
            ("stage".into(), Value::Str(self.stage.clone())),
        ]);
        digest_hex(&[canon(&obj).as_bytes()])
    }

    pub fn is_large_compute(&self) -> bool {
        self.stage == "cs" && self.spirv_words > LARGE_SPIRV_WORDS
    }

    pub fn validate(&self) -> Vec<String> {
        let mut errs = Vec::new();
        if self.scope_title.is_empty() {
            errs.push("scope_title empty (seed must be title/APP_VER scoped)".to_string());
        }
        if !STAGES.contains(&self.stage.as_str()) {
            errs.push(format!("unknown stage {}", py_repr(&Value::Str(self.stage.clone()))));
        }
        if self.guest_hash.len() != 16
            || !self
                .guest_hash
                .bytes()
                .all(|b| b.is_ascii_digit() || (b'a'..=b'f').contains(&b))
        {
            errs.push("guest_hash must be 16 lowercase hex chars".to_string());
        }
        if !SOURCES.contains(&self.source.as_str()) {
            errs.push(format!(
                "unknown source {}",
                py_repr(&Value::Str(self.source.clone()))
            ));
        }
        if !STATES.contains(&self.state.as_str()) {
            errs.push(format!(
                "unknown state {}",
                py_repr(&Value::Str(self.state.clone()))
            ));
        }
        if self.spirv_words < 0 || self.code_words < 0 {
            errs.push("negative word count".to_string());
        }
        errs
    }
}

#[derive(Debug, Default)]
pub struct Catalog {
    by_key: BTreeMap<String, CatalogEntry>,
}

impl Catalog {
    pub fn new() -> Catalog {
        Catalog::default()
    }

    pub fn add(&mut self, entry: CatalogEntry) -> Result<String, String> {
        let errs = entry.validate();
        if !errs.is_empty() {
            return Err(errs.join("; "));
        }
        let key = entry.catalog_key();
        if let Some(prev) = self.by_key.get(&key) {
            if *prev != entry {
                return Err(format!(
                    "catalog conflict for key {}: payload differs",
                    &key[..12.min(key.len())]
                ));
            }
        }
        self.by_key.insert(key.clone(), entry);
        Ok(key)
    }

    pub fn len(&self) -> usize {
        self.by_key.len()
    }

    pub fn is_empty(&self) -> bool {
        self.by_key.is_empty()
    }

    pub fn lookup(&self, entry: &CatalogEntry) -> Option<&CatalogEntry> {
        self.by_key.get(&entry.catalog_key())
    }

    pub fn covered(&self, entry: &CatalogEntry) -> bool {
        match self.lookup(entry) {
            Some(hit) => matches!(hit.state.as_str(), "compiled" | "binary_saved" | "verified"),
            None => false,
        }
    }

    pub fn entries(&self) -> Vec<&CatalogEntry> {
        self.by_key.values().collect()
    }

    pub fn keys(&self) -> Vec<&String> {
        self.by_key.keys().collect()
    }

    pub fn dumps(&self) -> String {
        let mut body = String::new();
        for (key, entry) in &self.by_key {
            let mut row = entry.to_value();
            if let Value::Object(pairs) = &mut row {
                pairs.push(("catalog_key".to_string(), Value::Str(key.clone())));
            }
            body.push_str(&canon(&row));
            body.push('\n');
        }
        let head = Value::Object(vec![
            ("format".into(), Value::Int(FORMAT_VERSION)),
            ("count".into(), Value::Int(self.by_key.len() as i64)),
            ("sha256".into(), Value::Str(sha256_hex(body.as_bytes()))),
        ]);
        format!("{}\n{}", canon(&head), body)
    }

    pub fn loads(text: &str) -> Result<Catalog, String> {
        let lines: Vec<&str> = text.lines().collect();
        if lines.is_empty() {
            return Err("empty catalog".to_string());
        }
        let head = parse(lines[0]).map_err(|e| format!("invalid catalog header: {}", e))?;
        match head.get("format") {
            Some(Value::Int(FORMAT_VERSION)) => {}
            Some(other) => {
                return Err(format!(
                    "unsupported catalog format {}",
                    py_repr(other)
                ))
            }
            None => return Err("unsupported catalog format None".to_string()),
        }
        let mut body = String::new();
        for line in &lines[1..] {
            body.push_str(line);
            body.push('\n');
        }
        let expected_sha = head.get("sha256").and_then(|v| v.as_str());
        if expected_sha != Some(sha256_hex(body.as_bytes()).as_str()) {
            return Err("catalog checksum mismatch (corrupt or truncated)".to_string());
        }
        if head.get("count").and_then(|v| v.as_i64()) != Some((lines.len() - 1) as i64) {
            return Err("catalog count mismatch".to_string());
        }
        let mut cat = Catalog::new();
        for (index, line) in lines.iter().enumerate().skip(1) {
            let mut row = parse(line).map_err(|e| format!("line {}: {}", index + 1, e))?;
            let stored_key = match row.get("catalog_key") {
                Some(Value::Str(s)) => s.clone(),
                _ => return Err(format!("line {}: catalog_key missing", index + 1)),
            };
            if let Value::Object(pairs) = &mut row {
                pairs.retain(|(k, _)| k != "catalog_key");
            }
            let entry = CatalogEntry::from_value(&row)
                .map_err(|e| format!("line {}: {}", index + 1, e))?;
            if entry.catalog_key() != stored_key {
                return Err("catalog key mismatch (field tampering)".to_string());
            }
            cat.add(entry).map_err(|e| format!("line {}: {}", index + 1, e))?;
        }
        Ok(cat)
    }
}

pub fn parse_catalog_text(text: &str) -> Result<Catalog, String> {
    let mut first: Option<&str> = None;
    for line in text.lines() {
        if !line.trim().is_empty() {
            first = Some(line);
            break;
        }
    }
    let first = match first {
        Some(line) => line,
        None => return Err("empty catalog".to_string()),
    };
    let looks_checksummed = match parse(first) {
        Ok(value) => {
            value.as_object().is_some()
                && value.get("format").is_some()
                && value.get("sha256").is_some()
                && value.get("count").is_some()
                && value.get("guest_hash").is_none()
        }
        Err(_) => false,
    };
    if looks_checksummed {
        return Catalog::loads(text);
    }
    let mut cat = Catalog::new();
    for (index, line) in text.lines().enumerate() {
        if line.trim().is_empty() {
            continue;
        }
        let value = parse(line).map_err(|e| format!("line {}: {}", index + 1, e))?;
        let entry = CatalogEntry::from_value(&value)
            .map_err(|e| format!("line {}: {}", index + 1, e))?;
        cat.add(entry).map_err(|e| format!("line {}: {}", index + 1, e))?;
    }
    Ok(cat)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn base() -> CatalogEntry {
        let value = parse(
            "{\"scope_title\":\"GAME00000_01.002.001\",\"stage\":\"ps\",\"guest_hash\":\"00400240e33f3b05\",\"variant\":\"sb=-,-,-,-,st:16383\",\"pipeline\":\"cc=1 c0=R8G8B8A8Unorm m0=f\",\"float_modes\":\"c0.0.1\",\"device_digest\":\"dev-a\",\"compiler_stamp\":\"stamp-a\",\"spirv_words\":1200,\"code_words\":900,\"source\":\"manifest\",\"referenced_by_pipeline\":true,\"use_rank\":3}",
        )
        .unwrap();
        CatalogEntry::from_value(&value).unwrap()
    }

    #[test]
    fn key_relationships() {
        let entry = base();
        assert_eq!(entry.catalog_key().len(), 64);
        let mut variant = entry.clone();
        variant.variant = "sb=st:1".to_string();
        assert_ne!(entry.module_key(), variant.module_key());
        assert_ne!(entry.catalog_key(), variant.catalog_key());
        let mut pipe = entry.clone();
        pipe.pipeline = "cc=1 c0=R8G8B8A8Srgb m0=f".to_string();
        assert_eq!(entry.module_key(), pipe.module_key());
        assert_ne!(entry.pipeline_key(), pipe.pipeline_key());
        let mut back = entry.clone();
        back.guest_back_hash = "00a1ceea7ec0b871".to_string();
        assert_ne!(entry.module_key(), back.module_key());
    }

    #[test]
    fn dedupe_and_conflict() {
        let mut cat = Catalog::new();
        cat.add(base()).unwrap();
        cat.add(base()).unwrap();
        assert_eq!(cat.len(), 1);
        let mut other = base();
        other.state = "verified".to_string();
        assert!(cat.add(other).is_err());
    }

    #[test]
    fn defaults_and_unknown_fields() {
        let value = parse("{\"scope_title\":\"T_1\",\"stage\":\"vs\",\"guest_hash\":\"0000000000000001\"}").unwrap();
        let entry = CatalogEntry::from_value(&value).unwrap();
        assert_eq!(entry.source, "manifest");
        assert_eq!(entry.state, "discovered");
        assert_eq!(entry.use_rank, 4_294_967_295);
        let bad = parse("{\"scope_title\":\"T\",\"stage\":\"vs\",\"guest_hash\":\"0000000000000001\",\"bogus\":1}").unwrap();
        assert!(CatalogEntry::from_value(&bad).is_err());
        let floaty = parse("{\"scope_title\":\"T\",\"stage\":\"vs\",\"guest_hash\":\"0000000000000001\",\"spirv_words\":1.5}").unwrap();
        assert!(CatalogEntry::from_value(&floaty).is_err());
    }

    #[test]
    fn validation_messages() {
        let mut entry = base();
        entry.guest_hash = "xyz".to_string();
        assert!(entry.validate().iter().any(|e| e.contains("guest_hash")));
        entry = base();
        entry.scope_title = String::new();
        assert!(entry.validate().iter().any(|e| e.contains("scope_title")));
        entry = base();
        entry.stage = "zz".to_string();
        assert_eq!(entry.validate(), vec!["unknown stage 'zz'".to_string()]);
        entry = base();
        entry.spirv_words = -1;
        assert!(entry.validate().iter().any(|e| e.contains("negative")));
    }

    #[test]
    fn persistence_roundtrip_and_corruption() {
        let mut cat = Catalog::new();
        cat.add(base()).unwrap();
        let mut bare = base();
        bare.stage = "vs".to_string();
        bare.guest_hash = "00a6a9cdd9190000".to_string();
        bare.pipeline = String::new();
        cat.add(bare.clone()).unwrap();
        let text = cat.dumps();
        let again = Catalog::loads(&text).unwrap();
        assert_eq!(again.len(), 2);
        assert!(again.lookup(&bare).is_some());
        let corrupt = text.replace("R8G8B8A8Unorm", "X8G8B8A8Unorm");
        let err = Catalog::loads(&corrupt).unwrap_err();
        assert!(err.contains("checksum") || err.contains("count mismatch"), "{}", err);
        assert_eq!(Catalog::loads("").unwrap_err(), "empty catalog");
    }

    #[test]
    fn raw_jsonl_parsing_skips_blank_lines() {
        let entry = base();
        let line = canon(&entry.to_value());
        let text = format!("\n{}\n\n", line);
        let cat = parse_catalog_text(&text).unwrap();
        assert_eq!(cat.len(), 1);
        assert!(cat.lookup(&entry).is_some());
        assert!(!cat.covered(&entry));
    }

    #[test]
    fn tampered_key_detected_despite_valid_checksum() {
        let mut cat = Catalog::new();
        let entry = base();
        cat.add(entry.clone()).unwrap();
        let mut forged = String::new();
        let fake_key = "0".repeat(64);
        let row = {
            let mut v = entry.to_value();
            if let Value::Object(pairs) = &mut v {
                pairs.push(("catalog_key".into(), Value::Str(fake_key)));
            }
            canon(&v)
        };
        let body = format!("{}\n", row);
        let head = canon(&Value::Object(vec![
            ("format".into(), Value::Int(1)),
            ("count".into(), Value::Int(1)),
            ("sha256".into(), Value::Str(sha256_hex(body.as_bytes()))),
        ]));
        forged.push_str(&head);
        forged.push('\n');
        forged.push_str(&body);
        assert_eq!(
            Catalog::loads(&forged).unwrap_err(),
            "catalog key mismatch (field tampering)"
        );
    }
}
