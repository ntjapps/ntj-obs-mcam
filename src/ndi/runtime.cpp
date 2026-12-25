// Loads the free NDI 6 Runtime that the user installs. Nothing of NDI is linked or shipped; the function table
// comes from the library at run time. No libobs here, so that the unit tests need no OBS.
#include "ndi/runtime.hpp"

#include <atomic>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

#ifndef _WIN32
#include <dlfcn.h>
#include <sys/stat.h>
#endif

namespace ntj::ndi {
namespace {

#ifdef _WIN32
using LibHandle = HMODULE;
#else
using LibHandle = void *;
#endif

constexpr char kEnvName[] = "NDI_RUNTIME_DIR_V6";

using LoadFn = const NDIlib_v5 *(*)(void);
using VersionFn = const char *(*)(void);

std::mutex g_load_mutex; // one load or unload at a time; held while the library is opened
std::mutex g_info_mutex; // only guards g_info, never held for long
RuntimeInfo g_info;
std::atomic<const NDIlib_v5 *> g_api{nullptr};
LibHandle g_lib = nullptr; // under g_load_mutex

enum class Open { Ok, NotFound, Failed };

#ifdef _WIN32

std::wstring widen(const char *s)
{
	std::wstring out;
	while (*s)
		out.push_back((wchar_t)(unsigned char)*s++);
	return out;
}

// The folder of the runtime in this process's environment (empty when there is none).
std::wstring env_folder()
{
	const std::wstring name = widen(kEnvName);
	wchar_t buf[2048];
	DWORD n = GetEnvironmentVariableW(name.c_str(), buf, (DWORD)(sizeof(buf) / sizeof(buf[0])));
	if (n > 0 && n < sizeof(buf) / sizeof(buf[0]))
		return std::wstring(buf, n);
	return std::wstring();
}

// The folder that the machine's environment in the registry names (empty when there is none). A running OBS does
// not see a variable that the installer set later, and its own environment may hold an old value.
std::wstring registry_folder()
{
	const std::wstring name = widen(kEnvName);
	HKEY key = nullptr;
	if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Environment", 0,
			  KEY_QUERY_VALUE | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS)
		return std::wstring();
	std::wstring value;
	wchar_t data[2048];
	DWORD type = 0, size = sizeof(data) - sizeof(wchar_t);
	if (RegQueryValueExW(key, name.c_str(), nullptr, &type, (LPBYTE)data, &size) == ERROR_SUCCESS &&
	    (type == REG_SZ || type == REG_EXPAND_SZ)) {
		data[size / sizeof(wchar_t)] = 0;
		value = data;
		if (type == REG_EXPAND_SZ) {
			wchar_t expanded[2048];
			DWORD m = ExpandEnvironmentStringsW(value.c_str(), expanded, (DWORD)(sizeof(expanded) / sizeof(expanded[0])));
			if (m > 0 && m <= sizeof(expanded) / sizeof(expanded[0]))
				value = expanded;
			else
				value.clear();
		}
	}
	RegCloseKey(key);
	return value;
}

// "C:\..." or "\\server\..."; never a path that depends on the current folder.
bool absolute_path(const std::wstring &p)
{
	if (p.size() >= 3 && ((p[0] >= L'A' && p[0] <= L'Z') || (p[0] >= L'a' && p[0] <= L'z')) && p[1] == L':' &&
	    (p[2] == L'\\' || p[2] == L'/'))
		return true;
	return p.size() >= 3 && p[0] == L'\\' && p[1] == L'\\';
}

Open open_folder(std::wstring dir, LibHandle *out)
{
	while (dir.size() > 1 && (dir.back() == L'\\' || dir.back() == L'/' || dir.back() == L' '))
		dir.pop_back();
	if (dir.size() >= 2 && dir.front() == L'"' && dir.back() == L'"')
		dir = dir.substr(1, dir.size() - 2);
	for (wchar_t &c : dir)
		if (c == L'/')
			c = L'\\';
	if (dir.empty() || !absolute_path(dir))
		return Open::NotFound;
	const std::wstring file = dir + L"\\" + widen(NDILIB_LIBRARY_NAME);

	DWORD attr = GetFileAttributesW(file.c_str());
	if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY))
		return Open::NotFound;

	// No error box when a DLL that the runtime needs is missing; the return value tells.
	DWORD old_mode = 0;
	SetThreadErrorMode(SEM_FAILCRITICALERRORS, &old_mode);
	HMODULE h = LoadLibraryExW(file.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
	SetThreadErrorMode(old_mode, nullptr);
	if (!h)
		return Open::Failed;
	*out = h;
	return Open::Ok;
}

// The process's environment first. When its folder has no usable library (a variable that is stale after a
// reinstall), the registry's folder is tried as well.
Open open_library(LibHandle *out)
{
	const std::wstring env = env_folder();
	Open first = open_folder(env, out);
	if (first == Open::Ok)
		return first;
	const std::wstring reg = registry_folder();
	if (reg.empty() || reg == env)
		return first;
	const Open second = open_folder(reg, out);
	if (second == Open::Ok)
		return second;
	return (first == Open::Failed || second == Open::Failed) ? Open::Failed : Open::NotFound;
}

