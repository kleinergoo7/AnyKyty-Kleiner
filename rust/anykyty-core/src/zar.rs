use anyhow::{bail, Context, Result};
use std::collections::{HashMap, HashSet, VecDeque};
use std::fs::{self, File};
use std::io::{Read, Seek, SeekFrom, Write};
use std::path::Path;

const MAGIC: u32 = 0x169f_52d6;
const VERSION: u32 = 0x61bf_3a01;
const FOOTER_SIZE: u64 = 144;
const BLOCK_SIZE: usize = 64 * 1024;
const OFFSET_RECORD_SIZE: u64 = 40;
const ENTRIES_PER_RECORD: usize = 16;
const MAX_TREE_NODES: usize = 5_000_000;
const MAX_NAMES_BYTES: u64 = 64 * 1024 * 1024;
const MAX_TREE_BYTES: u64 = 512 * 1024 * 1024;

#[derive(Clone, Copy, Default)]
struct OffsetInfo {
    offset: u64,
    size: u64,
}

#[derive(Clone)]
struct OffsetRecord {
    base: u64,
    sizes: [u16; ENTRIES_PER_RECORD],
}

#[derive(Clone)]
struct Node {
    name_offset: u32,
    is_file: bool,
    file_size: u64,
    file_offset: u64,
    start: u32,
    count: u32,
}

#[derive(Clone, Debug)]
pub struct Entry {
    pub path: String,
    pub is_dir: bool,
    pub size: u64,
    #[allow(dead_code)]
    pub offset: u64,
}

pub struct ZArchive {
    file: File,
    names: Vec<u8>,
    nodes: Vec<Node>,
    records: Vec<OffsetRecord>,
    compressed_offset: u64,
    compressed_size: u64,
    cache: HashMap<u64, Vec<u8>>,
    cache_order: VecDeque<u64>,
}

