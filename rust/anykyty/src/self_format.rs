use anyhow::{anyhow, bail, Context, Result};
use std::collections::{HashMap, HashSet};
use std::fs;
use std::path::{Path, PathBuf};

const SELF_MAGIC: u32 = 0x1d3d_154f;
const SELF_MAGIC_KERNEL: u32 = 0xeef5_1454;
const RECORD_OFFSET: usize = 0x40;
const RECORD_SIZE: usize = 0x20;
const RECORD_HAS_SEGMENT: u64 = 0x800;
const RECORD_SEGMENT_SHIFT: u32 = 20;
const FIRST_REGION: u64 = 0x400;
const MAX_ALIGNMENT_PADDING: u64 = 64 * 1024 * 1024;
const MAX_OUTPUT_FACTOR: u64 = 4;
const MIN_OUTPUT_LIMIT: u64 = 256 * 1024 * 1024;
const PT_NULL: u32 = 0;
const PT_LOAD: u32 = 1;
const PT_DYNAMIC: u32 = 2;
const PT_INTERP: u32 = 3;
const PT_NOTE: u32 = 4;
const PT_PHDR: u32 = 6;
const PT_TLS: u32 = 7;
const ENTROPY_LIMIT: f64 = 7.5;
const ENTROPY_SAMPLE: u64 = 0x10000;
const ENTROPY_LARGE: u64 = 0x1000;

#[derive(Clone)]
struct Phdr {
    index: usize,
    kind: u32,
    flags: u32,
    offset: u64,
    vaddr: u64,
    size: u64,
    memory: u64,
    align: u64,
    source: u64,
    host: Option<usize>,
    container: Option<usize>,
    new: u64,
}

#[derive(Clone)]
struct Region {
    owner: Option<usize>,
    old: u64,
    size: u64,
    vaddr: u64,
    align: u64,
    new: u64,
}

fn entropy(data: &[u8]) -> f64 {
    if data.is_empty() {
        return 0.0;
    }
    let mut counts = [0usize; 256];
    for &byte in data {
        counts[byte as usize] += 1;
    }
    let length = data.len() as f64;
    -counts
        .iter()
        .filter(|&&count| count != 0)
        .map(|&count| {
            let probability = count as f64 / length;
            probability * probability.log2()
        })
        .sum::<f64>()
}

fn read_records(data: &[u8]) -> Vec<(u64, u64, u64)> {
    let mut records = Vec::new();
    let mut offset = RECORD_OFFSET;
    while offset + RECORD_SIZE <= FIRST_REGION as usize {
        let flags = u64::from_le_bytes(data[offset..offset + 8].try_into().unwrap());
        let segment = u64::from_le_bytes(data[offset + 8..offset + 16].try_into().unwrap());
        let size = u64::from_le_bytes(data[offset + 16..offset + 24].try_into().unwrap());
        let size_again = u64::from_le_bytes(data[offset + 24..offset + 32].try_into().unwrap());
        if size == 0 || size != size_again {
            break;
        }
        if segment >= data.len() as u64 || segment < 0x350 || segment % 0x10 != 0 {
            break;
        }
        if size > data.len() as u64 {
            break;
        }
        records.push((flags, segment, size));
        offset += RECORD_SIZE;
    }
    records
}

