// XXH3 identity parity probe (offline, host compile).
//
// Independently reconstructs, in C++, the byte serializations that
// ManifestModuleIdentity / ManifestPipelineIdentity build with
// IR::Writer/Io (pipelineManifestFormat.cpp:1191-1240,
// recompiler/ir/Serialize.h) for the fields a shader-catalog entry
// carries, hashes them with the in-tree XXH3_64bits
// (3rdparty/xxHash, v0.8.3), and prints the resulting identity keys.
//
// Catalog adaptations (documented in rust-catalog/README.md):
//   - `variant` bytes stand in for Raw(static_state) bytes; the
//     ResourceSpecialization Io payload is three zero u32 vector counts
//     and the modes/linked suffixes are omitted (no catalog fields).
//   - `pipeline` bytes stand in for Raw(&GraphicsPipelineKey{stage_ids=0}).
//   - stages[4] is a presence encoding (own graphics slot = 0, rest
//     NO_STAGE=UINT32_MAX), not manifest module indices.
//   - catalog_key has no C++ counterpart: DOMAIN + u64-LE length-framed
//     parts [scope, float, device, stamp, module_hex, pipeline_hex, stage].
//
// Input: TSV produced by tools/native-backend/gen_xxh3_vectors.py.
// Build (from repo root):
//   clang -O2 -I3rdparty/xxHash -c 3rdparty/xxHash/xxhash.c -o /tmp/xxhash.o
//   clang++ -O2 -I3rdparty/xxHash \
//     tools/native-backend/rust-catalog/tools/xxh3_parity_vectors.cpp \
//     /tmp/xxhash.o -o /tmp/xxh3_parity_vectors
//   /tmp/xxh3_parity_vectors tools/native-backend/xxh3_entry_vectors.tsv
#include <xxhash.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

std::vector<std::string> Split(const std::string& line) {
	std::vector<std::string> out;
	size_t pos = 0;
	while (true) {
		const size_t tab = line.find('\t', pos);
		if (tab == std::string::npos) {
			out.push_back(line.substr(pos));
			break;
		}
		out.push_back(line.substr(pos, tab - pos));
		pos = tab + 1;
	}
	return out;
}

std::vector<uint8_t> Unhex(const std::string& hex) {
	std::vector<uint8_t> out;
	out.reserve(hex.size() / 2);
	for (size_t i = 0; i + 1 < hex.size(); i += 2) {
		out.push_back(static_cast<uint8_t>(std::stoul(hex.substr(i, 2), nullptr, 16)));
	}
	return out;
}

void PutU32(std::vector<uint8_t>& b, uint32_t v) {
	for (int i = 0; i < 4; i++) b.push_back(static_cast<uint8_t>(v >> (8 * i)));
}
void PutU64(std::vector<uint8_t>& b, uint64_t v) {
	for (int i = 0; i < 8; i++) b.push_back(static_cast<uint8_t>(v >> (8 * i)));
}

std::string Hex16(uint64_t v) {
	char buf[17];
	std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(v));
	return buf;
}

uint64_t ModuleIdentity(const std::vector<std::string>& f) {
	std::vector<uint8_t> b;
	b.push_back(static_cast<uint8_t>(std::stoul(f[1])));          // u8 stage
	PutU64(b, std::stoull(f[2], nullptr, 16));                    // code_hash
	PutU64(b, f[3].empty() ? 0 : std::stoull(f[3], nullptr, 16)); // back_hash
	PutU32(b, static_cast<uint32_t>(std::stoul(f[4])));           // user_data_count
	PutU32(b, static_cast<uint32_t>(std::stoul(f[5])));           // push_data_cursor
	PutU32(b, 0);                                                 // specialization buffers
	PutU32(b, 0);                                                 // specialization images
	PutU32(b, 0);                                                 // specialization samplers
	const auto variant = Unhex(f[8]);                             // Raw(static_state)
	b.insert(b.end(), variant.begin(), variant.end());
	return XXH3_64bits(b.data(), b.size());
}

