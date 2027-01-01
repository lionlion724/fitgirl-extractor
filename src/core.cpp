#include "core.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace fg {

#ifndef FITGIRL_VERSION
#error "FITGIRL_VERSION must be defined by the build (see build.zig.zon)"
#endif

const char version[] = FITGIRL_VERSION;

const char usage_text[] =
	"Usage: fitgirl-extractor.exe [options] PACK_DIR\n"
	"\n"
	"Unpacks a FitGirl repack (setup.exe + fg-*.bin) without running its installer.\n"
	"PACK_DIR is the folder with setup.exe, the .bin files and (optionally) MD5\\.\n"
	"\n"
	"Options:\n"
	"  -d, --dest DIR      where to unpack the game (required unless --list)\n"
	"      --list          only list archive contents\n"
	"      --only GLOB     unpack only matching .bin files (repeatable)\n"
	"      --exclude GLOB  skip matching .bin files (repeatable), e.g. 'fg-selective-*'\n"
	"      --member GLOB   extract matching archive member(s), repeatable\n"
	"      --members-from FILE  read member patterns from a UTF-8 text file\n"
	"      --cache-dir DIR cache extracted installer tools and keep codec scratch here\n"
	"      --skip-bin-check  don't check the .bin files against MD5\\*.md5 first\n"
	"      --skip-verify   don't verify unpacked files against _Redist\\*.md5\n"
	"      --skip-existing extract only files missing from --dest or with a wrong size (default)\n"
	"      --overwrite     extract every selected file even when it already exists\n"
	"      --timeout HOURS per-archive timeout (default 6)\n"
	"  -v, --verbose       print every file and the worker's raw output\n"
	"  -h, --help          show this help\n"
	"      --version       show the version\n"
	"\n"
	"Under Wine, paths may be given as Unix paths (e.g. ~/Downloads/Game).\n"
	"Exit code: 0 if every archive unpacked and every listed file matched its MD5,\n"
	"1 if an archive failed or verification found problems, 2 on other errors.\n";

namespace {

bool take_value(const std::vector<std::string> & args, std::size_t & i, const std::string & name,
                std::string & value) {
	const std::string & arg = args[i];
	if(arg == name) {
		if(i + 1 >= args.size()) {
			throw usage_error("option " + name + " needs a value");
		}
		value = args[++i];
		return true;
	}
	if(name.size() > 2 && arg.compare(0, name.size() + 1, name + "=") == 0) {
		value = arg.substr(name.size() + 1);
		return true;
	}
	return false;
}

int lower(char c) {
	return std::tolower(static_cast<unsigned char>(c));
}

bool is_digit(char c) {
	return c >= '0' && c <= '9';
}

} // namespace