impl ZArchive {
    pub fn open(path: &Path) -> Result<Self> {
        let mut file = File::open(path)
            .with_context(|| format!("cannot open ZArchive {}", path.display()))?;
        let size = file.metadata()?.len();
        if size <= FOOTER_SIZE {
            bail!("{} is too small to be a ZArchive", path.display());
        }
        let footer = read_at(&mut file, size - FOOTER_SIZE, FOOTER_SIZE as usize)?;
        let values = read_u64s_be(&footer, 12);
        let total = u64::from_be_bytes(footer[128..136].try_into().unwrap());
        let version = u32::from_be_bytes(footer[136..140].try_into().unwrap());
        let magic = u32::from_be_bytes(footer[140..144].try_into().unwrap());
        if magic != MAGIC {
            bail!(
                "footer magic is 0x{magic:08x}, expected 0x{MAGIC:08x}; this is not a ZArchive v1"
            );
        }
        if version != VERSION {
            bail!("ZArchive version is 0x{version:08x}, expected 0x{VERSION:08x}");
        }
        if total != size {
            bail!("footer totalSize is {total}, file size is {size}");
        }
        let mut sections = [OffsetInfo::default(); 6];
        for (index, section) in sections.iter_mut().enumerate() {
            section.offset = values[index * 2];
            section.size = values[index * 2 + 1];
            if section.offset.saturating_add(section.size) > size {
                bail!("ZArchive section {index} points past the end of the file");
            }
        }
        let names_size = sections[2].size as usize;
        let tree_size = sections[3].size as usize;
        if tree_size == 0 || tree_size % 16 != 0 {
            bail!("ZArchive file-tree section size {tree_size} is invalid");
        }
        if names_size > 0x7fff_ffff || sections[2].size > MAX_NAMES_BYTES {
            bail!("ZArchive name table is too large");
        }
        if sections[3].size > MAX_TREE_BYTES {
            bail!("ZArchive file tree is too large");
        }
        let names = read_at(&mut file, sections[2].offset, names_size)?;
        let tree = read_at(&mut file, sections[3].offset, tree_size)?;
        let mut nodes = Vec::with_capacity(tree_size / 16);
        for index in 0..tree_size / 16 {
            let base = index * 16;
            let raw = u32::from_be_bytes(tree[base..base + 4].try_into().unwrap());
            let low = u32::from_be_bytes(tree[base + 4..base + 8].try_into().unwrap());
            let middle = u32::from_be_bytes(tree[base + 8..base + 12].try_into().unwrap());
            let high = u32::from_be_bytes(tree[base + 12..base + 16].try_into().unwrap());
            let is_file = raw & 0x8000_0000 != 0;
            let name_offset = raw & 0x7fff_ffff;
            if is_file {
                let file_offset = u64::from(low) | (u64::from(high & 0xffff) << 32);
                let file_size = u64::from(middle) | (u64::from(high & 0xffff_0000) << 16);
                nodes.push(Node {
                    name_offset,
                    is_file: true,
                    file_size,
                    file_offset,
                    start: 0,
                    count: 0,
                });
            } else {
                nodes.push(Node {
                    name_offset,
                    is_file: false,
                    file_size: 0,
                    file_offset: 0,
                    start: low,
                    count: middle,
                });
            }
        }
        if nodes.is_empty() || nodes[0].is_file {
            bail!("ZArchive file tree has no root directory");
        }
        let records_size = sections[1].size;
        if records_size == 0 || records_size % OFFSET_RECORD_SIZE != 0 {
            bail!("ZArchive compression offset table size {records_size} is invalid");
        }
        let raw_records = read_at(&mut file, sections[1].offset, records_size as usize)?;
        let mut records = Vec::with_capacity(raw_records.len() / OFFSET_RECORD_SIZE as usize);
        for record in raw_records.chunks_exact(OFFSET_RECORD_SIZE as usize) {
            let base = u64::from_be_bytes(record[0..8].try_into().unwrap());
            let mut sizes = [0u16; ENTRIES_PER_RECORD];
            for (index, size) in sizes.iter_mut().enumerate() {
                *size = u16::from_be_bytes(
                    record[8 + index * 2..10 + index * 2].try_into().unwrap(),
                );
            }
            records.push(OffsetRecord { base, sizes });
        }
        Ok(Self {
            file,
            names,
            nodes,
            records,
            compressed_offset: sections[0].offset,
            compressed_size: sections[0].size,
            cache: HashMap::new(),
            cache_order: VecDeque::new(),
        })
    }

    fn name(&self, offset: u32) -> Option<String> {
        if offset == 0x7fff_ffff || offset as usize >= self.names.len() {
            return if offset == 0x7fff_ffff {
                Some(String::new())
            } else {
                None
            };
        }
        let first = self.names[offset as usize];
        let mut length = usize::from(first & 0x7f);
        let mut start = offset as usize + 1;
        if first & 0x80 != 0 {
            if start >= self.names.len() {
                return None;
            }
            length |= usize::from(self.names[start]) << 7;
            start += 1;
        }
        if start + length > self.names.len() {
            return None;
        }
        Some(String::from_utf8_lossy(&self.names[start..start + length]).into_owned())
    }