fn parse_elf_at(data: &[u8], inner: usize) -> Result<(usize, Vec<u8>, Vec<Phdr>)> {
    if inner + 0x40 > data.len() {
        bail!("inner ELF header is truncated");
    }
    let header = data[inner..inner + 0x40].to_vec();
    if header[4] != 2 || header[5] != 1 {
        bail!("inner ELF is not 64-bit little-endian");
    }
    let version = u32::from_le_bytes(header[0x14..0x18].try_into().unwrap());
    if header[6] != 1 || version != 1 {
        bail!(
            "unsupported inner ELF version (identification {}, object {})",
            header[6],
            version
        );
    }
    let program_offset = u64::from_le_bytes(header[0x20..0x28].try_into().unwrap());
    let machine = u16::from_le_bytes(header[0x12..0x14].try_into().unwrap());
    if machine != 62 {
        bail!("unsupported inner ELF machine {machine} (expected 62)");
    }
    let header_size = u16::from_le_bytes(header[0x34..0x36].try_into().unwrap());
    if header_size != 64 {
        bail!("invalid inner ELF header size {header_size} (expected 64)");
    }
    let entry_size = u16::from_le_bytes(header[0x36..0x38].try_into().unwrap());
    let count = u16::from_le_bytes(header[0x38..0x3a].try_into().unwrap()) as usize;
    if entry_size != 56 || count == 0 {
        bail!("program header table is {count} entries of {entry_size} bytes");
    }
    if program_offset < header.len() as u64 {
        bail!("ELF program header table overlaps the ELF header");
    }
    let table_start = inner as u64 + program_offset;
    let table_end = table_start + count as u64 * 56;
    if table_end > data.len() as u64 {
        bail!("ELF program header table does not fit the file");
    }
    let mut headers = Vec::with_capacity(count);
    for index in 0..count {
        let offset = table_start as usize + index * 56;
        let kind = u32::from_le_bytes(data[offset..offset + 4].try_into().unwrap());
        let flags = u32::from_le_bytes(data[offset + 4..offset + 8].try_into().unwrap());
        let file_offset = u64::from_le_bytes(data[offset + 8..offset + 16].try_into().unwrap());
        let vaddr = u64::from_le_bytes(data[offset + 16..offset + 24].try_into().unwrap());
        let file_size = u64::from_le_bytes(data[offset + 32..offset + 40].try_into().unwrap());
        let memory_size = u64::from_le_bytes(data[offset + 40..offset + 48].try_into().unwrap());
        let alignment = u64::from_le_bytes(data[offset + 48..offset + 56].try_into().unwrap());
        if kind != PT_NULL && alignment != 0 && alignment & (alignment - 1) != 0 {
            bail!("segment {index} alignment is not a power of two");
        }
        if (kind == PT_LOAD || kind == PT_TLS) && file_size > memory_size {
            bail!("segment {index} file size exceeds memory size");
        }
        if kind == PT_TLS {
            if alignment > 8192 {
                bail!("segment {index} TLS alignment exceeds 8192");
            }
            if memory_size > 0x7fff_0000 {
                bail!("segment {index} TLS memory size exceeds 0x7fff0000");
            }
        }
        if (kind == PT_LOAD || kind == PT_TLS) && vaddr > u64::MAX - memory_size {
            bail!("segment {index} memory range exceeds ELF64");
        }
        headers.push(Phdr {
            index,
            kind,
            flags,
            offset: file_offset,
            vaddr,
            size: file_size,
            memory: memory_size,
            align: alignment,
            source: file_offset,
            host: None,
            container: None,
            new: 0,
        });
    }
    Ok((inner, header, headers))
}

fn parse_elf(data: &[u8]) -> Result<(usize, Vec<u8>, Vec<Phdr>)> {
    let mut search = 0usize;
    let mut first_error = None;
    while let Some(found) = data[search..].windows(4).position(|window| window == b"\x7fELF") {
        let inner = search + found;
        match parse_elf_at(data, inner) {
            Ok(result) => return Ok(result),
            Err(error) => {
                if first_error.is_none() {
                    first_error = Some(error);
                }
            }
        }
        search = inner + 1;
    }
    Err(first_error.unwrap_or_else(|| anyhow!("no inner ELF header")))
}

fn load_for(headers: &[Phdr], loads: &[usize], vaddr: u64, size: u64) -> Option<usize> {
    let mut found = None;
    for &index in loads {
        let header = &headers[index];
        let end = header.vaddr + header.memory;
        if header.memory != 0
            && header.vaddr <= vaddr
            && (vaddr < end || (size == 0 && vaddr == end))
        {
            found = Some(index);
        }
    }
    found
}

