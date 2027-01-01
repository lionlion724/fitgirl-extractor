// Worker mode: loads FitGirl's unarc.dll and calls FreeArcExtract() for one archive.
//
// Runs in a separate process (started by the orchestrator inside a job object) because unarc.dll
// and its CLS helpers can hang or deadlock at exit, and because a timeout must be able to kill
// everything. Output is a line protocol on stdout (see core.hpp: worker_line):
//   FILE <size> <name> / ERROR <message> / INFO <what> <a> <b> <str> / RESULT <code>
#include "worker.hpp"

#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <string>
#include <vector>

#include "winutil.hpp"

namespace fg {

namespace {

typedef int(__stdcall * callback_t)(char * what, int int1, int int2, char * str);
typedef int(__cdecl * FreeArcExtract_t)(callback_t callback, ...);

const int max_unarc_args = 256;

// Private duplicate of the stdout handle. unarc.dll closes the original standard handle while
// cleaning up after external tools; Wine then reuses the handle value for the next file it
// creates, so output written to the standard handle would end up inside extracted game files.
HANDLE out = INVALID_HANDLE_VALUE;

void emit(const std::string & line) {
	std::string data = line + "\n";
	DWORD written;
	WriteFile(out, data.data(), DWORD(data.size()), &written, nullptr);
}

std::string format(const char * fmt, ...) {
	char buffer[2048];
	va_list ap;
	va_start(ap, fmt);
	int n = std::vsnprintf(buffer, sizeof(buffer), fmt, ap);
	va_end(ap);
	return std::string(buffer, n < 0 ? 0 : (n >= int(sizeof(buffer)) ? sizeof(buffer) - 1 : std::size_t(n)));
}

std::string text(const char * ansi) {
	if(!ansi) {
		return std::string();
	}
	std::string s = ansi_to_utf8(ansi);
	for(char & c : s) {
		if(c == '\n' || c == '\r') {
			c = ' ';
		}
	}
	return s;
}

int __stdcall callback(char * what, int int1, int int2, char * str) {
	if(std::strcmp(what, "read") == 0 || std::strcmp(what, "write") == 0) {
		return 0; // very frequent and not informative
	}
	if(std::strcmp(what, "filename") == 0) {
		emit(format("FILE %d ", int2) + text(str));
	} else if(std::strcmp(what, "error") == 0) {
		emit("ERROR " + text(str));
	} else {
		emit(format("INFO %s %d %d ", what, int1, int2) + text(str));
	}
	return 0;
}

// unarc.dll's largest-free-block probe computes (lo+hi)/2 in 32 bits and loops forever once a
// block of 2 GB or more is reservable, i.e. in a large-address-aware process.
bool self_is_large_address_aware() {
	const unsigned char * base = reinterpret_cast<const unsigned char *>(GetModuleHandleW(nullptr));
	const IMAGE_DOS_HEADER * dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
	const IMAGE_NT_HEADERS * nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
	return (nt->FileHeader.Characteristics & IMAGE_FILE_LARGE_ADDRESS_AWARE) != 0;
}

[[noreturn]] void finish(int code) {
	// Skip DLL detach: unarc.dll and the CLS plugins can deadlock on their critical sections at exit.
	TerminateProcess(GetCurrentProcess(), UINT(code));
	ExitProcess(UINT(code));
}

} // namespace

int worker_main(int argc, char * argv[]) {
	// argv: <exe> --worker <tooldir> <x|e|t|l> <archive> [options...] [--members member...]
	if(!DuplicateHandle(GetCurrentProcess(), GetStdHandle(STD_OUTPUT_HANDLE), GetCurrentProcess(), &out, 0, FALSE,
	                    DUPLICATE_SAME_ACCESS)) {
		return 2;
	}
	// Helpers started by unarc.dll must not keep the orchestrator's pipe open.
	SetHandleInformation(GetStdHandle(STD_OUTPUT_HANDLE), HANDLE_FLAG_INHERIT, 0);
	SetHandleInformation(GetStdHandle(STD_ERROR_HANDLE), HANDLE_FLAG_INHERIT, 0);

	const int fixed = 5;
	if(argc < fixed) {
		emit("ERROR usage: --worker <tooldir> <x|e|t|l> <archive> [options...] [--members member...]");
		finish(2);
	}
	if(self_is_large_address_aware()) {
		emit("ERROR fitgirl-extractor.exe is large-address-aware; unarc.dll hangs in that mode");
		finish(2);
	}

	std::vector<std::string> ansi;
	try {
		for(int i = 2; i < argc; i++) {
			ansi.push_back(utf8_to_ansi(argv[i]));
		}
	} catch(const std::exception & e) {
		emit(std::string("ERROR ") + e.what());
		finish(2);
	}
	const std::string & tooldir = ansi[0];

	// unarc.dll looks up the CLS plugins and external tools next to itself / in the current directory.
	if(!SetCurrentDirectoryA(tooldir.c_str()) || !SetDllDirectoryA(tooldir.c_str())) {
		emit("ERROR cannot use tool directory " + std::string(argv[2]) + ": " + error_message(GetLastError()));
		finish(2);
	}
	HMODULE dll = LoadLibraryA("unarc.dll");
	if(!dll) {
		emit("ERROR cannot load unarc.dll: " + error_message(GetLastError()));
		finish(2);
	}
	FreeArcExtract_t extract = reinterpret_cast<FreeArcExtract_t>(
		reinterpret_cast<void *>(GetProcAddress(dll, "FreeArcExtract")));
	if(!extract) {
		emit("ERROR unarc.dll does not export FreeArcExtract");
		finish(2);
	}

	// Split our private worker protocol from FreeArc's public arguments. Member filters belong
	// after the archive name (unarc x archive filename...), not among the extraction switches.
	auto members_marker = std::find(ansi.begin() + 3, ansi.end(), "--members");
	std::size_t options_end = members_marker == ansi.end()
	                              ? ansi.size()
	                              : static_cast<std::size_t>(members_marker - ansi.begin());
	if(members_marker != ansi.end() && members_marker + 1 == ansi.end()) {
		emit("ERROR --members requires at least one member filename");
		finish(2);
	}

	char * a[max_unarc_args] = { nullptr };
	int n = 0;
	a[n++] = &ansi[1][0];
	for(std::size_t i = 3; i < options_end; i++) {
		if(n >= max_unarc_args - 2) {
			emit("ERROR too many FreeArc extraction options");
			finish(2);
		}
		a[n++] = &ansi[i][0];
	}
	char dashdash[] = "--";
	a[n++] = dashdash;
	a[n++] = &ansi[2][0];
	if(members_marker != ansi.end()) {
		for(auto it = members_marker + 1; it != ansi.end(); ++it) {
			if(n >= max_unarc_args) {
				emit("ERROR too many member-list arguments");
				finish(2);
			}
			a[n++] = &(*it)[0];
		}
	}

	int result = extract(callback, a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13], a[14], a[15], a[16], a[17], a[18], a[19], a[20], a[21], a[22], a[23], a[24], a[25], a[26], a[27], a[28], a[29], a[30], a[31], a[32], a[33], a[34], a[35], a[36], a[37], a[38], a[39], a[40], a[41], a[42], a[43], a[44], a[45], a[46], a[47], a[48], a[49], a[50], a[51], a[52], a[53], a[54], a[55], a[56], a[57], a[58], a[59], a[60], a[61], a[62], a[63], a[64], a[65], a[66], a[67], a[68], a[69], a[70], a[71], a[72], a[73], a[74], a[75], a[76], a[77], a[78], a[79], a[80], a[81], a[82], a[83], a[84], a[85], a[86], a[87], a[88], a[89], a[90], a[91], a[92], a[93], a[94], a[95], a[96], a[97], a[98], a[99], a[100], a[101], a[102], a[103], a[104], a[105], a[106], a[107], a[108], a[109], a[110], a[111], a[112], a[113], a[114], a[115], a[116], a[117], a[118], a[119], a[120], a[121], a[122], a[123], a[124], a[125], a[126], a[127], a[128], a[129], a[130], a[131], a[132], a[133], a[134], a[135], a[136], a[137], a[138], a[139], a[140], a[141], a[142], a[143], a[144], a[145], a[146], a[147], a[148], a[149], a[150], a[151], a[152], a[153], a[154], a[155], a[156], a[157], a[158], a[159], a[160], a[161], a[162], a[163], a[164], a[165], a[166], a[167], a[168], a[169], a[170], a[171], a[172], a[173], a[174], a[175], a[176], a[177], a[178], a[179], a[180], a[181], a[182], a[183], a[184], a[185], a[186], a[187], a[188], a[189], a[190], a[191], a[192], a[193], a[194], a[195], a[196], a[197], a[198], a[199], a[200], a[201], a[202], a[203], a[204], a[205], a[206], a[207], a[208], a[209], a[210], a[211], a[212], a[213], a[214], a[215], a[216], a[217], a[218], a[219], a[220], a[221], a[222], a[223], a[224], a[225], a[226], a[227], a[228], a[229], a[230], a[231], a[232], a[233], a[234], a[235], a[236], a[237], a[238], a[239], a[240], a[241], a[242], a[243], a[244], a[245], a[246], a[247], a[248], a[249], a[250], a[251], a[252], a[253], a[254], a[255],
	                     static_cast<char *>(nullptr));
	emit(format("RESULT %d", result));
	finish(result == 0 ? 0 : 1);
}

} // namespace fg