options parse_args(const std::vector<std::string> & args) {
	options o;
	bool positional_only = false;
	for(std::size_t i = 0; i < args.size(); i++) {
		const std::string & arg = args[i];
		std::string value;
		if(positional_only || arg.empty() || arg[0] != '-' || arg == "-") {
			if(!o.pack.empty()) {
				throw usage_error("only one pack directory can be given (got '" + o.pack + "' and '" + arg + "')");
			}
			o.pack = arg;
		} else if(arg == "--") {
			positional_only = true;
		} else if(take_value(args, i, "-d", value) || take_value(args, i, "--dest", value)) {
			o.dest = value;
		} else if(take_value(args, i, "--only", value)) {
			o.only.push_back(value);
		} else if(take_value(args, i, "--exclude", value)) {
			o.exclude.push_back(value);
		} else if(take_value(args, i, "--member", value)) {
			if(value.empty()) throw usage_error("--member needs a non-empty filename or pattern");
			o.members.push_back(value);
		} else if(take_value(args, i, "--members-from", value)) {
			if(value.empty()) throw usage_error("--members-from needs a file path");
			if(!o.members_from.empty()) throw usage_error("--members-from may only be specified once");
			o.members_from = value;
		} else if(take_value(args, i, "--cache-dir", value)) {
			if(value.empty()) throw usage_error("--cache-dir needs a directory path");
			o.cache_dir = value;
		} else if(take_value(args, i, "--timeout", value)) {
			char * end = nullptr;
			o.timeout_hours = std::strtod(value.c_str(), &end);
			if(value.empty() || *end != '\0' || !(o.timeout_hours > 0)) {
				throw usage_error("--timeout needs a positive number of hours");
			}
		} else if(arg == "--list") {
			o.list = true;
		} else if(arg == "--skip-bin-check") {
			o.skip_bin_check = true;
		} else if(arg == "--skip-verify") {
			o.skip_verify = true;
		} else if(arg == "--skip-existing") {
			o.overwrite = false;
		} else if(arg == "--overwrite") {
			o.overwrite = true;
		} else if(arg == "-v" || arg == "--verbose") {
			o.verbose = true;
		} else if(arg == "-h" || arg == "--help" || arg == "/?") {
			o.help = true;
		} else if(arg == "--version") {
			o.show_version = true;
		} else {
			throw usage_error("unknown option " + arg);
		}
	}
	if(o.help || o.show_version) {
		return o;
	}
	if(o.pack.empty()) {
		throw usage_error("no pack directory given");
	}
	if(!o.list && o.dest.empty()) {
		throw usage_error("--dest is required (or use --list)");
	}
	return o;
}

std::string to_lower(std::string s) {
	for(char & c : s) {
		c = char(lower(c));
	}
	return s;
}

bool natural_less(const std::string & a, const std::string & b) {
	std::size_t i = 0, j = 0;
	while(i < a.size() && j < b.size()) {
		if(is_digit(a[i]) && is_digit(b[j])) {
			std::size_t i_end = i, j_end = j;
			while(i_end < a.size() && is_digit(a[i_end])) i_end++;
			while(j_end < b.size() && is_digit(b[j_end])) j_end++;
			// compare numerically without overflow: skip leading zeros, then by length, then digits
			std::size_t i_nz = i, j_nz = j;
			while(i_nz + 1 < i_end && a[i_nz] == '0') i_nz++;
			while(j_nz + 1 < j_end && b[j_nz] == '0') j_nz++;
			std::size_t la = i_end - i_nz, lb = j_end - j_nz;
			if(la != lb) {
				return la < lb;
			}
			int c = a.compare(i_nz, la, b, j_nz, lb);
			if(c != 0) {
				return c < 0;
			}
			i = i_end, j = j_end;
		} else {
			int ca = lower(a[i]), cb = lower(b[j]);
			if(ca != cb) {
				return ca < cb;
			}
			i++, j++;
		}
	}
	if((a.size() - i) != (b.size() - j)) {
		return (a.size() - i) < (b.size() - j);
	}
	return a < b;
}

namespace {

// Matches one pattern element at pattern[p] ('?', a [class] or a literal) against c.
// Sets `next` to the index after the element.
bool match_element(const std::string & pattern, std::size_t p, char c, std::size_t & next) {
	if(pattern[p] == '?') {
		next = p + 1;
		return true;
	}
	if(pattern[p] == '[') {
		std::size_t i = p + 1;
		bool negate = i < pattern.size() && (pattern[i] == '!' || pattern[i] == '^');
		if(negate) {
			i++;
		}
		bool matched = false;
		bool first = true;
		for(; i < pattern.size() && (first || pattern[i] != ']'); i++, first = false) {
			if(i + 2 < pattern.size() && pattern[i + 1] == '-' && pattern[i + 2] != ']') {
				matched = matched || (lower(c) >= lower(pattern[i]) && lower(c) <= lower(pattern[i + 2]));
				i += 2;
			} else {
				matched = matched || lower(c) == lower(pattern[i]);
			}
		}
		if(i < pattern.size()) { // found the closing ']'
			next = i + 1;
			return matched != negate;
		}
		// no closing ']': treat '[' literally
	}
	next = p + 1;
	return lower(pattern[p]) == lower(c);
}

} // namespace