fn place_segments(data: &[u8], headers: &mut [Phdr], records: &[(u64, u64, u64)]) -> Result<Vec<u8>> {
    for header in headers.iter_mut() {
        if header.kind == PT_NULL {
            header.flags = 0;
            header.offset = 0;
            header.vaddr = 0;
            header.size = 0;
            header.memory = 0;
            header.align = 0;
            header.source = 0;
        }
    }
    let loads: Vec<usize> = headers
        .iter()
        .enumerate()
        .filter(|(_, header)| header.kind == PT_LOAD)
        .map(|(index, _)| index)
        .collect();
    let mut zero_filled = Vec::new();
    let mut used = HashSet::new();
    let mut placed = HashSet::new();
    for &(flags, segment, size) in records {
        let target = (flags >> RECORD_SEGMENT_SHIFT) as usize;
        if flags & RECORD_HAS_SEGMENT != 0
            && target < headers.len()
            && !placed.contains(&target)
            && headers[target].size == size
        {
            headers[target].source = segment;
            placed.insert(target);
        }
    }
    let recorded: Vec<usize> = headers
        .iter()
        .filter(|header| {
            placed.contains(&header.index) && header.vaddr == 0 && header.kind != PT_LOAD
        })
        .map(|header| header.index)
        .collect();

    for index in 0..headers.len() {
        let header = headers[index].clone();
        if header.kind != PT_INTERP
            || header.vaddr != 0
            || header.size == 0
            || placed.contains(&header.index)
        {
            continue;
        }
        let containers: Vec<usize> = loads
            .iter()
            .copied()
            .filter(|&load_index| {
                let load = &headers[load_index];
                load.offset <= header.offset && header.offset + header.size <= load.offset + load.size
            })
            .collect();
        if let Some(host) = containers
            .into_iter()
            .min_by_key(|&load_index| headers[load_index].size)
        {
            headers[index].host = Some(host);
            placed.insert(index);
        }
    }

    for index in 0..headers.len() {
        let header = headers[index].clone();
        if header.kind != PT_DYNAMIC
            || header.vaddr != 0
            || header.size == 0
            || placed.contains(&header.index)
        {
            continue;
        }
        let containers: Vec<usize> = recorded
            .iter()
            .copied()
            .filter(|&other_index| {
                let other = &headers[other_index];
                other.offset <= header.offset && header.offset + header.size <= other.offset + other.size
            })
            .collect();
        if let Some(container) = containers
            .into_iter()
            .min_by_key(|&other_index| headers[other_index].size)
        {
            headers[index].source =
                headers[container].source + header.offset - headers[container].offset;
            headers[index].container = Some(container);
            placed.insert(index);
        }
    }

    if let Some(&last) = recorded.iter().max_by_key(|&&index| headers[index].offset) {
        let mut cursor = headers[last].source + headers[last].size;
        let mut trailing: Vec<usize> = headers
            .iter()
            .filter(|header| {
                !placed.contains(&header.index)
                    && header.vaddr == 0
                    && header.kind != PT_LOAD
                    && header.size != 0
                    && header.offset > headers[last].offset
            })
            .map(|header| header.index)
            .collect();
        trailing.sort_by_key(|&index| headers[index].offset);
        for index in trailing {
            placed.insert(index);
            if headers[index].kind == PT_NOTE {
                headers[index].source = 0;
                headers[index].size = 0;
                continue;
            }
            headers[index].source = cursor;
            cursor += headers[index].size;
            if cursor > data.len() as u64 {
                headers[index].source = 0;
                headers[index].size = 0;
            }
        }
    }

    for &load in &loads {
        if headers[load].size == 0 || placed.contains(&headers[load].index) {
            continue;
        }
        for (record_index, &(flags, segment, size)) in records.iter().enumerate() {
            if flags & RECORD_HAS_SEGMENT != 0 || used.contains(&record_index) {
                continue;
            }
            if size == headers[load].size {
                used.insert(record_index);
                headers[load].source = segment;
                break;
            }
        }
    }

    for &load in &loads {
        let header = &headers[load];
        if header.size != 0
            && (header.source > data.len() as u64
                || header.size > data.len() as u64 - header.source)
        {
            bail!("segment {} does not fit the file", header.index);
        }
    }

    let mut tail: Option<(u64, u64)> = None;
    for index in 0..headers.len() {
        let mut header = headers[index].clone();
        if header.kind == PT_LOAD {
            continue;
        }
        if let Some(host) = header.host {
            header.source = headers[host].source + header.offset - headers[host].offset;
        }
        if placed.contains(&header.index) {
            if let Some(host) = load_for(headers, &loads, header.vaddr, header.size) {
                let offset = header.vaddr - headers[host].vaddr;
                if headers[host].size != 0
                    && offset <= headers[host].size
                    && header.size <= headers[host].size - offset
                    && header.source == headers[host].source + offset
                {
                    header.host = Some(host);
                }
            }
            if header.size != 0
                && tail.map_or(true, |(tail_offset, _)| header.offset > tail_offset)
            {
                tail = Some((header.offset, header.source.wrapping_sub(header.offset)));
            }
            headers[index] = header;
            continue;
        }
        if header.vaddr != 0 || matches!(header.kind, PT_PHDR | PT_DYNAMIC | PT_TLS) {
            let host = load_for(headers, &loads, header.vaddr, header.size);
            let Some(host) = host else {
                if header.size == 0 {
                    header.source = 0;
                    headers[index] = header;
                    continue;
                }
                bail!("segment {} vaddr {:#x} is in no PT_LOAD", header.index, header.vaddr);
            };
            let offset = header.vaddr - headers[host].vaddr;
            if header.size != 0
                && (offset > headers[host].size || header.size > headers[host].size - offset)
            {
                if header.kind != PT_TLS || header.size > headers[host].memory - offset {
                    bail!(
                        "segment {} does not fit the file-backed range of PT_LOAD {}",
                        header.index,
                        headers[host].index
                    );
                }
                let limit = (MAX_OUTPUT_FACTOR * data.len() as u64).max(MIN_OUTPUT_LIMIT);
                if zero_filled.len() as u64 + header.size > limit {
                    bail!(
                        "segment {} needs {} bytes of output, more than the {} allowed for a {} byte container",
                        header.index,
                        header.size,
                        limit,
                        data.len()
                    );
                }
                let backed = if offset < headers[host].size {
                    let start = (headers[host].source + offset) as usize;
                    let end = (headers[host].source + headers[host].size) as usize;
                    data[start..end].to_vec()
                } else {
                    Vec::new()
                };
                header.source = data.len() as u64 + zero_filled.len() as u64;
                zero_filled.extend_from_slice(&backed);
                zero_filled.resize(zero_filled.len() + (header.size as usize - backed.len()), 0);
                headers[index] = header;
                continue;
            }
            if headers[host].size == 0 || offset > headers[host].size {
                header.source = 0;
                headers[index] = header;
                continue;
            }
            header.host = Some(host);
            header.source = headers[host].source + offset;
            if header.size != 0
                && tail.map_or(true, |(tail_offset, _)| header.offset > tail_offset)
            {
                tail = Some((header.offset, header.source.wrapping_sub(header.offset)));
            }
        } else if header.size != 0 {
            header.source = header.offset + tail.map_or(0, |(_, delta)| delta);
            if header.source > data.len() as u64 {
                header.source = data.len() as u64;
            }
            let keep = (data.len() as u64).saturating_sub(header.source);
            header.size = header.size.min(keep);
            header.memory = header.memory.min(keep);
        }
        headers[index] = header;
    }

    let end = data.len() as u64 + zero_filled.len() as u64;
    for header in headers.iter() {
        if header.kind == PT_LOAD && header.size == 0 {
            continue;
        }
        if header.source > end || header.size > end - header.source {
            bail!("segment {} does not fit the file", header.index);
        }
    }
    Ok(zero_filled)
}