    pub fn entries(&self) -> Vec<Entry> {
        let mut entries = Vec::new();
        let mut stack = vec![(0usize, String::new())];
        let mut visited = HashSet::new();
        let mut nodes = 0usize;
        while let Some((index, parent)) = stack.pop() {
            if !visited.insert(index) {
                continue;
            }
            if nodes >= MAX_TREE_NODES {
                break;
            }
            nodes += 1;
            let Some(node) = self.nodes.get(index) else {
                continue;
            };
            let Some(name) = self.name(node.name_offset) else {
                continue;
            };
            if index != 0 {
                if name.is_empty() || matches!(name.as_str(), "." | "..") || name.contains('/') || name.contains('\\') {
                    continue;
                }
                let path = if parent.is_empty() {
                    name
                } else {
                    format!("{parent}/{name}")
                };
                entries.push(Entry {
                    path: path.clone(),
                    is_dir: !node.is_file,
                    size: node.file_size,
                    offset: node.file_offset,
                });
                if !node.is_file {
                    let start = node.start as usize;
                    let end = start.saturating_add(node.count as usize);
                    if end > self.nodes.len() || start > end {
                        continue;
                    }
                    for child in (start..end).rev() {
                        stack.push((child, path.clone()));
                    }
                }
            } else {
                let start = node.start as usize;
                let end = start.saturating_add(node.count as usize);
                if end > self.nodes.len() || start > end {
                    continue;
                }
                for child in (start..end).rev() {
                    stack.push((child, String::new()));
                }
            }
        }
        entries
    }

    fn node(&self, path: &str) -> Option<&Node> {
        let mut current: usize = 0;
        for component in path.split(['/', '\\']).filter(|part| !part.is_empty()) {
            let node = self.nodes.get(current)?;
            if node.is_file {
                return None;
            }
            let start = node.start as usize;
            let end = start.saturating_add(node.count as usize);
            let mut found = None;
            for index in start..end.min(self.nodes.len()) {
                let candidate = &self.nodes[index];
                if let Some(name) = self.name(candidate.name_offset) {
                    if name.eq_ignore_ascii_case(component) {
                        found = Some(index);
                        break;
                    }
                }
            }
            current = found?;
        }
        self.nodes.get(current)
    }

    pub fn has(&self, path: &str) -> bool {
        self.node(path).is_some()
    }

    fn copy_file(&mut self, node: &Node, output: &mut impl Write) -> Result<()> {
        let mut position = 0u64;
        while position < node.file_size {
            let raw = node.file_offset + position;
            let block_index = raw / BLOCK_SIZE as u64;
            let block_offset = (raw % BLOCK_SIZE as u64) as usize;
            let step = ((node.file_size - position) as usize).min(BLOCK_SIZE - block_offset);
            let block = self.load_block(block_index)?;
            if block_offset + step > block.len() {
                bail!("archive block {block_index} is shorter than its file entry");
            }
            output.write_all(&block[block_offset..block_offset + step])?;
            position += step as u64;
        }
        Ok(())
    }

    fn load_block(&mut self, block_index: u64) -> Result<&[u8]> {
        if !self.cache.contains_key(&block_index) {
            let record_index = (block_index / ENTRIES_PER_RECORD as u64) as usize;
            let sub = (block_index as usize) % ENTRIES_PER_RECORD;
            let record = self
                .records
                .get(record_index)
                .ok_or_else(|| anyhow::anyhow!("archive block {block_index} has no offset record"))?;
            let mut offset = record.base;
            for index in 0..sub {
                offset += u64::from(record.sizes[index]) + 1;
            }
            let compressed_size = u64::from(record.sizes[sub]) + 1;
            if offset + compressed_size > self.compressed_size {
                bail!("archive block {block_index} points past the compressed data");
            }
            let compressed = read_at(
                &mut self.file,
                self.compressed_offset + offset,
                compressed_size as usize,
            )?;
            let block = if compressed_size as usize == BLOCK_SIZE {
                compressed
            } else {
                zstd::bulk::decompress(&compressed, BLOCK_SIZE)
                    .with_context(|| format!("cannot decompress archive block {block_index}"))?
            };
            if block.len() != BLOCK_SIZE {
                bail!("archive block {block_index} decompressed to {} bytes instead of {BLOCK_SIZE}", block.len());
            }
            self.cache.insert(block_index, block);
            self.cache_order.push_back(block_index);
            while self.cache_order.len() > 64 {
                if let Some(old) = self.cache_order.pop_front() {
                    self.cache.remove(&old);
                }
            }
        }
        Ok(self.cache.get(&block_index).unwrap())
    }


