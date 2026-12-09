//! XXH3-64 (seed 0, default secret) — std-only port.
//!
//! Ported from the algorithm description in the in-tree reference
//! `3rdparty/xxHash/doc/xxhash_spec.md` (xxHash v0.8.3) and verified
//! against the in-tree `XXH3_64bits` (see `xxh3_parity_vectors.cpp`):
//! every length class (0, 1-3, 4-8, 9-16, 17-128, 129-240, >240) is
//! covered by a known vector in the tests below. Only the unseeded
//! `XXH3_64bits` entry point used by the C++ pipeline identities is
//! implemented; no `withSeed`/`withSecret` variants.
//!
//! Note: in-tree v0.8.3 yields `XXH3_64bits("") = 0x2d06800538d394c2`;
//! the sometimes-quoted `...94c4` value does not match this tree.

const SECRET: [u8; 192] = [
    0xb8, 0xfe, 0x6c, 0x39, 0x23, 0xa4, 0x4b, 0xbe, 0x7c, 0x01, 0x81, 0x2c, 0xf7, 0x21, 0xad, 0x1c,
    0xde, 0xd4, 0x6d, 0xe9, 0x83, 0x90, 0x97, 0xdb, 0x72, 0x40, 0xa4, 0xa4, 0xb7, 0xb3, 0x67, 0x1f,
    0xcb, 0x79, 0xe6, 0x4e, 0xcc, 0xc0, 0xe5, 0x78, 0x82, 0x5a, 0xd0, 0x7d, 0xcc, 0xff, 0x72, 0x21,
    0xb8, 0x08, 0x46, 0x74, 0xf7, 0x43, 0x24, 0x8e, 0xe0, 0x35, 0x90, 0xe6, 0x81, 0x3a, 0x26, 0x4c,
    0x3c, 0x28, 0x52, 0xbb, 0x91, 0xc3, 0x00, 0xcb, 0x88, 0xd0, 0x65, 0x8b, 0x1b, 0x53, 0x2e, 0xa3,
    0x71, 0x64, 0x48, 0x97, 0xa2, 0x0d, 0xf9, 0x4e, 0x38, 0x19, 0xef, 0x46, 0xa9, 0xde, 0xac, 0xd8,
    0xa8, 0xfa, 0x76, 0x3f, 0xe3, 0x9c, 0x34, 0x3f, 0xf9, 0xdc, 0xbb, 0xc7, 0xc7, 0x0b, 0x4f, 0x1d,
    0x8a, 0x51, 0xe0, 0x4b, 0xcd, 0xb4, 0x59, 0x31, 0xc8, 0x9f, 0x7e, 0xc9, 0xd9, 0x78, 0x73, 0x64,
    0xea, 0xc5, 0xac, 0x83, 0x34, 0xd3, 0xeb, 0xc3, 0xc5, 0x81, 0xa0, 0xff, 0xfa, 0x13, 0x63, 0xeb,
    0x17, 0x0d, 0xdd, 0x51, 0xb7, 0xf0, 0xda, 0x49, 0xd3, 0x16, 0x55, 0x26, 0x29, 0xd4, 0x68, 0x9e,
    0x2b, 0x16, 0xbe, 0x58, 0x7d, 0x47, 0xa1, 0xfc, 0x8f, 0xf8, 0xb8, 0xd1, 0x7a, 0xd0, 0x31, 0xce,
    0x45, 0xcb, 0x3a, 0x8f, 0x95, 0x16, 0x04, 0x28, 0xaf, 0xd7, 0xfb, 0xca, 0xbb, 0x4b, 0x40, 0x7e,
];

const PRIME32_1: u64 = 0x9E3779B1;
const PRIME32_2: u64 = 0x85EBCA77;
const PRIME32_3: u64 = 0xC2B2AE3D;
const PRIME64_1: u64 = 0x9E3779B185EBCA87;
const PRIME64_2: u64 = 0xC2B2AE3D27D4EB4F;
const PRIME64_3: u64 = 0x165667B19E3779F9;
const PRIME64_4: u64 = 0x85EBCA77C2B2AE63;
const PRIME64_5: u64 = 0x27D4EB2F165667C5;
const PRIME_MX1: u64 = 0x165667919E3779F9;
const PRIME_MX2: u64 = 0x9FB21C651E98DF25;

