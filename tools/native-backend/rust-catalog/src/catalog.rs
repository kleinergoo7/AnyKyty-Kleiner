use crate::json::{canon, parse, py_repr, Value};
use crate::sha256::{digest_hex, sha256_hex};
use crate::xxh3::{xxh3_digest_hex, xxh3_hex};
use std::collections::BTreeMap;

/// Digest mode for catalog keys. `Xxh3` (default) mirrors the C++
/// `ManifestModuleIdentity`/`ManifestPipelineIdentity` XXH3-64
/// serialization (see `module_identity_bytes`); `Sha256` is the legacy
/// Python-prototype mode kept for compatibility.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum DigestMode {
    #[default]
    Xxh3,
    Sha256,
}

impl DigestMode {
    pub fn parse(text: &str) -> Result<DigestMode, String> {
        match text {
            "xxh3" => Ok(DigestMode::Xxh3),
            "sha256" => Ok(DigestMode::Sha256),
            other => Err(format!("unknown digest mode '{}' (expected xxh3|sha256)", other)),
        }
    }
    pub fn as_str(&self) -> &'static str {
        match self {
            DigestMode::Xxh3 => "xxh3",
            DigestMode::Sha256 => "sha256",
        }
    }
    /// Key length in hex chars (16 for xxh3, 64 for sha256); used to infer
    /// the mode of a stored checksummed catalog.
    pub fn hex_len(&self) -> usize {
        match self {
            DigestMode::Xxh3 => 16,
            DigestMode::Sha256 => 64,
        }
    }
    pub fn from_key_len(len: usize) -> Option<DigestMode> {
        match len {
            16 => Some(DigestMode::Xxh3),
            64 => Some(DigestMode::Sha256),
            _ => None,
        }
    }
}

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

    /// ShaderType ordinal (graphics/shader/shader.h:29-38). The catalog
    /// `gs` stage is the GCN local shader (`ShaderType::Local` = 5).
    pub fn stage_code(&self) -> u8 {
        match self.stage.as_str() {
            "vs" => 1,
            "ps" => 2,
            "cs" => 3,
            "ms" => 4,
            "gs" => 5,
            "hs" => 6,
            "ts" => 7,
            _ => 0,
        }
    }

    fn stage_slot(&self) -> Option<usize> {
        match self.stage.as_str() {
            "vs" => Some(0),
            "hs" => Some(1),
            "gs" => Some(2),
            "ps" => Some(3),
            _ => None,
        }
    }

    fn parse_hex64(text: &str) -> u64 {
        if text.is_empty() {
            0
        } else {
            u64::from_str_radix(text, 16).unwrap_or(0)
        }
    }

    /// Byte layout mirroring C++ `ManifestModuleIdentity`
    /// (pipelineManifestFormat.cpp:1191, `IR::Writer`/`Io`
    /// recompiler/ir/Serialize.h): u8 stage, u64 code_hash, u64 back_hash,
    /// u32 user_data_count, u32 push_data_cursor, ResourceSpecialization
    /// (Io vector = u32 count + elements; catalog carries none, so three
    /// zero counts), optional u8 modes (omitted: catalog has no
    /// runtime_* flags), raw static_state bytes (catalog `variant` blob),
    /// optional linked function-code digest (omitted: no catalog field).
    /// All integers little-endian (host `Writer::Raw` of the value).
    pub fn module_identity_bytes(&self) -> Vec<u8> {
        let mut b = Vec::new();
        b.push(self.stage_code());
        b.extend_from_slice(&Self::parse_hex64(&self.guest_hash).to_le_bytes());
        b.extend_from_slice(&Self::parse_hex64(&self.guest_back_hash).to_le_bytes());
        b.extend_from_slice(&(self.user_data_count as u32).to_le_bytes());
        b.extend_from_slice(&(self.push_data_cursor as u32).to_le_bytes());
        b.extend_from_slice(&0u32.to_le_bytes());
        b.extend_from_slice(&0u32.to_le_bytes());
        b.extend_from_slice(&0u32.to_le_bytes());
        b.extend_from_slice(self.variant.as_bytes());
        b
    }

    /// Byte layout mirroring C++ `ManifestPipelineIdentity` (:1230):
    /// array<u32,4> stages, bool plain_pixel (u8), raw
    /// `GraphicsPipelineKey` bytes with stage_ids zeroed (catalog
    /// `pipeline` blob stands in for the struct), optional raw `prlib`
    /// (5 bytes) iff pre_rasterization_library. Catalog adaptation:
    /// stages are manifest module indices in C++; here the entry's own
    /// graphics slot (vs/hs/gs/ps = 0/1/2/3) is 0 and the rest are
    /// `NoStage` (u32::MAX).
    pub fn pipeline_identity_bytes(&self) -> Vec<u8> {
        let mut stages = [u32::MAX; 4];
        if let Some(slot) = self.stage_slot() {
            stages[slot] = 0;
        }
        let mut b = Vec::new();
        for s in stages {
            b.extend_from_slice(&s.to_le_bytes());
        }
        b.push(self.plain_pixel as u8);
        b.extend_from_slice(self.pipeline.as_bytes());
        if self.pre_rasterization_library {
            b.extend_from_slice(b"prlib");
        }
        b
    }

    pub fn module_key(&self) -> String {
        self.module_key_with(DigestMode::Xxh3)
    }

    pub fn module_key_with(&self, mode: DigestMode) -> String {
        match mode {
            DigestMode::Xxh3 => xxh3_hex(&self.module_identity_bytes()),
            DigestMode::Sha256 => {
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
        }
    }

    pub fn pipeline_key(&self) -> String {
        self.pipeline_key_with(DigestMode::Xxh3)
    }

    pub fn pipeline_key_with(&self, mode: DigestMode) -> String {
        match mode {
            DigestMode::Xxh3 => xxh3_hex(&self.pipeline_identity_bytes()),
            DigestMode::Sha256 => {
                let mods = if self.pipeline.is_empty() {
                    // legacy quirk: sha256 pipeline_key embeds the sha256 module key
                    let obj_m = Value::Object(vec![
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
                    vec![Value::Str(digest_hex(&[canon(&obj_m).as_bytes()]))]
                } else {
                    Vec::new()
                };
                let obj = Value::Object(vec![
                    ("scope".into(), Value::Str(self.scope_title.clone())),
                    ("pipeline".into(), Value::Str(self.pipeline.clone())),
                    ("plain".into(), Value::Bool(self.plain_pixel)),
                    ("prlib".into(), Value::Bool(self.pre_rasterization_library)),
                    ("float".into(), Value::Str(self.float_modes.clone())),
                    ("device".into(), Value::Str(self.device_digest.clone())),
                    ("stamp".into(), Value::Str(self.compiler_stamp.clone())),
                    ("mods".into(), Value::Array(mods)),
                ]);
                digest_hex(&[canon(&obj).as_bytes()])
            }
        }
    }

    pub fn catalog_key(&self) -> String {
        self.catalog_key_with(DigestMode::Xxh3)
    }

    pub fn catalog_key_with(&self, mode: DigestMode) -> String {
        match mode {
            // Catalog-level key (no C++ counterpart): folds the usability
            // stamps the C++ identities exclude (scope, float modes,
            // device digest, compiler stamp) over the identity keys.
            DigestMode::Xxh3 => xxh3_digest_hex(&[
                self.scope_title.as_bytes(),
                self.float_modes.as_bytes(),
                self.device_digest.as_bytes(),
                self.compiler_stamp.as_bytes(),
                self.module_key_with(DigestMode::Xxh3).as_bytes(),
                self.pipeline_key_with(DigestMode::Xxh3).as_bytes(),
                self.stage.as_bytes(),
            ]),
            DigestMode::Sha256 => {
                let obj = Value::Object(vec![
                    ("m".into(), Value::Str(self.module_key_with(DigestMode::Sha256))),
                    ("p".into(), Value::Str(self.pipeline_key_with(DigestMode::Sha256))),
                    ("stage".into(), Value::Str(self.stage.clone())),
                ]);
                digest_hex(&[canon(&obj).as_bytes()])
            }
        }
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

#[derive(Debug)]
pub struct Catalog {
    by_key: BTreeMap<String, CatalogEntry>,
    digest_mode: DigestMode,
}

impl Default for Catalog {
    fn default() -> Catalog {
        Catalog {
            by_key: BTreeMap::new(),
            digest_mode: DigestMode::Xxh3,
        }
    }
}

impl Catalog {
    pub fn new() -> Catalog {
        Catalog::default()
    }

    pub fn with_digest_mode(mode: DigestMode) -> Catalog {
        Catalog {
            by_key: BTreeMap::new(),
            digest_mode: mode,
        }
    }

    pub fn digest_mode(&self) -> DigestMode {
        self.digest_mode
    }

    /// Re-key the catalog under another digest mode (conflict-checked).
    pub fn set_digest_mode(&mut self, mode: DigestMode) -> Result<(), String> {
        if mode == self.digest_mode {
            return Ok(());
        }
        let entries: Vec<CatalogEntry> = self.by_key.values().cloned().collect();
        let mut rebuilt = Catalog::with_digest_mode(mode);
        for entry in entries {
            rebuilt.add(entry)?;
        }
        *self = rebuilt;
        Ok(())
    }

    pub fn add(&mut self, entry: CatalogEntry) -> Result<String, String> {
        let errs = entry.validate();
        if !errs.is_empty() {
            return Err(errs.join("; "));
        }
        let key = entry.catalog_key_with(self.digest_mode);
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
        self.by_key.get(&entry.catalog_key_with(self.digest_mode))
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
        // Digest mode inferred from stored key length (header unchanged).
        let mode = if lines.len() > 1 {
            let first = parse(lines[1]).map_err(|e| format!("line 2: {}", e))?;
            let key_len = match first.get("catalog_key") {
                Some(Value::Str(s)) => s.len(),
                _ => 0,
            };
            match DigestMode::from_key_len(key_len) {
                Some(m) => m,
                None => return Err("catalog key mismatch (field tampering)".to_string()),
            }
        } else {
            DigestMode::Xxh3
        };
        let mut cat = Catalog::with_digest_mode(mode);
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
            if entry.catalog_key_with(mode) != stored_key {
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
        assert_eq!(entry.catalog_key().len(), 16);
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
    fn xxh3_usability_stamps_change_catalog_key_only() {
        // Scope/device/stamp/float have no C++ identity counterpart: in
        // xxh3 mode they must not change module/pipeline keys.
        let entry = base();
        for mutate in [
            (|e: &mut CatalogEntry| e.scope_title = "OTHER_01.002.001".into()) as fn(&mut CatalogEntry),
            (|e: &mut CatalogEntry| e.device_digest = "dev-b".into()) as fn(&mut CatalogEntry),
            (|e: &mut CatalogEntry| e.compiler_stamp = "stamp-b".into()) as fn(&mut CatalogEntry),
            (|e: &mut CatalogEntry| e.float_modes = "c0.0.0".into()) as fn(&mut CatalogEntry),
        ] {
            let mut other = entry.clone();
            mutate(&mut other);
            assert_eq!(entry.module_key(), other.module_key());
            assert_eq!(entry.pipeline_key(), other.pipeline_key());
            assert_ne!(entry.catalog_key(), other.catalog_key());
        }
    }

    #[test]
    fn sha256_compat_vectors() {
        // Legacy values from the pre-XXH3 vectors.json entry 0.
        let value = parse("{\"scope_title\":\"GAME00000_01.002.001\",\"stage\":\"ps\",\"guest_hash\":\"00400240e33f3b05\",\"variant\":\"sb=-,-,-,-,st:16383\",\"pipeline\":\"cc=1 c0=R8G8B8A8Unorm m0=f\",\"float_modes\":\"c0.0.1\",\"device_digest\":\"dev-a\",\"compiler_stamp\":\"stamp-a\",\"spirv_words\":1200,\"code_words\":900,\"source\":\"manifest\",\"referenced_by_pipeline\":true,\"use_rank\":3}").unwrap();
        let entry = CatalogEntry::from_value(&value).unwrap();
        assert_eq!(
            entry.module_key_with(DigestMode::Sha256),
            "6920654795ca1b34fb1c6f7ca4dd28570fa4012260c4cbea00d527d055a03be6"
        );
        assert_eq!(
            entry.pipeline_key_with(DigestMode::Sha256),
            "adcf1b86cfd9e2cfdf4e6bef04273a422fca1323fdad7a504f082bd9c63e9c6f"
        );
        assert_eq!(
            entry.catalog_key_with(DigestMode::Sha256),
            "bb9291af3ac123c456d022f409bb05fd7aa7f861ccd82fb4d70839d83fd45bdb"
        );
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