    /// Read a byte range without extracting the whole file.  Used by the
    /// launcher to inspect magic and small metadata in a large archive.
    pub fn read_file(&mut self, path: &str, offset: u64, length: usize) -> Result<Vec<u8>> {
        let node = self
            .node(path)
            .cloned()
            .ok_or_else(|| anyhow::anyhow!("archive entry not found: {path}"))?;
        if !node.is_file {
            bail!("archive entry is a directory: {path}");
        }
        if offset >= node.file_size || length == 0 {
            return Ok(Vec::new());
        }
        let wanted = (node.file_size - offset).min(length as u64) as usize;
        let mut output = Vec::with_capacity(wanted);
        let mut position = offset;
        while output.len() < wanted {
            let raw = node.file_offset + position;
            let block_index = raw / BLOCK_SIZE as u64;
            let block_offset = (raw % BLOCK_SIZE as u64) as usize;
            let step = (wanted - output.len()).min(BLOCK_SIZE - block_offset);
            let block = self.load_block(block_index)?;
            if block_offset + step > block.len() {
                bail!("archive block {block_index} is shorter than its file entry");
            }
            output.extend_from_slice(&block[block_offset..block_offset + step]);
            position += step as u64;
        }
        Ok(output)
    }

    pub fn extract_file(&mut self, path: &str, output: &Path) -> Result<()> {
        let node = self
            .node(path)
            .ok_or_else(|| anyhow::anyhow!("archive entry not found: {path}"))?
            .clone();
        if !node.is_file {
            bail!("archive entry is a directory: {path}");
        }
        if let Some(parent) = output.parent() {
            fs::create_dir_all(parent)?;
        }
        let temporary = output.with_file_name(format!(
            ".{}.tmp",
            output.file_name().and_then(|name| name.to_str()).unwrap_or("archive")
        ));
        {
            let mut file = File::create(&temporary)
                .with_context(|| format!("cannot create {}", temporary.display()))?;
            self.copy_file(&node, &mut file)?;
            file.flush()?;
        }
        fs::rename(&temporary, output)
            .with_context(|| format!("cannot replace {}", output.display()))?;
        Ok(())
    }

    pub fn extract_tree(
        &mut self,
        tree: &str,
        output: &Path,
        max_size: Option<u64>,
    ) -> Result<usize> {
        let prefix = tree.trim_matches(['/', '\\']);
        let prefix_len = prefix.len();
        let entries = self.entries();
        let mut count = 0;
        for entry in entries {
            if entry.is_dir {
                continue;
            }
            if !prefix.is_empty() {
                let Some(head) = entry.path.get(..prefix_len) else {
                    continue;
                };
                if !head.eq_ignore_ascii_case(prefix)
                    || (entry.path.len() > prefix_len && entry.path.as_bytes()[prefix_len] != b'/')
                {
                    continue;
                }
            }
            if let Some(limit) = max_size {
                if entry.size > limit {
                    continue;
                }
            }
            let relative = entry.path[prefix_len..].trim_start_matches('/');
            if relative.split('/').any(|part| part.is_empty() || part == "." || part == "..") {
                continue;
            }
            let destination = if relative.is_empty() {
                output.to_path_buf()
            } else {
                output.join(relative)
            };
            self.extract_file(&entry.path, &destination)?;
            count += 1;
        }
        Ok(count)
    }

}

fn read_at(file: &mut File, offset: u64, size: usize) -> Result<Vec<u8>> {
    file.seek(SeekFrom::Start(offset))?;
    let mut buffer = vec![0u8; size];
    file.read_exact(&mut buffer)?;
    Ok(buffer)
}

fn read_u64s_be(buffer: &[u8], count: usize) -> Vec<u64> {
    (0..count)
        .map(|index| u64::from_be_bytes(buffer[index * 8..index * 8 + 8].try_into().unwrap()))
        .collect()
}