fn segment_entropy(data: &[u8], header: &Phdr) -> f64 {
    let start = header.source as usize;
    let size = header.size as usize;
    if header.size as u64 <= ENTROPY_SAMPLE {
        return entropy(&data[start..start + size]);
    }
    let sample = ENTROPY_SAMPLE as usize;
    let offsets = [0usize, (size - sample) / 2, size - sample];
    offsets
        .iter()
        .map(|&offset| entropy(&data[start + offset..start + offset + sample]))
        .fold(f64::INFINITY, f64::min)
}

fn check_decrypted(data: &[u8], headers: &[Phdr]) -> Result<()> {
    let mut encrypted = Vec::new();
    let mut encrypted_large = 0u64;
    let mut total = 0u64;
    let mut load_count = 0usize;
    for header in headers {
        if header.kind != PT_LOAD || header.size == 0 {
            continue;
        }
        load_count += 1;
        total += header.size;
        let value = segment_entropy(data, header);
        if value >= ENTROPY_LIMIT {
            encrypted.push((header.index, header.source, value));
            if header.size >= ENTROPY_LARGE {
                encrypted_large += header.size;
            }
        }
    }
    let every = !encrypted.is_empty() && encrypted.len() == load_count;
    if !encrypted.is_empty() && (every || encrypted_large * 2 > total) {
        let listed = encrypted
            .iter()
            .map(|(index, source, value)| format!("segment {index} at {source:#x} ({value:.2} bits per byte)"))
            .collect::<Vec<_>>()
            .join(", ");
        if every {
            bail!("every load segment looks encrypted: {listed}");
        }
        bail!("most load bytes look encrypted: {listed}");
    }
    Ok(())
}