fn r64(data: &[u8], off: usize) -> u64 {
    u64::from_le_bytes(data[off..off + 8].try_into().unwrap())
}
fn r32(data: &[u8], off: usize) -> u32 {
    u32::from_le_bytes(data[off..off + 4].try_into().unwrap())
}
fn avalanche(mut x: u64) -> u64 {
    x ^= x >> 37;
    x = x.wrapping_mul(PRIME_MX1);
    x ^= x >> 32;
    x
}
fn avalanche_xxh64(mut x: u64) -> u64 {
    x ^= x >> 33;
    x = x.wrapping_mul(PRIME64_2);
    x ^= x >> 29;
    x = x.wrapping_mul(PRIME64_3);
    x ^= x >> 32;
    x
}
fn mul128_fold(a: u64, b: u64) -> u64 {
    let r = (a as u128) * (b as u128);
    (r as u64) ^ ((r >> 64) as u64)
}
fn mix_step(data: &[u8], secret_off: usize) -> u64 {
    // seed = 0
    let a = r64(data, 0) ^ r64(&SECRET, secret_off);
    let b = r64(data, 8) ^ r64(&SECRET, secret_off + 8);
    mul128_fold(a, b)
}

fn len_0to16(data: &[u8]) -> u64 {
    let len = data.len();
    if len > 8 {
        let low = (r64(&SECRET, 24) ^ r64(&SECRET, 32)) ^ r64(data, 0);
        let high = (r64(&SECRET, 40) ^ r64(&SECRET, 48)) ^ r64(data, len - 8);
        let r = (low as u128) * (high as u128);
        let value = (len as u64)
            .wrapping_add(low.swap_bytes())
            .wrapping_add(high)
            .wrapping_add((r as u64) ^ ((r >> 64) as u64));
        return avalanche(value);
    }
    if len >= 4 {
        let input_first = r32(data, 0) as u64;
        let input_last = r32(data, len - 4) as u64;
        let combined = input_last | (input_first << 32);
        let mut value = (r64(&SECRET, 8) ^ r64(&SECRET, 16)) ^ combined;
        value ^= value.rotate_left(49) ^ value.rotate_left(24);
        value = value.wrapping_mul(PRIME_MX2);
        value ^= (value >> 35).wrapping_add(len as u64);
        value = value.wrapping_mul(PRIME_MX2);
        value ^= value >> 28;
        return value;
    }
    if len > 0 {
        let combined: u32 = (data[len - 1] as u32)
            | ((len as u32) << 8)
            | ((data[0] as u32) << 16)
            | ((data[len >> 1] as u32) << 24);
        let value = ((r32(&SECRET, 0) ^ r32(&SECRET, 4)) as u64) ^ (combined as u64);
        return avalanche_xxh64(value);
    }
    avalanche_xxh64(r64(&SECRET, 56) ^ r64(&SECRET, 64))
}

fn len_17to128(data: &[u8]) -> u64 {
    let len = data.len();
    let mut acc = (len as u64).wrapping_mul(PRIME64_1);
    let rounds = ((len - 1) >> 5) + 1;
    for i in (0..rounds).rev() {
        let start = i * 16;
        let end = len - i * 16 - 16;
        acc = acc.wrapping_add(mix_step(&data[start..start + 16], i * 32));
        acc = acc.wrapping_add(mix_step(&data[end..end + 16], i * 32 + 16));
    }
    avalanche(acc)
}

fn len_129to240(data: &[u8]) -> u64 {
    let len = data.len();
    let mut acc = (len as u64).wrapping_mul(PRIME64_1);
    let chunks = len >> 4;
    for i in 0..8 {
        acc = acc.wrapping_add(mix_step(&data[i * 16..i * 16 + 16], i * 16));
    }
    acc = avalanche(acc);
    for i in 8..chunks {
        acc = acc.wrapping_add(mix_step(&data[i * 16..i * 16 + 16], (i - 8) * 16 + 3));
    }
    acc = acc.wrapping_add(mix_step(&data[len - 16..len], 119));
    avalanche(acc)
}

const STRIPE_LEN: usize = 64;
const BLOCK_LEN: usize = 1024; // 192-byte secret: 16 stripes/block

fn accumulate(acc: &mut [u64; 8], stripe: &[u8], secret_off: usize) {
    for i in 0..8 {
        let value = r64(stripe, i * 8) ^ r64(&SECRET, secret_off + i * 8);
        acc[i ^ 1] = acc[i ^ 1].wrapping_add(r64(stripe, i * 8));
        acc[i] = acc[i].wrapping_add((value as u32 as u64) * (value >> 32));
    }
}
fn scramble(acc: &mut [u64; 8]) {
    for i in 0..8 {
        acc[i] ^= acc[i] >> 47;
        acc[i] ^= r64(&SECRET, SECRET.len() - 64 + i * 8);
        acc[i] = acc[i].wrapping_mul(PRIME32_1);
    }
}
fn merge(acc: &[u64; 8], init: u64, secret_off: usize) -> u64 {
    let mut result = init;
    for i in 0..4 {
        let a = acc[i * 2] ^ r64(&SECRET, secret_off + i * 16);
        let b = acc[i * 2 + 1] ^ r64(&SECRET, secret_off + i * 16 + 8);
        result = result.wrapping_add(mul128_fold(a, b));
    }
    avalanche(result)
}