uint64_t PipelineIdentity(const std::vector<std::string>& f) {
	std::vector<uint8_t> b;
	// stages[4]: presence encoding from the TSV slot column value itself
	// is pre-expanded by the generator into stage0..3? No: f[16] holds
	// slot index or -1; expand here exactly like Rust/Python.
	const int slot = std::stoi(f[16]);
	for (int i = 0; i < 4; i++) PutU32(b, i == slot ? 0u : 0xFFFFFFFFu);
	b.push_back(static_cast<uint8_t>(std::stoul(f[6]))); // plain_pixel bool
	const auto pipeline = Unhex(f[9]);                   // Raw(&key{stage_ids=0})
	b.insert(b.end(), pipeline.begin(), pipeline.end());
	if (std::stoul(f[7]) != 0) b.insert(b.end(), {'p', 'r', 'l', 'i', 'b'});
	return XXH3_64bits(b.data(), b.size());
}

std::string CatalogKey(const std::vector<std::string>& f, const std::string& module_hex,
                       const std::string& pipeline_hex) {
	static constexpr char kDomain[] = "kyty-native-backend-shader-catalog-v1";
	std::vector<uint8_t> b(kDomain, kDomain + sizeof(kDomain)); // includes NUL
	const auto framed = [&b](const std::vector<uint8_t>& part) {
		PutU64(b, part.size());
		b.insert(b.end(), part.begin(), part.end());
	};
	framed(Unhex(f[10])); // scope
	framed(Unhex(f[11])); // float_modes
	framed(Unhex(f[12])); // device_digest
	framed(Unhex(f[13])); // compiler_stamp
	framed(std::vector<uint8_t>(module_hex.begin(), module_hex.end()));
	framed(std::vector<uint8_t>(pipeline_hex.begin(), pipeline_hex.end()));
	framed(Unhex(f[15])); // stage
	return Hex16(XXH3_64bits(b.data(), b.size()));
}

void SelfCheck() {
	struct Case {
		const char* data;
		size_t len;
		uint64_t want;
	};
	const Case cases[] = {
	    {"", 0, 0x2d06800538d394c2ULL}, {"abc", 3, 0x78af5f94892f3950ULL},
	    {"hello world", 11, 0xd447b1ea40e6988bULL},
	};
	for (const auto& c : cases) {
		if (XXH3_64bits(c.data, c.len) != c.want) {
			std::fprintf(stderr, "xxh3 self-check FAILED len=%zu\n", c.len);
			std::exit(1);
		}
	}
}

} // namespace

int main(int argc, char** argv) {
	if (argc != 2) {
		std::fprintf(stderr, "usage: xxh3_parity_vectors <vectors.tsv>\n");
		return 2;
	}
	SelfCheck();
	FILE* in = std::fopen(argv[1], "r");
	if (!in) {
		std::perror(argv[1]);
		return 2;
	}
	char* line = nullptr;
	size_t cap = 0;
	ssize_t n = 0;
	size_t idx = 0;
	while ((n = ::getline(&line, &cap, in)) >= 0) {
		while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = '\0';
		if (n == 0 || line[0] == '#' || std::strncmp(line, "idx\t", 4) == 0) continue;
		const auto f = Split(line);
		if (f.size() < 17) {
			std::fprintf(stderr, "bad TSV row %zu (%zu cols)\n", idx, f.size());
			return 2;
		}
		const std::string module_hex = Hex16(ModuleIdentity(f));
		const std::string pipeline_hex = Hex16(PipelineIdentity(f));
		const std::string catalog_hex = CatalogKey(f, module_hex, pipeline_hex);
		std::printf("%zu %s %s %s\n", idx, module_hex.c_str(), pipeline_hex.c_str(),
		            catalog_hex.c_str());
		idx++;
	}
	std::free(line);
	std::fclose(in);
	return 0;
}