void *find_symbol(LibHandle h, const char *name)
{
	return (void *)GetProcAddress(h, name);
}

void close_library(LibHandle h)
{
	FreeLibrary(h);
}

#else // Linux and macOS

// Always the full path, never one that depends on the current folder.
Open open_file(const std::string &file, LibHandle *out)
{
	struct stat st;
	if (stat(file.c_str(), &st) != 0 || !S_ISREG(st.st_mode))
		return Open::NotFound;
	void *h = dlopen(file.c_str(), RTLD_NOW | RTLD_LOCAL);
	if (!h)
		return Open::Failed;
	*out = h;
	return Open::Ok;
}

Open open_library(LibHandle *out)
{
	const char *env = std::getenv(kEnvName);
	if (env && *env) {
		std::string dir = env;
		while (dir.size() > 1 && dir.back() == '/')
			dir.pop_back();
		if (dir[0] != '/')
			return Open::NotFound;
		return open_file(dir + "/" + NDILIB_LIBRARY_NAME, out);
	}
#ifndef __APPLE__
	// Where the system looks for libraries. macOS does not let a protected program such as OBS search by a bare name.
	if (void *h = dlopen(NDILIB_LIBRARY_NAME, RTLD_NOW | RTLD_LOCAL)) {
		*out = h;
		return Open::Ok;
	}
	// "libndi.so.6: cannot open shared object file: No such file or directory" is not installed; any other text is a
	// library that is there but does not load.
	const char *e = dlerror();
	const std::string text = e ? e : "";
	if (text.compare(0, std::strlen(NDILIB_LIBRARY_NAME) + 1, std::string(NDILIB_LIBRARY_NAME) + ":") != 0 ||
	    text.find("No such file") == std::string::npos)
		return Open::Failed;
#endif
	// macOS: where NDI's installer puts it. Linux: copied there by hand, but `ldconfig` was not run.
	return open_file(std::string("/usr/local/lib/") + NDILIB_LIBRARY_NAME, out);
}

void *find_symbol(LibHandle h, const char *name)
{
	return dlsym(h, name);
}

void close_library(LibHandle h)
{
	dlclose(h);
}

#endif

// ---- version -------------------------------------------------------------------------------------------------

struct Version {
	bool ok = false;
	int part[4] = {0, 0, 0, 0};
	std::string text; // "6.4.0.2"
};

bool dotted_number(const std::string &t)
{
	int dots = 0;
	if (t.empty() || !std::isdigit((unsigned char)t[0]) || !std::isdigit((unsigned char)t.back()))
		return false;
	for (size_t i = 0; i < t.size(); i++) {
		if (t[i] == '.') {
			if (t[i - 1] == '.')
				return false;
			dots++;
		} else if (!std::isdigit((unsigned char)t[i])) {
			return false;
		}
	}
	return dots >= 1 && dots <= 3;
}

// The text of NDIlib_version() ends with the number ("... Jan 12 2026 6.4.0.2"); a bare number works too.
Version parse_version(const char *text)
{
	Version v;
	if (!text)
		return v;
	std::string s = text;
	size_t end = s.size();
	while (end > 0) {
		while (end > 0 && std::isspace((unsigned char)s[end - 1]))
			end--;
		size_t begin = end;
		while (begin > 0 && !std::isspace((unsigned char)s[begin - 1]))
			begin--;
		if (begin == end)
			break;
		std::string token = s.substr(begin, end - begin);
		if (dotted_number(token)) {
			v.ok = true;
			v.text = token;
			size_t pos = 0;
			for (int i = 0; i < 4 && pos <= token.size(); i++) {
				v.part[i] = std::atoi(token.c_str() + pos);
				size_t dot = token.find('.', pos);
				if (dot == std::string::npos)
					break;
				pos = dot + 1;
			}
			return v;
		}
		end = begin;
	}
	return v;
}

bool older_than(const Version &v, int major, int minor)
{
	return v.part[0] < major || (v.part[0] == major && v.part[1] < minor);
}

// ---- texts for the user ----------------------------------------------------------------------------------------

std::string download_text()
{
#if defined(_WIN32) || defined(__APPLE__)
	return std::string("Download: ") + kRuntimeUrl + ", then restart OBS.";
#else
	return std::string("On Linux it is part of the free NDI SDK for Linux; the README of this plugin says how to install it. "
			   "Download: ") + kRuntimeUrl + ", then restart OBS.";
#endif
}

std::string missing_text()
{
	return "NDI needs the free NDI 6 Runtime. " + download_text();
}

std::string too_old_text()
{
	return "The NDI Runtime on this computer is too old. NDI needs the free NDI 6 Runtime. " + download_text();
}

