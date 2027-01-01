#include "archive.hpp"

#include <windows.h>

#include <lzma.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <boost/filesystem/path.hpp>

#include "winutil.hpp"

namespace fg {

namespace {

const std::uint64_t max_control_block = 512ull * 1024 * 1024;
const std::uint64_t max_descriptor_tail = 4096;

struct archive_handle {
	HANDLE h = INVALID_HANDLE_VALUE;
	~archive_handle() {
		if(h != INVALID_HANDLE_VALUE) {
			CloseHandle(h);
		}
	}
};

bool read_at(HANDLE h, std::uint64_t offset, std::uint64_t size, std::string & out, std::string & error) {
	out.assign(std::size_t(size), '\0');
	std::uint64_t done = 0;
	while(done < size) {
		LARGE_INTEGER li;
		li.QuadPart = LONGLONG(offset + done);
		if(!SetFilePointerEx(h, li, nullptr, FILE_BEGIN)) {
			error = "cannot seek archive: " + error_message(GetLastError());
			return false;
		}
		DWORD chunk = DWORD(std::min<std::uint64_t>(size - done, 1u << 30));
		DWORD got = 0;
		if(!ReadFile(h, &out[std::size_t(done)], chunk, &got, nullptr)) {
			error = "cannot read archive: " + error_message(GetLastError());
			return false;
		}
		if(got == 0) {
			error = "unexpected end of archive";
			return false;
		}
		done += got;
	}
	return true;
}

std::uint64_t parse_size_number(const std::string & text, bool & ok) {
	ok = false;
	std::size_t i = 0;
	while(i < text.size() && std::isdigit(static_cast<unsigned char>(text[i]))) i++;
	if(i == 0 || i == text.size()) return 0;
	std::string unit = to_lower(text.substr(i));
	std::uint64_t mul = 1;
	if(unit == "k" || unit == "kb") mul = 1024;
	else if(unit == "m" || unit == "mb") mul = 1024ull * 1024;
	else if(unit == "g" || unit == "gb") mul = 1024ull * 1024 * 1024;
	else return 0;
	std::uint64_t n = 0;
	for(std::size_t j = 0; j < i; j++) {
		if(n > (UINT64_MAX - 9) / 10) return 0;
		n = n * 10 + std::uint64_t(text[j] - '0');
	}
	if(n > UINT64_MAX / mul) return 0;
	ok = true;
	return n * mul;
}

bool parse_lzma_options(const std::string & method, lzma_options_lzma & options, std::string & error) {
	std::string name = method.substr(0, method.find(':'));
	if(to_lower(name) != "lzma") {
		error = "unsupported control-block method " + method;
		return false;
	}
	if(lzma_lzma_preset(&options, LZMA_PRESET_DEFAULT)) {
		error = "cannot initialize LZMA decoder";
		return false;
	}
	options.dict_size = 64u * 1024 * 1024;
	options.lc = 3;
	options.lp = 0;
	options.pb = 2;
	std::size_t pos = method.find(':');
	while(pos != std::string::npos) {
		std::size_t next = method.find(':', pos + 1);
		std::string token = to_lower(method.substr(pos + 1, next == std::string::npos ? std::string::npos : next - pos - 1));
		pos = next;
		if(token.empty()) continue;
		if(token.compare(0, 2, "lc") == 0 && token.size() > 2) {
			options.lc = std::uint32_t(std::strtoul(token.c_str() + 2, nullptr, 10));
		} else if(token.compare(0, 2, "lp") == 0 && token.size() > 2) {
			options.lp = std::uint32_t(std::strtoul(token.c_str() + 2, nullptr, 10));
		} else if(token.compare(0, 2, "pb") == 0 && token.size() > 2) {
			options.pb = std::uint32_t(std::strtoul(token.c_str() + 2, nullptr, 10));
		} else if(token[0] == 'd') {
			bool ok = false;
			std::uint64_t n = parse_size_number(token.substr(1), ok);
			if(ok) options.dict_size = std::uint32_t(std::min<std::uint64_t>(n, 1u << 30));
		} else if(token.find_first_not_of("0123456789") != std::string::npos) {
			bool ok = false;
			std::uint64_t n = parse_size_number(token, ok);
			if(ok) options.dict_size = std::uint32_t(std::min<std::uint64_t>(n, 1u << 30));
		}
	}
	if(options.lc + options.lp > 4 || options.lc > 4 || options.lp > 4 || options.pb > 4 || options.dict_size < 4096) {
		error = "invalid LZMA properties in " + method;
		return false;
	}
	return true;
}

bool decompress_block(const std::string & compressor, const std::string & input, std::uint64_t out_size,
                      std::string & output, std::string & error) {
	if(out_size > max_control_block) {
		error = "control block is too large";
		return false;
	}
	std::string method = to_lower(compressor.substr(0, compressor.find(':')));
	if(method == "storing") {
		if(input.size() < out_size) {
			error = "truncated stored control block";
			return false;
		}
		output.assign(input.data(), std::size_t(out_size));
		return true;
	}
	if(method != "lzma") {
		error = "unsupported control-block method " + compressor;
		return false;
	}
	lzma_options_lzma options;
	if(!parse_lzma_options(compressor, options, error)) return false;

	lzma_filter filters[2] = {
		{ LZMA_FILTER_LZMA1, &options },
		{ LZMA_VLI_UNKNOWN, nullptr },
	};
	lzma_stream stream = LZMA_STREAM_INIT;
	lzma_ret ret = lzma_raw_decoder(&stream, filters);
	if(ret != LZMA_OK) {
		error = "cannot initialize LZMA decoder";
		return false;
	}
	std::string buffer(std::size_t(out_size) + 1, '\0');
	stream.next_in = reinterpret_cast<const std::uint8_t *>(input.data());
	stream.avail_in = input.size();
	stream.next_out = reinterpret_cast<std::uint8_t *>(&buffer[0]);
	stream.avail_out = buffer.size();
	bool ok = false;
	for(int i = 0; i < 64; i++) {
		ret = lzma_code(&stream, LZMA_FINISH);
		if(ret == LZMA_STREAM_END) {
			ok = true;
			break;
		}
		if(ret == LZMA_OK && stream.avail_in == 0 && stream.total_out == out_size) {
			ok = true;
			break;
		}
		if(ret != LZMA_OK) break;
	}
	std::uint64_t produced = stream.total_out;
	lzma_end(&stream);
	if(!ok || produced != out_size) {
		error = "cannot decompress control block";
		return false;
	}
	output.assign(buffer.data(), std::size_t(out_size));
	return true;
}

bool read_block(HANDLE file, std::uint64_t pos, const arc_block_descriptor & block, std::string & data, std::string & error) {
	if(pos > UINT64_MAX - block.compsize) {
		error = "invalid FreeArc block position";
		return false;
	}
	std::string packed;
	if(!read_at(file, pos, block.compsize, packed, error)) return false;
	return decompress_block(block.compressor, packed, block.origsize, data, error);
}

} // namespace

bool list_free_arc(const fs::path & archive, std::vector<archive_entry> & entries, std::string & error) {
	archive_handle file;
	file.h = CreateFileW(archive.c_str(), GENERIC_READ,
	                     FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
	                     FILE_ATTRIBUTE_NORMAL, nullptr);
	if(file.h == INVALID_HANDLE_VALUE) {
		error = "cannot open archive: " + error_message(GetLastError());
		return false;
	}
	LARGE_INTEGER size_li;
	if(!GetFileSizeEx(file.h, &size_li) || size_li.QuadPart < 0) {
		error = "cannot get archive size: " + error_message(GetLastError());
		return false;
	}
	std::uint64_t file_size = std::uint64_t(size_li.QuadPart);
	std::uint64_t tail_size = std::min(file_size, max_descriptor_tail);
	if(tail_size < 4) {
		error = "archive is too small";
		return false;
	}
	std::string tail;
	if(!read_at(file.h, file_size - tail_size, tail_size, tail, error)) return false;
	std::size_t descriptor_in_tail = std::string::npos;
	for(std::size_t i = tail.size() - 4 + 1; i-- > 0;) {
		if(tail[i] == 'A' && tail[i + 1] == 'r' && tail[i + 2] == 'C' && tail[i + 3] == 1) {
			descriptor_in_tail = i;
			break;
		}
	}
	if(descriptor_in_tail == std::string::npos) {
		error = "not a FreeArc archive (footer magic missing)";
		return false;
	}
	std::uint64_t descriptor_pos = file_size - tail_size + descriptor_in_tail;
	if(tail.size() - descriptor_in_tail <= 4) {
		error = "truncated FreeArc footer descriptor";
		return false;
	}
	std::string descriptor_data = tail.substr(descriptor_in_tail, tail.size() - descriptor_in_tail - 4);
	arc_block_descriptor footer_descriptor;
	if(!parse_free_arc_local_descriptor(descriptor_data, footer_descriptor, error)) return false;
	if(footer_descriptor.compsize > descriptor_pos || footer_descriptor.origsize > max_control_block) {
		error = "invalid FreeArc footer descriptor";
		return false;
	}
	std::uint64_t footer_pos = descriptor_pos - footer_descriptor.compsize;
	std::string footer_data;
	if(!read_block(file.h, footer_pos, footer_descriptor, footer_data, error)) return false;

	std::vector<arc_block_descriptor> blocks;
	if(!parse_free_arc_footer(footer_data, blocks, error)) return false;
	const arc_block_descriptor * dir = nullptr;
	for(const arc_block_descriptor & block : blocks) {
		if(block.type == 3) {
			dir = &block;
			break;
		}
	}
	if(!dir) {
		error = "FreeArc footer has no directory block";
		return false;
	}
	if(dir->pos > footer_pos) {
		error = "invalid FreeArc directory block position";
		return false;
	}
	std::string dir_data;
	if(!read_block(file.h, footer_pos - dir->pos, *dir, dir_data, error)) return false;
	return parse_free_arc_directory(dir_data, entries, error);
}

} // namespace fg