bool glob_match(const std::string & pattern, const std::string & name) {
	std::size_t p = 0, n = 0, star = std::string::npos, mark = 0;
	while(n < name.size()) {
		std::size_t next;
		if(p < pattern.size() && pattern[p] == '*') {
			star = p++, mark = n;
		} else if(p < pattern.size() && match_element(pattern, p, name[n], next)) {
			p = next, n++;
		} else if(star != std::string::npos) {
			p = star + 1, n = ++mark;
		} else {
			return false;
		}
	}
	while(p < pattern.size() && pattern[p] == '*') {
		p++;
	}
	return p == pattern.size();
}

std::vector<std::string> select_names(std::vector<std::string> names, const std::vector<std::string> & only,
                                      const std::vector<std::string> & exclude) {
	auto matches_any = [](const std::vector<std::string> & patterns, const std::string & name) {
		return std::any_of(patterns.begin(), patterns.end(),
		                   [&](const std::string & pattern) { return glob_match(pattern, name); });
	};
	std::vector<std::string> selected;
	for(const std::string & name : names) {
		if((only.empty() || matches_any(only, name)) && !matches_any(exclude, name)) {
			selected.push_back(name);
		}
	}
	std::sort(selected.begin(), selected.end(), natural_less);
	return selected;
}

std::vector<md5_entry> parse_md5_list(const std::string & contents) {
	std::vector<md5_entry> entries;
	std::size_t pos = 0;
	while(pos < contents.size()) {
		std::size_t end = contents.find('\n', pos);
		if(end == std::string::npos) {
			end = contents.size();
		}
		std::string line = contents.substr(pos, end - pos);
		pos = end + 1;
		std::size_t first = line.find_first_not_of(" \t\r");
		if(first == std::string::npos || line[first] == ';') {
			continue;
		}
		line = line.substr(first, line.find_last_not_of(" \t\r") - first + 1);
		std::size_t space = line.find_first_of(" \t");
		if(space != 32 || line.find_first_not_of("0123456789abcdefABCDEF") < 32) {
			continue;
		}
		std::size_t name_start = line.find_first_not_of(" \t", space);
		if(name_start == std::string::npos) {
			continue;
		}
		std::string path = line.substr(name_start);
		if(!path.empty() && path[0] == '*') {
			path.erase(0, 1);
		}
		std::replace(path.begin(), path.end(), '\\', '/');
		if(path.empty()) {
			continue;
		}
		entries.push_back(md5_entry{ to_lower(line.substr(0, 32)), path });
	}
	return entries;
}

std::vector<std::string> parse_member_list(const std::string & contents) {
	std::vector<std::string> members;
	std::size_t pos = 0;
	while(pos < contents.size()) {
		std::size_t end = contents.find('\n', pos);
		if(end == std::string::npos) end = contents.size();
		std::string line = contents.substr(pos, end - pos);
		pos = end + 1;
		std::size_t first = line.find_first_not_of(" \t\r");
		if(first == std::string::npos) continue;
		std::size_t last = line.find_last_not_of(" \t\r");
		line = line.substr(first, last - first + 1);
		if(line.empty() || line[0] == '#') continue;
		members.push_back(line);
	}
	return members;
}


namespace {

struct arc_reader {
	const std::string & data;
	std::size_t pos = 0;
	explicit arc_reader(const std::string & d) : data(d) { }