std::string cannot_load_text()
{
#ifdef _WIN32
	return "The NDI Runtime is installed but OBS could not start it. Please install it again. " + download_text();
#elif defined(__APPLE__)
	return "The NDI Runtime is installed but OBS could not start it. Please install it again. " + download_text();
#else
	// Measured: the runtime does not load without the Avahi client library.
	return "The NDI Runtime is installed but OBS could not start it. It needs the package libavahi-client3 and the "
	       "avahi-daemon service; otherwise install the runtime again. " + download_text();
#endif
}

std::string processor_text()
{
	return "NDI cannot run on this computer: the NDI Runtime does not support its processor.";
}

std::string update_text()
{
	return "The NDI Runtime works, but please update it to version 6.4 or newer. With older versions OBS can "
	       "freeze when it stops sending NDI. " +
	       download_text();
}

void publish(const RuntimeInfo &info, const NDIlib_v5 *api)
{
	std::lock_guard<std::mutex> l(g_info_mutex);
	g_info = info;
	g_api.store(api);
}

RuntimeInfo fail(RuntimeState state, const std::string &version, const std::string &text)
{
	RuntimeInfo info;
	info.state = state;
	info.version = version;
	info.text = text;
	publish(info, nullptr);
	return info;
}

// Everything that the plugin calls must be there; a library that has a hole in the table is not usable.
bool table_complete(const NDIlib_v5 &t)
{
	return t.initialize && t.destroy && t.version && t.is_supported_CPU && t.find_create_v2 && t.find_destroy &&
	       t.find_wait_for_sources && t.find_get_current_sources && t.recv_create_v3 && t.recv_destroy &&
	       t.recv_connect && t.recv_capture_v3 && t.recv_free_video_v2 && t.recv_free_audio_v3 &&
	       t.recv_free_metadata && t.recv_free_string && t.recv_send_metadata && t.recv_set_tally &&
	       t.recv_get_performance && t.recv_get_queue && t.recv_get_no_connections && t.send_create &&
	       t.send_destroy && t.send_send_video_v2 && t.send_send_video_async_v2 && t.send_send_audio_v3 &&
	       t.send_send_metadata && t.send_capture && t.send_free_metadata && t.send_get_tally &&
	       t.send_get_no_connections && t.send_get_source_name;
}

// Called with g_load_mutex held. Never leaves a library open unless the result is Ready.
RuntimeInfo try_load()
{
	LibHandle lib = nullptr;
	switch (open_library(&lib)) {
	case Open::NotFound:
		return fail(RuntimeState::Missing, "", missing_text());
	case Open::Failed:
		return fail(RuntimeState::CannotLoad, "", cannot_load_text());
	case Open::Ok:
		break;
	}

	// A runtime of version 5 has no NDIlib_v6_load. Version 5 is never used instead.
	LoadFn load = (LoadFn)find_symbol(lib, "NDIlib_v6_load");
	if (!load) {
		close_library(lib);
		return fail(RuntimeState::TooOld, "", too_old_text());
	}

	// The version text before any entry of the table is used.
	Version ver;
	if (VersionFn plain = (VersionFn)find_symbol(lib, "NDIlib_version"))
		ver = parse_version(plain());
	if (ver.ok && ver.part[0] < 6) {
		close_library(lib);
		return fail(RuntimeState::TooOld, ver.text, too_old_text());
	}

	const NDIlib_v5 *api = load();
	if (!api || !table_complete(*api)) {
		close_library(lib);
		return fail(RuntimeState::CannotLoad, ver.text, cannot_load_text());
	}
	if (!ver.ok) {
		ver = parse_version(api->version());
		if (ver.ok && ver.part[0] < 6) {
			close_library(lib);
			return fail(RuntimeState::TooOld, ver.text, too_old_text());
		}
	}

	if (!api->is_supported_CPU() || !api->initialize()) {
		close_library(lib);
		return fail(RuntimeState::CannotLoad, ver.text, processor_text());
	}

	RuntimeInfo info;
	info.state = RuntimeState::Ready;
	info.version = ver.text;
	info.advise_update = ver.ok && older_than(ver, 6, 4);
	if (info.advise_update)
		info.text = update_text();
	g_lib = lib;
	publish(info, api);
	return info;
}

} // namespace

RuntimeInfo load_runtime()
{
	std::lock_guard<std::mutex> load(g_load_mutex);
	{
		RuntimeInfo now = runtime_info();
		// Missing is looked at again, so that an installation is noticed; the other results stay.
		if (now.state != RuntimeState::NotTried && now.state != RuntimeState::Missing)
			return now;
	}
	return try_load();
}

RuntimeInfo runtime_info()
{
	std::lock_guard<std::mutex> l(g_info_mutex);
	return g_info;
}

const NDIlib_v5 *api()
{
	return g_api.load();
}

void unload_runtime()
{
	std::lock_guard<std::mutex> load(g_load_mutex);
	const NDIlib_v5 *table = g_api.load();
	LibHandle lib = g_lib;
	g_lib = nullptr;
	publish(RuntimeInfo(), nullptr);
	if (table)
		table->destroy();
	if (lib)
		close_library(lib);
}

} // namespace ntj::ndi