fn len_large(data: &[u8]) -> u64 {
    let len = data.len();
    let mut acc: [u64; 8] = [
        PRIME32_3, PRIME64_1, PRIME64_2, PRIME64_3, PRIME64_4, PRIME32_2, PRIME64_5, PRIME32_1,
    ];
    let nb_blocks = (len - 1) / BLOCK_LEN;
    for block in 0..nb_blocks {
        for n in 0..(BLOCK_LEN / STRIPE_LEN) {
            let off = block * BLOCK_LEN + n * STRIPE_LEN;
            accumulate(&mut acc, &data[off..off + STRIPE_LEN], n * 8);
        }
        scramble(&mut acc);
    }
    // last block: all full stripes of the remaining bytes, then last 64 bytes
    let last_off = nb_blocks * BLOCK_LEN;
    let remaining = len - last_off;
    let n_full = (remaining - 1) / STRIPE_LEN;
    for n in 0..n_full {
        let off = last_off + n * STRIPE_LEN;
        accumulate(&mut acc, &data[off..off + STRIPE_LEN], n * 8);
    }
    accumulate(&mut acc, &data[len - STRIPE_LEN..len], SECRET.len() - 71);
    merge(&acc, (len as u64).wrapping_mul(PRIME64_1), 11)
}

/// XXH3-64 with seed 0 and the default secret (C `XXH3_64bits`).
pub fn xxh3_64(data: &[u8]) -> u64 {
    let len = data.len();
    if len <= 16 {
        len_0to16(data)
    } else if len <= 128 {
        len_17to128(data)
    } else if len <= 240 {
        len_129to240(data)
    } else {
        len_large(data)
    }
}

pub fn xxh3_hex(data: &[u8]) -> String {
    format!("{:016x}", xxh3_64(data))
}

/// Domain-framed digest over parts (mirrors the SHA-256 `_digest` framing:
/// DOMAIN, then u64-LE length-prefixed parts), hashed with XXH3-64.
pub fn xxh3_digest_hex(parts: &[&[u8]]) -> String {
    let mut buf = Vec::new();
    buf.extend_from_slice(crate::catalog::DOMAIN);
    for part in parts {
        buf.extend_from_slice(&(part.len() as u64).to_le_bytes());
        buf.extend_from_slice(part);
    }
    xxh3_hex(&buf)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn pat(n: usize) -> Vec<u8> {
        (0..n).map(|i| ((i * 31 + 7) & 0xff) as u8).collect()
    }

    #[test]
    fn known_vectors_from_in_tree_ref() {
        // Generated by compiling 3rdparty/xxHash (v0.8.3) XXH3_64bits.
        assert_eq!(xxh3_hex(b""), "2d06800538d394c2");
        assert_eq!(xxh3_hex(b"a"), "e6c632b61e964e1f");
        assert_eq!(xxh3_hex(b"abc"), "78af5f94892f3950");
        assert_eq!(xxh3_hex(b"abcd"), "6497a96f53a89890");
        assert_eq!(xxh3_hex(b"aaaaaaaa"), "c9dbc05573cd5d9a");
        assert_eq!(xxh3_hex(b"hello world"), "d447b1ea40e6988b");
        assert_eq!(xxh3_hex(&pat(9)), "cbe393399f17ffbd");
        assert_eq!(xxh3_hex(&pat(16)), "7e484c18d74895d0");
        assert_eq!(xxh3_hex(&pat(17)), "208bde5ee2bed407");
        assert_eq!(xxh3_hex(&pat(32)), "03df0ac5255d1446");
        assert_eq!(xxh3_hex(&pat(100)), "8c97158042fbf926");
        assert_eq!(xxh3_hex(&pat(128)), "f92b70eaa21a6288");
        assert_eq!(xxh3_hex(&pat(129)), "f8f76713f2bb60fa");
        assert_eq!(xxh3_hex(&pat(240)), "ccc7375172c41f03");
        assert_eq!(xxh3_hex(&pat(241)), "0b3b630948ce4a00");
        assert_eq!(xxh3_hex(&pat(1024)), "23bc880ebf0d29c6");
        assert_eq!(xxh3_hex(&pat(2048)), "19f6f9c987331373");
    }
}