#[cfg(test)]
mod tests {
    use super::ZArchive;
    use std::fs;
    use std::time::{SystemTime, UNIX_EPOCH};

    fn fixture() -> std::path::PathBuf {
        let unique = SystemTime::now().duration_since(UNIX_EPOCH).unwrap().as_nanos();
        let path = std::env::temp_dir().join(format!("anykyty-zar-{unique}.zar"));
        fs::write(&path, include_bytes!("../tests/fixtures/small.zar")).unwrap();
        path
    }

    #[test]
    fn decodes_extended_name_lengths() {
        let path = fixture();
        let mut archive = ZArchive::open(&path).unwrap();
        let name = format!("long/{}.txt", "a".repeat(130));
        assert!(archive.entries().iter().any(|entry| entry.path == name));
        assert_eq!(archive.read_file(&name, 0, 4).unwrap(), b"long");
        fs::remove_file(path).unwrap();
    }

    #[test]
    fn lists_and_reads_ranges_without_extracting() {
        let path = fixture();
        let mut archive = ZArchive::open(&path).unwrap();
        let entries = archive.entries();
        assert!(entries.iter().any(|entry| entry.path == "sce_sys/trophy2/trophy00.ucp"));
        assert_eq!(archive.read_file("sce_sys/param.json", 0, 2).unwrap(), b"{}");
        assert_eq!(archive.read_file("sce_sys/param.json", 1, 1).unwrap(), b"}");
        fs::remove_file(path).unwrap();
    }

    #[test]
    fn extracts_every_file_for_an_empty_tree() {
        let path = fixture();
        let output = std::env::temp_dir().join(format!("anykyty-zar-all-{}", std::process::id()));
        let _ = fs::remove_dir_all(&output);
        let mut archive = ZArchive::open(&path).unwrap();
        let count = archive.extract_tree("", &output, None).unwrap();
        assert_eq!(count, 6);
        assert!(output.join("eboot.bin").is_file());
        assert!(output.join("データ/メモ.txt").is_file());
        fs::remove_dir_all(output).unwrap();
        fs::remove_file(path).unwrap();
    }

    #[test]
    fn ignores_non_ascii_siblings_when_extracting_a_tree() {
        let path = fixture();
        let output = std::env::temp_dir().join(format!("anykyty-zar-utf8-{}", std::process::id()));
        let _ = fs::remove_dir_all(&output);
        let mut archive = ZArchive::open(&path).unwrap();
        let count = archive.extract_tree("sce_sys", &output, None).unwrap();
        assert_eq!(count, 2);
        assert!(!output.join("データ").exists());
        fs::remove_dir_all(output).unwrap();
        fs::remove_file(path).unwrap();
    }

    #[test]
    fn extracts_a_non_ascii_tree() {
        let path = fixture();
        let output = std::env::temp_dir().join(format!("anykyty-zar-unicode-{}", std::process::id()));
        let _ = fs::remove_dir_all(&output);
        let mut archive = ZArchive::open(&path).unwrap();
        let count = archive.extract_tree("データ", &output, None).unwrap();
        assert_eq!(count, 1);
        assert_eq!(fs::read(output.join("メモ.txt")).unwrap(), b"unicode");
        fs::remove_dir_all(output).unwrap();
        fs::remove_file(path).unwrap();
    }

    #[test]
    fn extracts_a_tree_including_trophy_metadata() {
        let path = fixture();
        let output = std::env::temp_dir().join(format!("anykyty-zar-tree-{}", std::process::id()));
        let _ = fs::remove_dir_all(&output);
        let mut archive = ZArchive::open(&path).unwrap();
        let count = archive.extract_tree("sce_sys", &output, None).unwrap();
        assert_eq!(count, 2);
        assert_eq!(fs::read(output.join("trophy2/trophy00.ucp")).unwrap(), b"trophy");
        fs::remove_dir_all(output).unwrap();
        fs::remove_file(path).unwrap();
    }
}