	bool need(std::size_t n) const {
		return n <= data.size() - pos;
	}
	bool u32(std::uint32_t & out) {
		if(!need(4)) return false;
		const unsigned char * p = reinterpret_cast<const unsigned char *>(data.data()) + pos;
		out = std::uint32_t(p[0]) | std::uint32_t(p[1]) << 8 | std::uint32_t(p[2]) << 16 | std::uint32_t(p[3]) << 24;
		pos += 4;
		return true;
	}
	bool varint(std::uint64_t & out) {
		if(!need(1)) return false;
		std::uint8_t b0 = static_cast<std::uint8_t>(data[pos]);
		auto read_le = [&](std::size_t n) {
			std::uint64_t v = 0;
			for(std::size_t i = 0; i < n; i++) {
				v |= std::uint64_t(static_cast<unsigned char>(data[pos + i])) << (8 * i);
			}
			return v;
		};
		if((b0 & 1) == 0) { pos += 1; out = b0 >> 1; return true; }
		if((b0 & 3) == 1) { if(!need(2)) return false; out = read_le(2) >> 2; pos += 2; return true; }
		if((b0 & 7) == 3) { if(!need(3)) return false; out = read_le(3) >> 3; pos += 3; return true; }
		if((b0 & 15) == 7) { if(!need(4)) return false; out = read_le(4) >> 4; pos += 4; return true; }
		if((b0 & 31) == 15) { if(!need(5)) return false; out = read_le(5) >> 5; pos += 5; return true; }
		if((b0 & 63) == 31) { if(!need(6)) return false; out = read_le(6) >> 6; pos += 6; return true; }
		if((b0 & 127) == 63) { if(!need(7)) return false; out = read_le(7) >> 7; pos += 7; return true; }
		if(b0 == 127) { if(!need(8)) return false; out = read_le(8) >> 8; pos += 8; return true; }
		if(!need(9)) return false;
		pos += 1;
		out = 0;
		for(std::size_t i = 0; i < 8; i++) {
			out |= std::uint64_t(static_cast<unsigned char>(data[pos + i])) << (8 * i);
		}
		pos += 8;
		return true;
	}
	bool cstr(std::string & out) {
		std::size_t end = data.find('\0', pos);
		if(end == std::string::npos) return false;
		out.assign(data.data() + pos, end - pos);
		pos = end + 1;
		return true;
	}
};

bool read_descriptor(arc_reader & r, arc_block_descriptor & block, std::string & error) {
	std::uint64_t v = 0;
	if(!r.varint(v)) { error = "truncated block descriptor"; return false; }
	block.type = int(v);
	if(!r.cstr(block.compressor)) { error = "missing block compressor"; return false; }
	if(!r.varint(block.pos) || !r.varint(block.origsize) || !r.varint(block.compsize)) {
		error = "truncated block descriptor";
		return false;
	}
	std::uint32_t crc = 0;
	if(!r.u32(crc)) { error = "truncated block CRC"; return false; }
	return true;
}

void normalize_path(std::string & s) {
	for(char & c : s) {
		if(c == '\\') c = '/';
	}
}

} // namespace

bool parse_free_arc_local_descriptor(const std::string & data, arc_block_descriptor & block, std::string & error) {
	if(data.size() < 4 || data.compare(0, 4, "ArC\1", 4) != 0) {
		error = "missing FreeArc descriptor magic";
		return false;
	}
	arc_reader r(data);
	r.pos = 4;
	std::uint64_t type = 0;
	if(!r.varint(type)) { error = "truncated local descriptor"; return false; }
	block.type = int(type);
	block.pos = 0;
	if(!r.cstr(block.compressor) || !r.varint(block.origsize) || !r.varint(block.compsize)) {
		error = "truncated local descriptor";
		return false;
	}
	std::uint32_t crc = 0;
	if(!r.u32(crc)) { error = "truncated local descriptor CRC"; return false; }
	return true;
}

bool parse_free_arc_footer(const std::string & data, std::vector<arc_block_descriptor> & blocks, std::string & error) {
	arc_reader r(data);
	std::uint64_t count = 0;
	if(!r.varint(count) || count == 0 || count > 1048576) {
		error = "bad FreeArc footer block count";
		return false;
	}
	blocks.clear();
	blocks.reserve(std::size_t(count));
	for(std::uint64_t i = 0; i < count; i++) {
		arc_block_descriptor block;
		if(!read_descriptor(r, block, error)) return false;
		blocks.push_back(block);
	}
	return true;
}