fn region_for(regions: &[Region], offset: u64, size: u64) -> Option<usize> {
    regions
        .iter()
        .position(|region| region.old <= offset && offset + size <= region.old + region.size)
}

fn output_region(
    headers: &[Phdr],
    load_regions: &HashMap<usize, usize>,
    regions: &[Region],
    header: &Phdr,
) -> Option<usize> {
    let host = if header.kind == PT_LOAD {
        Some(header.index)
    } else {
        header.host
    };
    if let Some(host) = host {
        if let Some(&region) = load_regions.get(&host) {
            return Some(region);
        }
    }
    let _ = headers;
    region_for(regions, header.source, header.size)
}

pub fn unwrap(input: &str, output: &str, verbose: bool) -> Result<usize> {
    let source = Path::new(input);
    let destination = Path::new(output);
    if let (Ok(source_real), Ok(destination_real)) = (source.canonicalize(), destination.canonicalize()) {
        if source_real == destination_real {
            bail!("output aliases the input container");
        }
    }
    let data = fs::read(source).with_context(|| format!("cannot read {input}"))?;
    if data.len() < FIRST_REGION as usize {
        bail!("file is smaller than the SELF header area");
    }
    let magic = u32::from_le_bytes(data[0..4].try_into().unwrap());
    if magic != SELF_MAGIC && magic != SELF_MAGIC_KERNEL {
        bail!("not a SELF container (magic {magic:#x})");
    }
    let records = read_records(&data);
    let (inner, elf_header, mut headers) = parse_elf(&data)?;
    let phdrs: Vec<usize> = headers
        .iter()
        .filter(|header| header.kind == PT_PHDR)
        .map(|header| header.index)
        .collect();
    if phdrs.len() > 1 {
        bail!("more than one PT_PHDR segment");
    }
    let phdr = phdrs.first().copied();
    if let Some(phdr) = phdr {
        if headers[phdr].size < (headers.len() * 56) as u64
            || headers[phdr].memory < (headers.len() * 56) as u64
        {
            bail!("PT_PHDR does not cover the program header table");
        }
        if headers
            .iter()
            .any(|header| header.kind == PT_LOAD && header.index < phdr)
        {
            bail!("PT_PHDR must precede the load segments");
        }
    }
    let zero_filled = place_segments(&data, &mut headers, &records)?;
    if let Some(phdr) = phdr {
        let header = &headers[phdr];
        let Some(host) = header.host else {
            bail!("PT_PHDR is not in a file-backed load segment");
        };
        let table_offset = u64::from_le_bytes(elf_header[0x20..0x28].try_into().unwrap());
        let table = inner as u64 + table_offset;
        let table_size = headers.len() * 56;
        let start = header.source as usize;
        if data[start..start + table_size]
            != data[table as usize..table as usize + table_size]
        {
            bail!("PT_PHDR does not map the program header table");
        }
        let _ = host;
    }
    check_decrypted(&data, &headers)?;

    let mut regions: Vec<Region> = Vec::new();
    let mut load_regions: HashMap<usize, usize> = HashMap::new();
    for header in &headers {
        if header.kind == PT_LOAD && header.size != 0 {
            load_regions.insert(header.index, regions.len());
            regions.push(Region {
                owner: Some(header.index),
                old: header.source,
                size: header.size,
                vaddr: header.vaddr,
                align: header.align,
                new: 0,
            });
        }
    }
    for header in &headers {
        if header.kind == PT_LOAD || header.size == 0 || header.container.is_some() {
            continue;
        }
        if region_for(&regions, header.source, header.size).is_none() {
            regions.push(Region {
                owner: None,
                old: header.source,
                size: header.size,
                vaddr: header.vaddr,
                align: header.align,
                new: 0,
            });
        }
    }
    regions.sort_by_key(|region| region.old);
    load_regions.clear();
    for (index, region) in regions.iter().enumerate() {
        if let Some(owner) = region.owner {
            load_regions.insert(owner, index);
        }
    }

    for header in &headers {
        if header.size == 0 && (header.kind == PT_LOAD || header.source == 0) {
            continue;
        }
        let Some(region_index) = output_region(&headers, &load_regions, &regions, header) else {
            continue;
        };
        let alignment = header.align;
        if alignment <= 1 || alignment & (alignment - 1) != 0 {
            continue;
        }
        let region = &mut regions[region_index];
        let current = if region.align != 0 && region.align & (region.align - 1) == 0 {
            region.align
        } else {
            1
        };
        let delta = header
            .source
            .checked_sub(region.old)
            .ok_or_else(|| anyhow!("segment {} starts before its output region", header.index))?;
        let address = header.vaddr.wrapping_sub(delta);
        if (address.wrapping_sub(region.vaddr)) % current.min(alignment) != 0 {
            bail!(
                "segment {} has incompatible alignment within its output region",
                header.index
            );
        }
        if alignment > current {
            region.align = alignment;
            region.vaddr = address;
        }
    }

    let program_offset = u64::from_le_bytes(elf_header[0x20..0x28].try_into().unwrap());
    let mut cursor = FIRST_REGION.max(program_offset + headers.len() as u64 * 56);
    let mut padding = 0u64;
    for region in &mut regions {
        let alignment = if region.align != 0 && region.align & (region.align - 1) == 0 {
            region.align
        } else {
            1
        };
        let placed = cursor + (region.vaddr.wrapping_sub(cursor)) % alignment;
        padding += placed - cursor;
        region.new = placed;
        cursor = placed + region.size;
    }
    let mut empty_end = cursor;
    for header in &headers {
        if header.kind == PT_LOAD && header.size == 0 {
            empty_end = empty_end.max(header.vaddr % header.align.max(1));
        }
    }
    padding += empty_end - cursor;
    if padding > MAX_ALIGNMENT_PADDING {
        bail!("segment alignment requires more than {MAX_ALIGNMENT_PADDING} bytes of output padding");
    }
    cursor = empty_end;
    let output_limit = (MAX_OUTPUT_FACTOR * data.len() as u64).max(MIN_OUTPUT_LIMIT);
    if cursor > output_limit {
        bail!(
            "the load segments need {cursor} bytes of output, more than the {output_limit} allowed for a {} byte container",
            data.len()
        );
    }

    let mut result = vec![0u8; cursor as usize];
    for region in &regions {
        let start = region.old as usize;
        let end = (region.old + region.size) as usize;
        let target = region.new as usize;
        let destination = &mut result[target..target + region.size as usize];
        let file_part = &data[start..end.min(data.len())];
        destination[..file_part.len()].copy_from_slice(file_part);
        if file_part.len() < destination.len() {
            let tail_start = start.saturating_sub(data.len());
            let tail_end = end - data.len();
            destination[file_part.len()..].copy_from_slice(&zero_filled[tail_start..tail_end]);
        }
    }

    for index in 0..headers.len() {
        let mut header = headers[index].clone();
        if header.size == 0 && (header.kind == PT_LOAD || header.source == 0) {
            header.new = if header.kind == PT_LOAD {
                header.vaddr % header.align.max(1)
            } else {
                0
            };
            headers[index] = header;
            continue;
        }
        let region = output_region(&headers, &load_regions, &regions, &header);
        header.new = match region {
            Some(region_index) => {
                let delta = header.source.checked_sub(regions[region_index].old).ok_or_else(|| {
                    anyhow!("segment {} starts before its output region", header.index)
                })?;
                regions[region_index]
                    .new
                    .checked_add(delta)
                    .ok_or_else(|| anyhow!("segment {} overflows its output offset", header.index))?
            }
            None => header.source,
        };
        if header.new + header.size > result.len() as u64 {
            bail!("segment {} escaped the output", header.index);
        }
        headers[index] = header;
    }

    let mut final_program_offset = program_offset;
    if let Some(phdr) = phdr {
        final_program_offset = headers[phdr].new;
    }
    result[..0x40].copy_from_slice(&elf_header);
    result[0x20..0x28].copy_from_slice(&final_program_offset.to_le_bytes());
    result[0x28..0x30].copy_from_slice(&0u64.to_le_bytes());
    result[0x3c..0x3e].copy_from_slice(&0u16.to_le_bytes());
    result[0x3e..0x40].copy_from_slice(&0u16.to_le_bytes());
    for item in &headers {
        let offset = final_program_offset as usize + item.index * 56;
        result[offset..offset + 4].copy_from_slice(&item.kind.to_le_bytes());
        result[offset + 4..offset + 8].copy_from_slice(&item.flags.to_le_bytes());
        result[offset + 8..offset + 16].copy_from_slice(&item.new.to_le_bytes());
        result[offset + 16..offset + 24].copy_from_slice(&item.vaddr.to_le_bytes());
        result[offset + 24..offset + 32].copy_from_slice(&item.vaddr.to_le_bytes());
        result[offset + 32..offset + 40].copy_from_slice(&item.size.to_le_bytes());
        result[offset + 40..offset + 48].copy_from_slice(&item.memory.to_le_bytes());
        result[offset + 48..offset + 56].copy_from_slice(&item.align.to_le_bytes());
    }

    if verbose {
        println!(
            "{}: {:#x} bytes, inner ELF at {:#x}, {} program headers, {} SELF records",
            source.file_name().and_then(|name| name.to_str()).unwrap_or(input),
            data.len(),
            inner,
            headers.len(),
            records.len()
        );
        for item in &headers {
            let name: String = match item.kind {
                PT_LOAD => "PT_LOAD".into(),
                PT_DYNAMIC => "PT_DYNAMIC".into(),
                PT_INTERP => "PT_INTERP".into(),
                PT_NOTE => "PT_NOTE".into(),
                PT_PHDR => "PT_PHDR".into(),
                PT_TLS => "PT_TLS".into(),
                0x6474_e550 => "PT_GNU_EH_FRAME".into(),
                0x6474_e551 => "PT_GNU_STACK".into(),
                0x6474_e552 => "PT_GNU_RELRO".into(),
                0x6100_0000 => "PT_SCE_DYNLIBDATA".into(),
                0x6100_0001 => "PT_OS_PROCPARAM".into(),
                0x6100_0002 => "PT_OS_0x61000002".into(),
                0x6fff_ff00 => "PT_OS_0x6fffff00".into(),
                0x6fff_ff01 => "PT_OS_0x6fffff01".into(),
                other => format!("PT_{other:#x}"),
            };
            let moved = if item.new == item.offset {
                String::new()
            } else {
                format!(", was {:#x}", item.offset)
            };
            println!(
                "  [{:2}] {:<18} vaddr={:#011x} filesz={:#010x} offset={:#010x}{}",
                item.index, name, item.vaddr, item.size, item.new, moved
            );
        }
    }

    if let Some(parent) = destination.parent() {
        fs::create_dir_all(parent)?;
    }
    let temporary = temporary_path(destination);
    fs::write(&temporary, &result)?;
    #[cfg(unix)]
    if let Ok(metadata) = fs::metadata(destination) {
        use std::os::unix::fs::PermissionsExt;
        let _ = fs::set_permissions(&temporary, fs::Permissions::from_mode(metadata.permissions().mode()));
    }
    fs::rename(&temporary, destination)?;
    Ok(result.len())
}

fn temporary_path(destination: &Path) -> PathBuf {
    use std::time::{SystemTime, UNIX_EPOCH};
    let nanos = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|duration| duration.as_nanos())
        .unwrap_or(0);
    let name = format!(".unwrap-self-{}-{nanos}", std::process::id());
    destination.with_file_name(name)
}
