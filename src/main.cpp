// fitgirl-extractor: unpacks FitGirl repack .bin archives without running the Inno Setup installer.
//
//   1. optionally reuses installer files extracted from setup.exe via --cache-dir,
//   2. prepares FitGirl's tools (unarc.dll, CLS plugins, external compressors) and fixes known
//      incompatibilities,
//   3. unpacks selected archive members with unarc.dll in a worker process (worker.cpp),
//   4. copies installer extras only for full extraction. MD5 verification is disabled.
#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <iostream>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <boost/filesystem/directory.hpp>
#include <boost/filesystem/exception.hpp>
#include <boost/filesystem/operations.hpp>

#include "cli/extract.hpp"
#include "release.hpp"
#include "setup/version.hpp"
#include "util/console.hpp"
#include "util/log.hpp"
#include "util/windows.hpp" // renames main() to utf8_main(), called with UTF-8 arguments

#include "archive.hpp"
#include "core.hpp"
#include "winutil.hpp"
#include "worker.hpp"

namespace fg {

namespace {

const char work_dir_name[] = ".fgtmp";

void log(const std::string & message) {
	std::cout << "==> " << message << std::endl;
}

void warn(const std::string & message) {
	std::cout.flush();
	std::cerr << "WARNING: " << message << std::endl;
}

std::vector<fs::path> list_dir(const fs::path & dir, bool files) {
	std::vector<fs::path> entries;
	for(fs::directory_iterator it(dir), end; it != end; ++it) {
		if(files ? fs::is_regular_file(it->status()) : fs::is_directory(it->status())) {
			entries.push_back(it->path());
		}
	}
	return entries;
}

// Case-insensitive lookup of a file in a directory; empty path if missing.
fs::path find_file(const fs::path & dir, const std::string & name) {
	for(const fs::path & p : list_dir(dir, true)) {
		if(to_lower(p.filename().string()) == to_lower(name)) {
			return p;
		}
	}
	return fs::path();
}

std::string extension(const fs::path & p) {
	return to_lower(p.extension().string());
}

fs::path resolve_listed(const fs::path & list_file, const std::string & relative) {
	return (list_file.parent_path() / fs::path(relative)).lexically_normal().make_preferred();
}

// Absolute, without "." and ".." components, with backslashes.
fs::path full_path(const fs::path & p) {
	return fs::absolute(p).lexically_normal().make_preferred();
}

bool same_path(const fs::path & a, const fs::path & b) {
	return to_lower(win(a)) == to_lower(win(b));
}

void extract_setup(const fs::path & setup, const fs::path & out) {
	log("Unpacking installer files from " + setup.filename().string());
	::extract_options o;
	o.quiet = o.silent = true;
	o.extract = true;
	o.extract_temp = true;
	o.extract_unknown = true;
	o.preserve_file_times = true;
	o.gog_galaxy = false;
	o.codepage = 0;
	o.collisions = OverwriteCollisions;
	o.filenames.set_expand(true);
	o.filenames.set_lowercase(false);
	o.output_dir = out;
	try {
		process_file(setup, o);
	} catch(const setup::version_error &) {
		throw fatal_error(setup.filename().string() + " is not a supported Inno Setup installer (" + innosetup_versions + ")");
	} catch(const std::ios_base::failure & e) {
		throw fatal_error("cannot unpack " + setup.filename().string() + ": stream error: " + e.what());
	} catch(const std::runtime_error & e) {
		throw fatal_error("cannot unpack " + setup.filename().string() + ": " + e.what());
	}
	if(logger::total_errors) {
		throw fatal_error("innoextract reported errors while unpacking " + setup.filename().string());
	}
}

struct prepared_tools {
	fs::path dir;
	fs::path arc_ini;
};

// unarc.dll and FitGirl's tools need some adjustments because the installer script never runs.
prepared_tools prepare_tools(const fs::path & tools, const std::vector<std::pair<std::string, std::string>> & replacements) {
	if(!fs::is_directory(tools) || find_file(tools, "unarc.dll").empty()) {
		throw fatal_error("setup.exe does not contain unarc.dll; not a FreeArc-based FitGirl installer?");
	}
	std::vector<fs::path> files = list_dir(tools, true);

	// Inno Setup constants ({app}, {tmp}, {src}) in the .ini files, e.g. CLS.ini's temp paths.
	std::vector<std::string> changed;
	for(const fs::path & ini : files) {
		if(extension(ini) != ".ini") {
			continue;
		}
		std::string data = read_file(ini);
		std::string updated = replace_all(data, replacements);
		if(updated != data) {
			write_file(ini, updated);
			changed.push_back(ini.filename().string());
		}
	}
	if(!changed.empty()) {
		std::string names;
		for(const std::string & name : changed) {
			names += (names.empty() ? "" : ", ") + name;
		}
		log("Filled installer placeholders in " + names);
	}

	// A CLS-<name>.dll (loaded by unarc.dll) talks to its cls-<name>_x64/_x86.exe helper through named
	// file mappings. In Windows, creating objects in the "Global\" namespace requires administrator
	// privileges (SeCreateGlobalPrivilege), failing with ERROR_ACCESS_DENIED for standard users.
	// Wine also keeps "Global\" and local namespaces isolated. Blank "Global\" in both the DLL and
	// the helper so they communicate via the session namespace without requiring elevation.
	for(const fs::path & dll : files) {
		std::string name = cls_plugin_name(dll.filename().string());
		if(name.empty()) {
			continue;
		}
		std::string dll_data = read_file(dll);
		std::vector<std::size_t> dll_offsets = blank_global_namespace(dll_data);
		if(!dll_offsets.empty()) {
			write_file(dll, dll_data);
			for(std::size_t offset : dll_offsets) {
				char hex[32];
				std::snprintf(hex, sizeof(hex), "0x%zx", offset);
				log("Patched Global\\ namespace in " + dll.filename().string() + " at " + hex);
			}
		}
		for(const char * suffix : { "_x64.exe", "_x86.exe", ".exe" }) {
			fs::path helper = find_file(tools, "cls-" + name + suffix);
			if(helper.empty()) {
				continue;
			}
			std::string data = read_file(helper);
			std::vector<std::size_t> offsets = blank_global_namespace(data);
			if(!offsets.empty()) {
				write_file(helper, data);
				for(std::size_t offset : offsets) {
					char hex[32];
					std::snprintf(hex, sizeof(hex), "0x%zx", offset);
					log("Patched Global\\ namespace in " + helper.filename().string() + " at " + hex);
				}
			}
		}
	}

	prepared_tools result;
	result.dir = tools;
	// External compressor definitions. unarc.dll would look for them next to a hard-coded
	// c:\unarc.dll; its -cfg option points it at the installer's copy instead.
	result.arc_ini = find_file(tools, "arc.ini");
	if(result.arc_ini.empty()) {
		warn("installer has no arc.ini; external compressors will be unavailable");
	}
	return result;
}

struct archive_result {
	bool has_result = false;
	int code = 0;
	std::vector<std::string> errors;
	long long files = 0;
};

archive_result run_archive(const prepared_tools & tools, const std::string & command, const fs::path & archive,
                           const std::vector<std::string> & options, const std::vector<std::string> & members,
                           double timeout_hours, bool verbose,
                           const std::function<bool(const std::string &)> & wanted) {
	std::vector<std::string> args = { "--worker", win(tools.dir), command, win(archive) };
	args.insert(args.end(), options.begin(), options.end());
	if(!tools.arc_ini.empty()) {
		args.push_back("-cfg" + win(tools.arc_ini));
	}
	if(!members.empty()) {
		// unarc.dll accepts filenames as positional arguments after the archive name. It does
		// not expand @listfile syntax, so pass each selected member directly.
		args.push_back("--members");
		args.insert(args.end(), members.begin(), members.end());
	}

	archive_result r;
	bool tty = util::isatty(1) != 0;
	bool progress_shown = false;
	long long total_files = -1, orig_mb = -1, comp_mb = -1;
	auto end_progress = [&]() {
		if(progress_shown) {
			std::cout << '\n';
			progress_shown = false;
		}
	};
	auto on_line = [&](const std::string & raw) {
		worker_line line = parse_worker_line(raw);
		switch(line.kind) {
			case worker_line::file: {
				if(!wanted(line.text)) {
					break;
				}
				r.files++;
				if(verbose || !tty) {
					std::cout << "    " << line.text << std::endl;
				} else {
					std::string name = line.text.size() > 60 ? "..." + line.text.substr(line.text.size() - 57) : line.text;
					name.resize(60, ' ');
					std::cout << "\r    " << r.files << " files  " << name << std::flush;
					progress_shown = true;
				}
				break;
			}
			case worker_line::error: {
				end_progress();
				r.errors.push_back(clean_error(line.text));
				std::cout << "    ERROR: " << r.errors.back() << std::endl;
				break;
			}
			case worker_line::result: {
				r.has_result = true;
				r.code = line.code;
				break;
			}
			case worker_line::info: {
				// callback values: a count for total_files, megabytes for origsize/compsize
				if(line.text == "total_files") total_files = line.size;
				if(line.text == "origsize") orig_mb = line.size;
				if(line.text == "compsize") comp_mb = line.size;
				if(verbose) {
					end_progress();
					std::cout << "    | " << raw << std::endl;
				}
				break;
			}
			case worker_line::other: {
				if(verbose && !line.text.empty()) {
					end_progress();
					std::cout << "    | " << line.text << std::endl;
				}
				break;
			}
		}
	};

	double ms = timeout_hours * 3600.0 * 1000.0;
	unsigned long timeout_ms = ms >= 4294967294.0 ? 4294967294UL : static_cast<unsigned long>(ms);
	job_result job = run_in_job(self_exe(), args, timeout_ms, on_line);
	end_progress();
	if(job.timed_out) {
		r.errors.push_back("timed out after " + std::to_string(timeout_ms / 1000) + " s");
	}
	if(command == "l" && total_files >= 0) {
		std::cout << "    " << total_files << " files, " << orig_mb << " MB unpacked, " << comp_mb << " MB packed"
		          << std::endl;
	}
	return r;
}

std::size_t copy_tree(const fs::path & from, const fs::path & to) {
	if(!fs::is_directory(from)) {
		return 0;
	}
	std::size_t count = 0;
	for(fs::recursive_directory_iterator it(from), end; it != end; ++it) {
		fs::path target = to / fs::relative(it->path(), from);
		if(fs::is_directory(it->status())) {
			fs::create_directories(target);
		} else if(fs::is_regular_file(it->status())) {
			fs::create_directories(target.parent_path());
			fs::copy_file(it->path(), target, fs::copy_options::overwrite_existing);
			count++;
		}
	}
	return count;
}

std::string display_path(const fs::path & p, const fs::path & base) {
	std::string a = win(p), b = win(base) + "\\";
	return to_lower(a).compare(0, b.size(), to_lower(b)) == 0 ? a.substr(b.size()) : a;
}

// Removes only this invocation's work directory however run() ends.
struct scoped_remove {
	fs::path path;
	~scoped_remove() {
		boost::system::error_code ec;
		fs::remove_all(path, ec);
	}
};


std::string normalize_slash(std::string s) {
	std::replace(s.begin(), s.end(), '\\', '/');
	return s;
}

std::string base_name(const std::string & s) {
	std::size_t pos = s.find_last_of('/');
	return pos == std::string::npos ? s : s.substr(pos + 1);
}

bool member_selected(const std::string & full_name, const std::vector<std::string> & patterns) {
	std::string base = base_name(full_name);
	for(const std::string & raw : patterns) {
		std::string pattern = normalize_slash(raw);
		if(glob_match(pattern, full_name) || glob_match(pattern, base)) {
			return true;
		}
	}
	return false;
}

// Indexes regular files under dest as lower-case relative paths -> size. The work directory is skipped.
std::unordered_map<std::string, std::uint64_t> scan_destination(const fs::path & dest, const fs::path & work) {
	std::unordered_map<std::string, std::uint64_t> files;
	std::string work_key;
	if(!work.empty()) {
		std::string rel = normalize_slash(work.lexically_relative(dest).generic_string());
		if(!rel.empty() && rel.compare(0, 2, "..") != 0 && rel != ".") {
			work_key = to_lower(rel);
		}
	}
	boost::system::error_code ec;
	fs::recursive_directory_iterator it(dest, fs::directory_options::skip_permission_denied, ec), end;
	while(!ec && it != end) {
		const fs::directory_entry & entry = *it;
		boost::system::error_code st_ec;
		fs::file_status status = entry.symlink_status(st_ec);
		if(!st_ec && fs::is_regular_file(status)) {
			std::string key = to_lower(normalize_slash(entry.path().lexically_relative(dest).generic_string()));
			bool skip = !work_key.empty() &&
			            (key == work_key || (key.size() > work_key.size() && key.compare(0, work_key.size(), work_key) == 0 &&
			                                 key[work_key.size()] == '/'));
			if(!skip) {
				boost::system::error_code size_ec;
				std::uint64_t size = fs::file_size(entry.path(), size_ec);
				if(!size_ec) {
					files[key] = size;
				}
			}
		}
		it.increment(ec);
	}
	return files;
}

std::string cache_identity(const fs::path & pack, const fs::path & setup) {
	return win(pack) + "\n" + win(setup) + "\n" + std::to_string(fs::file_size(setup)) + "\n" +
	       std::to_string(fs::last_write_time(setup));
}

std::string cache_key(const std::string & identity) {
	std::uint64_t hash = 14695981039346656037ull;
	for(unsigned char c : identity) {
		hash ^= c;
		hash *= 1099511628211ull;
	}
	char result[32];
	std::snprintf(result, sizeof(result), "%016llx", static_cast<unsigned long long>(hash));
	return result;
}

fs::path ensure_cached_installer(const fs::path & pack, const fs::path & setup, const fs::path & cache_root) {
	const std::string identity = cache_identity(pack, setup);
	const fs::path entry = cache_root / "fitgirl-extractor" / cache_key(identity);
	const fs::path installer = entry / "installer";
	const fs::path ready = entry / "READY";
	bool valid = fs::is_regular_file(ready) && fs::is_directory(installer / "tmp") &&
	             !find_file(installer / "tmp", "unarc.dll").empty();
	if(valid) {
		try {
			valid = read_file(ready) == identity;
		} catch(...) {
			valid = false;
		}
	}
	if(valid) {
		log("Reusing cached installer tools from " + entry.string());
		return installer;
	}

	boost::system::error_code ec;
	fs::remove_all(entry, ec);
	fs::create_directories(entry);
	const fs::path staging = entry / "installer.staging";
	extract_setup(setup, staging);
	if(!fs::is_directory(staging / "tmp") || find_file(staging / "tmp", "unarc.dll").empty()) {
		throw fatal_error("setup.exe did not yield a usable FreeArc tool directory; cache was not saved");
	}
	fs::rename(staging, installer);
	write_file(ready, identity);
	log("Cached extracted installer tools in " + entry.string());
	return installer;
}

int run(const options & o) {
	fs::path pack = full_path(host_path(o.pack));
	if(!fs::is_directory(pack)) {
		throw fatal_error("pack directory " + pack.string() + " does not exist");
	}
	fs::path setup = find_file(pack, "setup.exe");
	if(setup.empty()) {
		throw fatal_error("no setup.exe in " + pack.string());
	}
	std::vector<std::string> bins;
	for(const fs::path & p : list_dir(pack, true)) {
		if(extension(p) == ".bin") {
			bins.push_back(p.filename().string());
		}
	}
	std::vector<std::string> archives = select_names(bins, o.only, o.exclude);
	if(archives.empty()) {
		throw fatal_error("no .bin archives selected in " + pack.string());
	}
	std::string names;
	for(const std::string & name : archives) {
		names += (names.empty() ? "" : ", ") + name;
	}
	log("Archives: " + names);
	std::string wine = wine_version();
	if(!wine.empty()) {
		log("Running under " + wine);
	}

	log("MD5 verification disabled: no .bin sidecar checks or extracted-file hash checks will be run.");

	std::vector<std::string> members = o.members;
	if(!o.members_from.empty()) {
		const fs::path list_path = full_path(host_path(o.members_from));
		std::vector<std::string> from_file = parse_member_list(read_file(list_path));
		members.insert(members.end(), from_file.begin(), from_file.end());
		if(from_file.empty()) {
			throw fatal_error("--members-from did not contain any filenames or patterns: " + list_path.string());
		}
	}

	fs::path dest;
	if(!o.list) {
		dest = full_path(host_path(o.dest));
		fs::create_directories(dest);
	}

	fs::path work;
	fs::path cached_installer;
	if(!o.cache_dir.empty()) {
		const fs::path cache_root = full_path(host_path(o.cache_dir));
		fs::create_directories(cache_root);
		cached_installer = ensure_cached_installer(pack, setup, cache_root);
		fs::path runs = cache_root / "fitgirl-extractor" / "runs";
		fs::create_directories(runs);
		work = runs / ("run-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetTickCount()));
	} else if(o.list) {
		work = fs::temp_directory_path() / ("fitgirl-extractor-" + std::to_string(GetCurrentProcessId()));
	} else {
		// Without --cache-dir, preserve the original per-destination temporary workspace.
		work = dest / work_dir_name;
	}
	scoped_remove cleanup{ work };
	boost::system::error_code work_ec;
	fs::remove_all(work, work_ec);
	fs::create_directories(work);

	fs::path installer = work / "setup";
	if(!cached_installer.empty()) {
		copy_tree(cached_installer, installer);
	} else {
		extract_setup(setup, installer);
	}
	fs::path temp = work / "tmp";
	fs::create_directories(temp);
	// CLS.ini uses {app} only for temp paths (TempPath, ldmfTempPath); pointing it at the game folder
	// itself breaks magic2l's temp handling, so it gets the temp folder.
	std::vector<std::pair<std::string, std::string>> replacements = {
		{ "{app}", win(temp) }, { "{src}", win(pack) }, { "{tmp}", win(installer / "tmp") },
	};
	prepared_tools tools = prepare_tools(installer / "tmp", replacements);

	if(!members.empty()) {
		for(const std::string & member : members) {
			if(member.empty() || member.find_first_of("\r\n") != std::string::npos) {
				throw fatal_error("member filters must be non-empty and cannot contain line breaks");
			}
		}
		log("Selecting " + std::to_string(members.size()) + " archive member(s)");
	}

	const bool skip_existing = !o.overwrite;
	std::unordered_map<std::string, std::uint64_t> existing;
	if(!o.list) {
		existing = scan_destination(dest, work);
		if(skip_existing) {
			log("Destination index: " + std::to_string(existing.size()) + " existing file(s) in memory");
		}
	}

	std::vector<std::string> failed;
	long long extracted_member_files = 0;
	long long existing_member_files = 0;
	const std::size_t max_member_args = 200;
	for(const std::string & name : archives) {
		fs::path archive = pack / name;
		archive_result r;
		if(o.list) {
			log("Listing " + name);
			r = run_archive(tools, "l", archive, {}, members, o.timeout_hours, o.verbose,
			                [](const std::string &) { return true; });
		} else {
			// Read the small FreeArc directory block without decoding game data.
			std::vector<archive_entry> entries;
			std::string list_error;
			const bool need_listing = skip_existing || !members.empty();
			const bool listed = need_listing && list_free_arc(archive, entries, list_error);
			if(need_listing && !listed) {
				warn(name + ": cannot read FreeArc directory (" + list_error + "); extracting without skip-existing");
			}
			const bool use_list = listed && !o.list;
			std::vector<std::string> pass_members;
			std::vector<archive_entry> missing_entries;
			std::vector<std::string> selected_entries;
			std::unordered_set<std::string> wanted_full, wanted_base;
			long long skipped_existing = 0;
			bool use_skip_option = false;

			if(use_list) {
				for(const archive_entry & entry : entries) {
					if(entry.is_dir) {
						continue;
					}
					std::string full = normalize_slash(entry.name);
					std::string base = base_name(full);
					if(!members.empty() && !member_selected(full, members)) {
						continue;
					}
					selected_entries.push_back(full);
					if(skip_existing) {
						auto found = existing.find(to_lower(full));
						if(found != existing.end() && found->second == entry.size) {
							skipped_existing++;
							continue;
						}
					}
					missing_entries.push_back(entry);
					wanted_full.insert(to_lower(full));
					wanted_base.insert(to_lower(base));
				}
				if(skipped_existing > 0 && !selected_entries.empty()) {
					log(name + ": " + std::to_string(skipped_existing) + " selected file(s) already exist with the correct size");
				}
				if(!members.empty() && selected_entries.empty()) {
					log(name + ": no requested members found; skipping this archive.");
					continue;
				}
				if(skip_existing && missing_entries.empty()) {
					log(name + ": all selected files already exist; skipped (" + std::to_string(skipped_existing) + " files).");
					if(!members.empty()) {
						existing_member_files += skipped_existing;
					}
					continue;
				}
				if(missing_entries.size() <= max_member_args) {
					std::unordered_set<std::string> seen_names;
					for(const archive_entry & entry : missing_entries) {
						std::string base = base_name(normalize_slash(entry.name));
						if(seen_names.insert(to_lower(base)).second) {
							pass_members.push_back(base);
						}
					}
				} else {
					// Too many names for one worker command: remove wrong-size files and let
					// unarc.dll skip all remaining existing files with -o- in one pass.
					for(const archive_entry & entry : missing_entries) {
						std::string full = normalize_slash(entry.name);
						auto found = existing.find(to_lower(full));
						if(found != existing.end() && found->second != entry.size) {
							fs::path path = dest / fs::path(full);
							boost::system::error_code rm_ec;
							fs::remove(path, rm_ec);
							if(rm_ec) {
								throw fatal_error("cannot remove incomplete file " + path.string() + ": " + rm_ec.message());
							}
							existing.erase(found);
						}
					}
					use_skip_option = true;
				}
				log(name + ": extracting " + std::to_string(missing_entries.size()) + " missing/wrong-size file(s)");
			} else if(!members.empty()) {
				pass_members = members;
			}
			if(!use_list && members.empty() && skip_existing) {
				log(name + ": extracting without directory filtering");
			}

			log("Unpacking " + name);
			fs::create_directories(temp);
			DWORD started = GetTickCount();
			std::vector<std::string> x_options = { use_skip_option ? "-o-" : "-o+", "-dp" + win(dest), "-w" + win(temp) };
			auto wanted = [&](const std::string & callback_name) {
				if(!use_list) {
					if(members.empty()) {
						return true;
					}
					return member_selected(normalize_slash(callback_name), members);
				}
				std::string normalized = normalize_slash(callback_name);
				if(wanted_full.find(to_lower(normalized)) != wanted_full.end()) {
					return true;
				}
				return wanted_base.find(to_lower(base_name(normalized))) != wanted_base.end();
			};
			r = run_archive(tools, "x", archive, x_options, pass_members, o.timeout_hours, o.verbose, wanted);
			if(!members.empty() && r.has_result && r.code == 0 && r.files == 0) {
				log(name + ": no requested members found; skipping this archive.");
				continue;
			}
			if(r.has_result && r.code == 0) {
				extracted_member_files += r.files;
				if(use_list) {
					for(const archive_entry & entry : missing_entries) {
						existing[to_lower(normalize_slash(entry.name))] = entry.size;
					}
				} else {
					existing = scan_destination(dest, work);
				}
				std::string message = name + ": " + std::to_string(r.files) + " files in " +
				                      std::to_string((GetTickCount() - started) / 1000) + " s";
				if(skipped_existing > 0) {
					message += ", " + std::to_string(skipped_existing) + " existing skipped";
				}
				log(message);
			}
		}
		if(!r.has_result || r.code != 0) {
			failed.push_back(name);
			std::string reason;
			for(const std::string & e : r.errors) {
				reason += (reason.empty() ? ": " : "; ") + e;
			}
			warn(name + " failed (result " + (r.has_result ? std::to_string(r.code) : std::string("none")) + ")" + reason);
		}
	}

	if(o.list) {
		return failed.empty() ? 0 : 1;
	}
	if(!members.empty() && extracted_member_files == 0 && existing_member_files == 0 && failed.empty()) {
		throw fatal_error("none of the requested members matched the selected archive files");
	}

	std::size_t copied = 0;
	if(members.empty()) {
		copied = copy_tree(installer / "app", dest);
		if(copied) {
			log("Copied " + std::to_string(copied) + " installer files (e.g. _Redist) to " + dest.string());
		}
	} else {
		log("Partial member extraction: skipped installer extras and whole-game MD5 verification.");
	}

	if(!failed.empty()) {
		std::string list;
		for(const std::string & name : failed) {
			list += (list.empty() ? "" : ", ") + name;
		}
		std::cout << "\nFAILED: " << list << " (rerun with -v for details)" << std::endl;
		return 1;
	}
	std::cout << "\nDone: " << dest.string() << " (MD5 checks disabled)" << std::endl;
	return 0;
}
}

} // namespace

} // namespace fg

int main(int argc, char * argv[]) {
	if(argc >= 2 && std::strcmp(argv[1], "--worker") == 0) {
		return fg::worker_main(argc, argv);
	}

	color::init(color::disable, color::disable);
	fg::options o;
	try {
		o = fg::parse_args(std::vector<std::string>(argv + 1, argv + argc));
	} catch(const fg::usage_error & e) {
		std::cerr << "error: " << e.what() << "\n\n" << fg::usage_text;
		return 2;
	}
	if(o.help) {
		std::cout << fg::usage_text;
		return 0;
	}
	if(o.show_version) {
		std::cout << "fitgirl-extractor " << fg::version << " (with " << innoextract_name << ' ' << innoextract_version
		          << ")\n";
		return 0;
	}

	try {
		return fg::run(o);
	} catch(const fg::fatal_error & e) {
		std::cout.flush();
		std::cerr << "ERROR: " << e.what() << std::endl;
	} catch(const boost::filesystem::filesystem_error & e) {
		std::cout.flush();
		std::cerr << "ERROR: " << e.what() << std::endl;
	} catch(const std::exception & e) {
		std::cout.flush();
		std::cerr << "ERROR: " << e.what() << std::endl;
	}
	return 2;
}