bool parse_free_arc_directory(const std::string & data, std::vector<archive_entry> & entries, std::string & error) {
	arc_reader r(data);
	std::uint64_t num_blocks = 0;
	if(!r.varint(num_blocks) || num_blocks == 0 || num_blocks > 1048576) {
		error = "bad FreeArc directory block count";
		return false;
	}
	std::vector<std::uint64_t> files_per_block;
	files_per_block.resize(std::size_t(num_blocks));
	std::uint64_t total_files = 0;
	for(std::uint64_t & n : files_per_block) {
		if(!r.varint(n) || n > 10000000) { error = "bad FreeArc block file count"; return false; }
		total_files += n;
		if(total_files > 10000000) { error = "too many FreeArc directory entries"; return false; }
	}
	std::string skip;
	for(std::uint64_t i = 0; i < num_blocks; i++) if(!r.cstr(skip)) { error = "bad FreeArc data block method"; return false; }
	std::uint64_t v = 0;
	for(std::uint64_t i = 0; i < num_blocks; i++) if(!r.varint(v)) { error = "bad FreeArc data block offset"; return false; }
	for(std::uint64_t i = 0; i < num_blocks; i++) if(!r.varint(v)) { error = "bad FreeArc data block size"; return false; }

	std::uint64_t num_dirs = 0;
	if(!r.varint(num_dirs) || num_dirs > 4194304) { error = "bad FreeArc directory count"; return false; }
	std::vector<std::string> dirs;
	dirs.resize(std::size_t(num_dirs));
	for(std::string & d : dirs) {
		if(!r.cstr(d)) { error = "bad FreeArc directory name"; return false; }
		normalize_path(d);
	}
	std::vector<std::string> names;
	names.resize(std::size_t(total_files));
	for(std::string & n : names) if(!r.cstr(n)) { error = "bad FreeArc file name"; return false; }
	std::vector<std::uint64_t> dir_numbers;
	dir_numbers.resize(std::size_t(total_files));
	for(std::uint64_t & n : dir_numbers) {
		if(!r.varint(n) || n >= num_dirs) { error = "bad FreeArc directory index"; return false; }
	}
	std::vector<std::uint64_t> sizes;
	sizes.resize(std::size_t(total_files));
	for(std::uint64_t & n : sizes) if(!r.varint(n)) { error = "bad FreeArc file size"; return false; }
	// times (4 bytes), is-directory flags (1 byte), CRCs (4 bytes)
	std::uint64_t remaining = r.data.size() - r.pos;
	if(total_files > remaining / 9) { error = "truncated FreeArc file metadata"; return false; }
	std::size_t flags_pos = r.pos + std::size_t(total_files) * 4;
	std::size_t crc_pos = flags_pos + std::size_t(total_files);
	r.pos = crc_pos + std::size_t(total_files) * 4;

	entries.clear();
	entries.reserve(std::size_t(total_files));
	for(std::uint64_t i = 0; i < total_files; i++) {
		archive_entry e;
		std::string base = names[std::size_t(i)];
		normalize_path(base);
		const std::string & dir = dirs[std::size_t(dir_numbers[std::size_t(i)])];
		e.name = dir.empty() ? base : dir + "/" + base;
		e.size = sizes[std::size_t(i)];
		e.is_dir = static_cast<unsigned char>(r.data[flags_pos + std::size_t(i)]) != 0;
		entries.push_back(e);
	}
	return true;
}

std::string replace_all(std::string data, const std::vector<std::pair<std::string, std::string>> & replacements) {
	for(const auto & r : replacements) {
		if(r.first.empty()) {
			continue;
		}
		std::size_t pos = 0;
		while((pos = data.find(r.first, pos)) != std::string::npos) {
			data.replace(pos, r.first.size(), r.second);
			pos += r.second.size();
		}
	}
	return data;
}

std::string cls_plugin_name(const std::string & filename) {
	std::string name = to_lower(filename);
	const std::string prefix = "cls-", suffix = ".dll";
	if(name.size() <= prefix.size() + suffix.size() || name.compare(0, prefix.size(), prefix) != 0
	   || name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0) {
		return std::string();
	}
	return name.substr(prefix.size(), name.size() - prefix.size() - suffix.size());
}

static const char global_ns[] = "Global\\";

bool contains_global_namespace(const std::string & data) {
	return data.find(global_ns) != std::string::npos;
}

std::vector<std::size_t> blank_global_namespace(std::string & data) {
	const std::string needle = std::string(1, '\0') + global_ns + std::string(1, '\0');
	std::vector<std::size_t> patched;
	std::size_t pos = 0;
	while((pos = data.find(needle, pos)) != std::string::npos) {
		data[pos + 1] = '\0';
		patched.push_back(pos + 1);
		pos += needle.size() - 1;
	}
	return patched;
}

bool pe_is_large_address_aware(const std::string & image) {
	auto u32 = [&](std::size_t off) {
		const unsigned char * p = reinterpret_cast<const unsigned char *>(image.data()) + off;
		return std::uint32_t(p[0]) | std::uint32_t(p[1]) << 8 | std::uint32_t(p[2]) << 16 | std::uint32_t(p[3]) << 24;
	};
	if(image.size() < 0x40 || image.compare(0, 2, "MZ") != 0) {
		throw std::runtime_error("not a PE file");
	}
	std::size_t pe = u32(0x3c);
	if(pe > image.size() || image.size() - pe < 24 || image.compare(pe, 4, std::string("PE\0\0", 4)) != 0) {
		throw std::runtime_error("not a PE file");
	}
	unsigned characteristics = unsigned(static_cast<unsigned char>(image[pe + 22]))
	                           | unsigned(static_cast<unsigned char>(image[pe + 23])) << 8;
	return (characteristics & 0x20) != 0;
}

worker_line parse_worker_line(const std::string & raw) {
	std::string line = raw;
	while(!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
		line.pop_back();
	}
	worker_line w;
	w.text = line;
	auto field = [&](std::size_t & pos) {
		std::size_t end = line.find(' ', pos);
		std::string f = line.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
		pos = (end == std::string::npos) ? line.size() : end + 1;
		return f;
	};
	auto number = [](const std::string & s, long long & out) {
		char * end = nullptr;
		out = std::strtoll(s.c_str(), &end, 10);
		return !s.empty() && *end == '\0';
	};
	std::size_t pos = 0;
	std::string tag = field(pos);
	if(tag == "FILE") {
		std::string size = field(pos);
		if(number(size, w.size)) {
			w.kind = worker_line::file;
			w.text = line.substr(pos);
		}
	} else if(tag == "ERROR") {
		w.kind = worker_line::error;
		w.text = line.substr(pos);
	} else if(tag == "INFO") {
		std::string what = field(pos), a = field(pos), b = field(pos);
		if(!what.empty() && number(a, w.size) && number(b, w.value2)) {
			w.kind = worker_line::info;
			w.text = what;
		}
	} else if(tag == "RESULT") {
		long long code;
		if(number(line.substr(pos), code)) {
			w.kind = worker_line::result;
			w.code = int(code);
		}
	}
	return w;
}

std::string clean_error(const std::string & message) {
	std::string m = message;
	while(m.compare(0, 6, "ERROR:") == 0) {
		m.erase(0, m.find_first_not_of(' ', 6) == std::string::npos ? m.size() : m.find_first_not_of(' ', 6));
	}
	return m;
}

std::string quote_arg(const std::string & arg) {
	if(!arg.empty() && arg.find_first_of(" \t\n\v\"") == std::string::npos) {
		return arg;
	}
	std::string out = "\"";
	std::size_t backslashes = 0;
	for(char c : arg) {
		if(c == '\\') {
			backslashes++;
			continue;
		}
		// backslashes are literal unless they precede a quote
		out.append(c == '"' ? backslashes * 2 + 1 : backslashes, '\\');
		backslashes = 0;
		out += c;
	}
	out.append(backslashes * 2, '\\');
	out += '"';
	return out;
}

} // namespace fg
