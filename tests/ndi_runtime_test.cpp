// Tests of the loader of the NDI Runtime (src/ndi/runtime.cpp) against the stand-in library of tests/fake_ndi.cpp.
//
//   ndi_runtime_test [<folder of the stand-in runtime> [<folder of a stand-in built with FAKE_NDI_V5_ONLY>]]
// Without arguments it takes the two that were built with it.
//
// The stand-in is not linked: a test opens it by hand where it wants to read or set something, and every state of the
// loader starts with the library unloaded, because the stand-in reads its settings from environment variables
// (FAKE_NDI_VERSION, FAKE_NDI_CPU, FAKE_NDI_HOLE) when it is loaded.
#include <string>

#include "check.hpp"
#include "fake_ndi.hpp"
#include "ndi/runtime.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <dlfcn.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#endif

namespace fs = std::filesystem;
using namespace ntj::ndi;

namespace {

// ---- the platform ----------------------------------------------------------------------------------------

void set_env(const char *name, const char *value)
{
#ifdef _WIN32
	SetEnvironmentVariableA(name, value);
#else
	if (value)
		setenv(name, value, 1);
	else
		unsetenv(name);
#endif
}

std::string lib_path(const std::string &dir)
{
#ifdef _WIN32
	return dir + "\\" + NDILIB_LIBRARY_NAME;
#else
	return dir + "/" + NDILIB_LIBRARY_NAME;
#endif
}

#ifdef _WIN32
using Module = HMODULE;
Module module_open(const std::string &path) { return LoadLibraryA(path.c_str()); }
void module_close(Module m) { FreeLibrary(m); }
void *module_sym(Module m, const char *name) { return (void *)GetProcAddress(m, name); }
bool is_mapped() { return GetModuleHandleA(NDILIB_LIBRARY_NAME) != nullptr; }
#else
using Module = void *;
Module module_open(const std::string &path) { return dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL); }
void module_close(Module m) { dlclose(m); }
void *module_sym(Module m, const char *name) { return dlsym(m, name); }
#ifdef __APPLE__
bool is_mapped()
{
	for (uint32_t i = 0; i < _dyld_image_count(); i++) {
		const char *name = _dyld_get_image_name(i);
		if (name && std::string(name).find(NDILIB_LIBRARY_NAME) != std::string::npos)
			return true;
	}
	return false;
}
#else
bool is_mapped()
{
	std::ifstream maps("/proc/self/maps");
	std::string line;
	while (std::getline(maps, line))
		if (line.find(NDILIB_LIBRARY_NAME) != std::string::npos)
			return true;
	return false;
}
#endif
#endif

// What the test may read or set in the stand-in.
struct Fake {
	void (*set_version)(const char *) = nullptr;
	void (*set_version_text)(const char *) = nullptr;
	int (*initialize_calls)() = nullptr;
	int (*destroy_calls)() = nullptr;
	int (*initialized)() = nullptr;
	int (*v6_load_calls)() = nullptr;
	int (*v5_load_calls)() = nullptr;
	int (*error_count)() = nullptr;

	explicit Fake(Module m)
	{
		set_version = (decltype(set_version))module_sym(m, "fake_ndi_set_version");
		set_version_text = (decltype(set_version_text))module_sym(m, "fake_ndi_set_version_text");
		initialize_calls = (decltype(initialize_calls))module_sym(m, "fake_ndi_initialize_calls");
		destroy_calls = (decltype(destroy_calls))module_sym(m, "fake_ndi_destroy_calls");
		initialized = (decltype(initialized))module_sym(m, "fake_ndi_initialized");
		v6_load_calls = (decltype(v6_load_calls))module_sym(m, "fake_ndi_v6_load_calls");
		v5_load_calls = (decltype(v5_load_calls))module_sym(m, "fake_ndi_v5_load_calls");
		error_count = (decltype(error_count))module_sym(m, "fake_ndi_error_count");
	}
	bool ok() const { return set_version && initialize_calls && destroy_calls && initialized && v6_load_calls; }
};

// Keeps the stand-in loaded, so that its counters can be read after the loader let go of it.
class Holder {
public:
	explicit Holder(const std::string &dir) : mod_(module_open(lib_path(dir))), fake_(mod_ ? Fake(mod_) : Fake(nullptr))
	{
	}
	~Holder() { release(); }
	void release()
	{
		if (mod_)
			module_close(mod_);
		mod_ = nullptr;
	}
	bool ok() const { return mod_ && fake_.ok(); }
	Fake &fake() { return fake_; }

private:
	Module mod_;
	Fake fake_;
};

// ---- helpers ---------------------------------------------------------------------------------------------

std::string g_dir;     // the stand-in
std::string g_old_dir; // the one without NDIlib_v6_load, or ""

void use_dir(const std::string &dir)
{
	set_env("NDI_RUNTIME_DIR_V6", dir.c_str());
}

void clean_state()
{
	unload_runtime();
	set_env("FAKE_NDI_VERSION", nullptr);
	set_env("FAKE_NDI_CPU", nullptr);
	set_env("FAKE_NDI_HOLE", nullptr);
	use_dir(g_dir);
}

const std::string kMissingText =
#if defined(_WIN32)
	"NDI needs the free NDI 6 Runtime. Download: https://ndi.link/NDIRedistV6, then restart OBS.";
#elif defined(__APPLE__)
	"NDI needs the free NDI 6 Runtime. Download: https://ndi.link/NDIRedistV6Apple, then restart OBS.";
#else
	"NDI needs the free NDI 6 Runtime. On Linux it is part of the free NDI SDK for Linux; the README of this plugin says how to "
	"install it. Download: https://ndi.video/for-developers/ndi-sdk/, then restart OBS.";
#endif

// No folder or file name in a text for the user.
void check_plain(const std::string &text, const std::string &folder)
{
	CHECK(folder.empty() || text.find(folder) == std::string::npos);
	CHECK(text.find(NDILIB_LIBRARY_NAME) == std::string::npos);
	CHECK(text.find("dll") == std::string::npos);
	CHECK(text.find(".so") == std::string::npos);
	CHECK(text.find(".dylib") == std::string::npos);
	CHECK(text.find("NDIlib") == std::string::npos);
}

fs::path make_temp_dir(const char *tag)
{
	fs::path p = fs::temp_directory_path() / (std::string("ntj-ndi-rt-") + tag + "-" + std::to_string((long long)std::time(nullptr)) + "-" +
						  std::to_string((long long)std::hash<std::thread::id>()(std::this_thread::get_id()) % 100000));
	fs::create_directories(p);
	return p;
}

// ---- the cases -------------------------------------------------------------------------------------------

void test_not_tried()
{
	clean_state();
	RuntimeInfo i = runtime_info();
	CHECK(i.state == RuntimeState::NotTried);
	CHECK(i.text.empty());
	CHECK(i.version.empty());
	CHECK(!i.advise_update);
	CHECK(api() == nullptr);
	CHECK(!is_mapped());
}

void test_missing_then_installed()
{
	clean_state();
	use_dir(g_dir + "/there-is-nothing-here");
	RuntimeInfo i = load_runtime();
	CHECK(i.state == RuntimeState::Missing);
	CHECK_STR(i.text, kMissingText);
	CHECK(i.text.find(kRuntimeUrl) != std::string::npos);
	check_plain(i.text.substr(0, i.text.find("Download")), g_dir);
	CHECK(api() == nullptr);
	CHECK(runtime_info().state == RuntimeState::Missing);
	CHECK_STR(runtime_info().text, kMissingText);
	CHECK(!is_mapped());

	// Still not there: tried again, same answer.
	CHECK(load_runtime().state == RuntimeState::Missing);

	// The installer has run in the meantime: the next load notices it.
	use_dir(g_dir);
	i = load_runtime();
	CHECK(i.state == RuntimeState::Ready);
	CHECK(i.text.empty());
	CHECK_STR(i.version, "6.4.0.2");
	CHECK(!i.advise_update);
	CHECK(api() != nullptr);
	CHECK(is_mapped());
	CHECK(runtime_info().state == RuntimeState::Ready);
	unload_runtime();
}

void test_ready_stays()
{
	clean_state();
	Holder h(g_dir);
	CHECK(h.ok());
	if (!h.ok())
		return;
	RuntimeInfo first = load_runtime();
	CHECK(first.state == RuntimeState::Ready);
	const NDIlib_v5 *table = api();
	CHECK(table != nullptr);
	CHECK_EQ(h.fake().initialize_calls(), 1);
	CHECK_EQ(h.fake().initialized(), 1);
	CHECK_EQ(h.fake().v6_load_calls(), 1);
	CHECK_EQ(h.fake().v5_load_calls(), 0); // never the version 5 entry

	if (table) {
		CHECK(table->find_create_v2 != nullptr);
		CHECK(table->recv_create_v3 != nullptr);
		CHECK(table->recv_capture_v3 != nullptr);
		CHECK(table->send_create != nullptr);
		CHECK(table->send_send_video_async_v2 != nullptr);
		CHECK_STR(table->version(), "NDI SDK FAKE 10:00:00 Jan  1 2026 6.4.0.2");
	}

	// A second load does not load again, and a folder that is gone does not matter any more.
	use_dir(g_dir + "/there-is-nothing-here");
	RuntimeInfo second = load_runtime();
	CHECK(second.state == RuntimeState::Ready);
	CHECK(api() == table);
	CHECK_EQ(h.fake().initialize_calls(), 1);
	CHECK_EQ(h.fake().v6_load_calls(), 1);

	// unload_runtime: destroy, back to the start
	unload_runtime();
	CHECK_EQ(h.fake().destroy_calls(), 1);
	CHECK_EQ(h.fake().initialized(), 0);
	CHECK(api() == nullptr);
	CHECK(runtime_info().state == RuntimeState::NotTried);
	unload_runtime(); // twice is harmless
	CHECK_EQ(h.fake().destroy_calls(), 1);

	// and the library is let go: with the holder gone, nothing of it stays in the process
	CHECK(is_mapped());
	h.release();
	CHECK(!is_mapped());

	// loads again after an unload
	use_dir(g_dir);
	CHECK(load_runtime().state == RuntimeState::Ready);
	CHECK(is_mapped());
	unload_runtime();
	CHECK(!is_mapped());
}

void test_versions()
{
	struct Row {
		const char *version;
		RuntimeState state;
		bool advise;
	};
	const Row rows[] = {
		{"5.6.0.0", RuntimeState::TooOld, false},  {"5.99.0.0", RuntimeState::TooOld, false},
		{"6.0.0.0", RuntimeState::Ready, true},    {"6.3.9.9", RuntimeState::Ready, true},
		{"6.4.0.0", RuntimeState::Ready, false},   {"6.4.0.2", RuntimeState::Ready, false},
		{"6.10.0.0", RuntimeState::Ready, false},  {"7.0.0.0", RuntimeState::Ready, false},
		{"6.2", RuntimeState::Ready, true},
	};
	for (const Row &r : rows) {
		clean_state();
		set_env("FAKE_NDI_VERSION", r.version);
		Holder h(g_dir);
		CHECK(h.ok());
		if (!h.ok())
			continue;
		RuntimeInfo i = load_runtime();
		if (i.state != r.state)
			std::printf("  version %s\n", r.version);
		CHECK(i.state == r.state);
		CHECK_STR(i.version, r.version);
		CHECK_EQ(i.advise_update, r.advise);
		if (r.state == RuntimeState::TooOld) {
			CHECK(api() == nullptr);
			// the version text was looked at before any entry of the table: no table, no initialize
			CHECK_EQ(h.fake().v6_load_calls(), 0);
			CHECK_EQ(h.fake().initialize_calls(), 0);
			CHECK(i.text.find("too old") != std::string::npos);
			CHECK(i.text.find(kRuntimeUrl) != std::string::npos);
			check_plain(i.text, g_dir);
			// the answer stays, also when the runtime is updated in the meantime
			set_env("FAKE_NDI_VERSION", "6.4.0.2");
			CHECK(load_runtime().state == RuntimeState::TooOld);
			h.release();
			CHECK(!is_mapped());
		} else {
			CHECK(api() != nullptr);
			CHECK_EQ(h.fake().initialize_calls(), 1);
			if (r.advise) {
				CHECK(i.text.find("6.4") != std::string::npos);
				CHECK(i.text.find(kRuntimeUrl) != std::string::npos);
				check_plain(i.text, g_dir);
			} else {
				CHECK(i.text.empty());
			}
		}
		unload_runtime();
	}

	// After a "too old", unload_runtime lets the next load try again.
	clean_state();
	set_env("FAKE_NDI_VERSION", "5.6.0.0");
	CHECK(load_runtime().state == RuntimeState::TooOld);
	unload_runtime();
	set_env("FAKE_NDI_VERSION", "6.4.0.2");
	CHECK(load_runtime().state == RuntimeState::Ready);
	unload_runtime();
}

void test_version_text()
{
	// The text that NDI gives ends with the number; odd texts must not crash and do not stop a version 6 runtime.
	{
		clean_state();
		Holder h(g_dir);
		CHECK(h.ok());
		if (h.ok()) {
			h.fake().set_version_text("garbage without a number");
			RuntimeInfo i = load_runtime();
			CHECK(i.state == RuntimeState::Ready);
			CHECK(i.version.empty());
			CHECK(!i.advise_update);
			unload_runtime();
		}
	}
	{
		clean_state();
		Holder h(g_dir);
		CHECK(h.ok());
		if (h.ok()) {
			h.fake().set_version_text("6.1.0.0"); // the bare number
			RuntimeInfo i = load_runtime();
			CHECK(i.state == RuntimeState::Ready);
			CHECK_STR(i.version, "6.1.0.0");
			CHECK(i.advise_update);
			unload_runtime();
		}
	}
	{
		clean_state();
		Holder h(g_dir);
		CHECK(h.ok());
		if (h.ok()) {
			h.fake().set_version_text("NDI SDK WIN64 12:00:00 Jan 5 2026 5.6.1.0  "); // spaces at the end
			RuntimeInfo i = load_runtime();
			CHECK(i.state == RuntimeState::TooOld);
			CHECK_STR(i.version, "5.6.1.0");
			unload_runtime();
		}
	}
}

void test_processor()
{
	clean_state();
	set_env("FAKE_NDI_CPU", "0");
	RuntimeInfo i = load_runtime();
	CHECK(i.state == RuntimeState::CannotLoad);
	CHECK(i.text.find("processor") != std::string::npos);
	CHECK(api() == nullptr);
	check_plain(i.text, g_dir);
	CHECK(!is_mapped()); // let go of again

	// the result stays until unload
	set_env("FAKE_NDI_CPU", nullptr);
	CHECK(load_runtime().state == RuntimeState::CannotLoad);
	CHECK(runtime_info().state == RuntimeState::CannotLoad);
	unload_runtime();
	CHECK(load_runtime().state == RuntimeState::Ready);
	unload_runtime();
}

void test_table_with_a_hole()
{
	clean_state();
	set_env("FAKE_NDI_HOLE", "1");
	RuntimeInfo i = load_runtime();
	CHECK(i.state == RuntimeState::CannotLoad);
	CHECK(api() == nullptr);
	CHECK(!is_mapped());
	check_plain(i.text, g_dir);
	unload_runtime();
}

void test_broken_file()
{
	clean_state();
	fs::path dir = make_temp_dir("broken");
	{
		std::ofstream f(lib_path(dir.string()), std::ios::binary);
		f << "this is not a library";
	}
	use_dir(dir.string());
	RuntimeInfo i = load_runtime();
	CHECK(i.state == RuntimeState::CannotLoad);
	CHECK(api() == nullptr);
	CHECK(i.text.find(kRuntimeUrl) != std::string::npos);
	check_plain(i.text, dir.string());
	unload_runtime();

	// a folder that has a folder of that name is no library either
	fs::remove(lib_path(dir.string()));
	fs::create_directories(lib_path(dir.string()));
	CHECK(load_runtime().state == RuntimeState::Missing);
	unload_runtime();
	std::error_code ec;
	fs::remove_all(dir, ec);
}

void test_old_runtime()
{
	if (g_old_dir.empty()) {
		std::printf("skipped: no stand-in of version 5 given\n");
		return;
	}
	clean_state();
	use_dir(g_old_dir);
	RuntimeInfo i = load_runtime();
	CHECK(i.state == RuntimeState::TooOld);
	CHECK(api() == nullptr);
	CHECK(i.text.find("NDI 6 Runtime") != std::string::npos);
	CHECK(i.text.find(kRuntimeUrl) != std::string::npos);
	check_plain(i.text, g_old_dir);
	CHECK(!is_mapped());
	unload_runtime();
}

void test_relative_folder_is_not_searched()
{
	clean_state();
	fs::path dir = make_temp_dir("relative");
	std::error_code ec;
	fs::copy_file(lib_path(g_dir), lib_path(dir.string()), ec);
	CHECK(!ec);
	fs::path old = fs::current_path();
	fs::current_path(dir);
	use_dir(".");
	CHECK(load_runtime().state == RuntimeState::Missing);
	use_dir("relative/place");
	CHECK(load_runtime().state == RuntimeState::Missing);
	unload_runtime();
	// the same folder, written in full, is fine
	use_dir(dir.string());
	CHECK(load_runtime().state == RuntimeState::Ready);
	unload_runtime();
	fs::current_path(old);
	fs::remove_all(dir, ec);
	CHECK(!is_mapped());
}

void test_trailing_slash()
{
	clean_state();
	use_dir(g_dir + "/");
	CHECK(load_runtime().state == RuntimeState::Ready);
	unload_runtime();
}

#ifndef _WIN32
void test_system_library()
{
	clean_state();
	// No variable: the library of the system. Not installed here normally; when it is, it must load.
	set_env("NDI_RUNTIME_DIR_V6", nullptr);
	void *probe = dlopen((std::string("/usr/local/lib/") + NDILIB_LIBRARY_NAME).c_str(), RTLD_NOW | RTLD_LOCAL);
#ifndef __APPLE__
	if (!probe)
		probe = dlopen(NDILIB_LIBRARY_NAME, RTLD_NOW | RTLD_LOCAL);
#endif
	if (probe)
		dlclose(probe);
	RuntimeInfo i = load_runtime();
	if (!probe) {
		CHECK(i.state == RuntimeState::Missing);
		CHECK_STR(i.text, kMissingText);
	} else {
		CHECK(i.state != RuntimeState::Missing);
	}
	unload_runtime();
	set_env("NDI_RUNTIME_DIR_V6", "");
	i = load_runtime();
	CHECK(i.state == RuntimeState::Missing || probe != nullptr);
	unload_runtime();
}
#endif

void test_threads()
{
	clean_state();
	Holder h(g_dir);
	CHECK(h.ok());
	if (!h.ok())
		return;
	std::atomic<int> ready{0}, bad_info{0}, bad_api{0};
	std::atomic<bool> go{false}, done{false};
	std::vector<std::thread> threads;
	for (int t = 0; t < 8; t++) {
		threads.emplace_back([&] {
			while (!go.load())
				std::this_thread::yield();
			RuntimeInfo i = load_runtime();
			if (i.state == RuntimeState::Ready && api() != nullptr)
				ready++;
		});
	}
	// readers that never wait for the load
	std::thread reader([&] {
		while (!done.load()) {
			RuntimeInfo i = runtime_info();
			const NDIlib_v5 *a = api();
			if (i.state != RuntimeState::NotTried && i.state != RuntimeState::Ready)
				bad_info++;
			if (i.state == RuntimeState::Ready && a == nullptr)
				bad_api++; // only the other order (api set, info not yet) is allowed
		}
	});
	go = true;
	for (auto &t : threads)
		t.join();
	done = true;
	reader.join();
	CHECK_EQ(ready.load(), 8);
	CHECK_EQ(bad_info.load(), 0);
	CHECK_EQ(h.fake().initialize_calls(), 1);
	CHECK_EQ(h.fake().v6_load_calls(), 1);
	unload_runtime();
	CHECK_EQ(h.fake().destroy_calls(), 1);
}

void test_no_errors_in_fake()
{
	clean_state();
	Holder h(g_dir);
	CHECK(h.ok());
	if (!h.ok() || !h.fake().error_count)
		return;
	CHECK(load_runtime().state == RuntimeState::Ready);
	unload_runtime();
	CHECK_EQ(h.fake().error_count(), 0);
}

// The stand-in itself, driven through the table that the loader hands out: what the cameras and the output of
// the plugin will do. Proves that the stand-in is a usable partner for their tests.
struct Ctl {
#define CTL_FN(x) decltype(&fake_ndi_##x) x = nullptr;
	CTL_FN(add_source)
	CTL_FN(remove_source)
	CTL_FN(receiver_last)
	CTL_FN(receiver_info)
	CTL_FN(push_video)
	CTL_FN(push_audio)
	CTL_FN(push_metadata)
	CTL_FN(push_event)
	CTL_FN(set_stall)
	CTL_FN(drop_frames)
	CTL_FN(sender_last)
	CTL_FN(sender_info)
	CTL_FN(sender_video)
	CTL_FN(sender_audio)
	CTL_FN(sender_video_data)
	CTL_FN(set_watchers)
	CTL_FN(set_sender_tally)
	CTL_FN(sender_push_metadata)
	CTL_FN(error_count)
	CTL_FN(now_100ns)
#undef CTL_FN
	bool ok = true;
	explicit Ctl(Module m)
	{
#define CTL_LOAD(x) ok = ok && (x = (decltype(x))module_sym(m, "fake_ndi_" #x)) != nullptr;
		CTL_LOAD(add_source)
		CTL_LOAD(remove_source)
		CTL_LOAD(receiver_last)
		CTL_LOAD(receiver_info)
		CTL_LOAD(push_video)
		CTL_LOAD(push_audio)
		CTL_LOAD(push_metadata)
		CTL_LOAD(push_event)
		CTL_LOAD(set_stall)
		CTL_LOAD(drop_frames)
		CTL_LOAD(sender_last)
		CTL_LOAD(sender_info)
		CTL_LOAD(sender_video)
		CTL_LOAD(sender_audio)
		CTL_LOAD(sender_video_data)
		CTL_LOAD(set_watchers)
		CTL_LOAD(set_sender_tally)
		CTL_LOAD(sender_push_metadata)
		CTL_LOAD(error_count)
		CTL_LOAD(now_100ns)
#undef CTL_LOAD
	}
};

void test_stand_in_finder_and_receiver()
{
	clean_state();
	Module m = module_open(lib_path(g_dir));
	CHECK(m != nullptr);
	if (!m)
		return;
	Ctl c(m);
	CHECK(c.ok);
	CHECK(load_runtime().state == RuntimeState::Ready);
	const NDIlib_v5 *n = api();
	if (!c.ok || !n) {
		module_close(m);
		return;
	}

	// finder: a source appears and vanishes, the changes are reported once
	NDIlib_find_create_t fc;
	fc.show_local_sources = true;
	NDIlib_find_instance_t finder = n->find_create_v2(&fc);
	CHECK(finder != nullptr);
	CHECK(!n->find_wait_for_sources(finder, 10));
	c.add_source("PHONE (Pixel)", "10.0.0.5:5961");
	CHECK(n->find_wait_for_sources(finder, 1000));
	CHECK(!n->find_wait_for_sources(finder, 10));
	uint32_t count = 0;
	const NDIlib_source_t *list = n->find_get_current_sources(finder, &count);
	CHECK_EQ(count, 1u);
	if (count == 1) {
		CHECK_STR(list[0].p_ndi_name, "PHONE (Pixel)");
		CHECK_STR(list[0].p_url_address, "10.0.0.5:5961");
	}

	// a receiver of that source gets video, sound, metadata, events in order, and frames are handed out once
	NDIlib_recv_create_v3_t rc;
	rc.source_to_connect_to = NDIlib_source_t("PHONE (Pixel)", nullptr);
	rc.color_format = NDIlib_recv_color_format_UYVY_BGRA;
	rc.bandwidth = NDIlib_recv_bandwidth_highest;
	rc.allow_video_fields = false;
	rc.p_ndi_recv_name = "test receiver";
	NDIlib_recv_instance_t recv = n->recv_create_v3(&rc);
	CHECK(recv != nullptr);
	int id = c.receiver_last();
	CHECK_EQ(n->recv_get_no_connections(recv), 1);
	FakeNdiRecvInfo ri;
	CHECK(c.receiver_info(id, &ri) == 1);
	CHECK_STR(ri.source_name, "PHONE (Pixel)");
	CHECK_STR(ri.recv_name, "test receiver");
	CHECK_EQ(ri.color_format, (int)NDIlib_recv_color_format_UYVY_BGRA);

	FakeNdiVideoSpec vs;
	vs.xres = 64;
	vs.yres = 32;
	vs.fill = 0x55;
	vs.metadata = "<m/>";
	int64_t before = c.now_100ns();
	CHECK(c.push_video(id, &vs) == 1);
	FakeNdiAudioSpec as;
	as.no_samples = 480;
	as.level = 0.25f;
	CHECK(c.push_audio(id, &as) == 1);
	CHECK(c.push_metadata(id, "<tally/>") == 1);
	CHECK(c.push_event(id, NDIlib_frame_type_status_change) == 1);

	NDIlib_video_frame_v2_t v;
	NDIlib_audio_frame_v3_t a;
	NDIlib_metadata_frame_t md;
	CHECK(n->recv_capture_v3(recv, &v, &a, &md, 100) == NDIlib_frame_type_video);
	CHECK_EQ(v.xres, 64);
	CHECK_EQ(v.yres, 32);
	CHECK(v.FourCC == NDIlib_FourCC_video_type_UYVY);
	CHECK_EQ(v.line_stride_in_bytes, 128);
	CHECK(v.p_data && v.p_data[0] == 0x55 && v.p_data[64 * 32 * 2 - 1] == 0x55);
	CHECK(v.timestamp >= before && v.timestamp <= c.now_100ns());
	CHECK(v.p_metadata && std::string(v.p_metadata) == "<m/>");
	CHECK(c.receiver_info(id, &ri) == 1 && ri.video_outstanding == 1);
	n->recv_free_video_v2(recv, &v);
	CHECK(n->recv_capture_v3(recv, &v, &a, &md, 100) == NDIlib_frame_type_audio);
	CHECK_EQ(a.no_samples, 480);
	CHECK_EQ(a.channel_stride_in_bytes, 480 * 4);
	CHECK(a.FourCC == NDIlib_FourCC_audio_type_FLTP);
	CHECK(a.p_data && *(const float *)a.p_data == 0.25f);
	n->recv_free_audio_v3(recv, &a);
	CHECK(n->recv_capture_v3(recv, &v, &a, &md, 100) == NDIlib_frame_type_metadata);
	CHECK(md.p_data && std::string(md.p_data) == "<tally/>");
	n->recv_free_metadata(recv, &md);
	CHECK(n->recv_capture_v3(recv, &v, &a, &md, 100) == NDIlib_frame_type_status_change);
	CHECK_EQ(c.error_count(), 0);

	// a timeout, a stall that keeps the frame back, and the frame after the stall
	CHECK(n->recv_capture_v3(recv, &v, &a, &md, 30) == NDIlib_frame_type_none);
	c.push_video(id, &vs);
	c.set_stall(id, 1);
	CHECK(n->recv_capture_v3(recv, &v, &a, &md, 30) == NDIlib_frame_type_none);
	NDIlib_recv_queue_t q;
	n->recv_get_queue(recv, &q);
	CHECK_EQ(q.video_frames, 1);
	c.set_stall(id, 0);
	CHECK(n->recv_capture_v3(recv, &v, &a, &md, 100) == NDIlib_frame_type_video);
	n->recv_free_video_v2(recv, &v);

	// dropped frames show in the performance numbers
	c.drop_frames(id, 3, 0);
	NDIlib_recv_performance_t total, dropped;
	n->recv_get_performance(recv, &total, &dropped);
	CHECK_EQ(dropped.video_frames, 3);
	CHECK(total.video_frames >= 5);

	// the source vanishes: no connection any more; it comes back
	c.remove_source("PHONE (Pixel)");
	CHECK_EQ(n->recv_get_no_connections(recv), 0);
	CHECK(n->find_wait_for_sources(finder, 1000));
	c.add_source("PHONE (Pixel)", nullptr);
	CHECK_EQ(n->recv_get_no_connections(recv), 1);

	// a frame that is freed twice is noticed
	n->recv_free_video_v2(recv, &v);
	CHECK_EQ(c.error_count(), 1);

	n->recv_destroy(recv);
	n->find_destroy(finder);
	CHECK(c.receiver_info(id, &ri) == 1 && ri.alive == 0);
	unload_runtime();
	module_close(m);
}

void test_stand_in_sender()
{
	clean_state();
	Module m = module_open(lib_path(g_dir));
	CHECK(m != nullptr);
	if (!m)
		return;
	Ctl c(m);
	CHECK(c.ok);
	CHECK(load_runtime().state == RuntimeState::Ready);
	const NDIlib_v5 *n = api();
	if (!c.ok || !n) {
		module_close(m);
		return;
	}

	NDIlib_send_create_t sc;
	sc.p_ndi_name = "OBS";
	sc.clock_video = false;
	sc.clock_audio = false;
	NDIlib_send_instance_t sender = n->send_create(&sc);
	CHECK(sender != nullptr);
	int id = c.sender_last();
	CHECK_STR(n->send_get_source_name(sender)->p_ndi_name, "FAKEHOST (OBS)");

	// finders see the sender, except those that hide local sources
	NDIlib_find_create_t fc;
	NDIlib_find_instance_t finder = n->find_create_v2(&fc);
	fc.show_local_sources = false;
	NDIlib_find_instance_t finder_remote = n->find_create_v2(&fc);
	uint32_t count = 0;
	n->find_get_current_sources(finder, &count);
	CHECK_EQ(count, 1u);
	n->find_get_current_sources(finder_remote, &count);
	CHECK_EQ(count, 0u);
	n->find_destroy(finder);
	n->find_destroy(finder_remote);

	// nobody watches, then three do
	CHECK_EQ(n->send_get_no_connections(sender, 0), 0);
	c.set_watchers(id, 3);
	CHECK_EQ(n->send_get_no_connections(sender, 0), 3);

	// two buffers and async sending, the right way
	const int w = 16, h = 8, stride = w * 4;
	std::vector<uint8_t> a(stride * h, 1), b(stride * h, 2);
	NDIlib_video_frame_v2_t f;
	f.xres = w;
	f.yres = h;
	f.FourCC = NDIlib_FourCC_video_type_BGRX;
	f.frame_rate_N = 60000;
	f.frame_rate_D = 1001;
	f.line_stride_in_bytes = stride;
	f.timestamp = 1234;
	f.timecode = 5678;
	f.p_data = a.data();
	n->send_send_video_async_v2(sender, &f);
	std::fill(b.begin(), b.end(), 9); // the other buffer may be written while the first one is sent
	f.p_data = b.data();
	n->send_send_video_async_v2(sender, &f);
	std::fill(a.begin(), a.end(), 7);
	f.p_data = a.data();
	n->send_send_video_async_v2(sender, &f);
	FakeNdiSentVideo sv;
	CHECK(c.sender_video(id, 0, &sv) == 1);
	CHECK_EQ(sv.xres, w);
	CHECK_EQ(sv.yres, h);
	CHECK(sv.fourcc == NDIlib_FourCC_video_type_BGRX);
	CHECK_EQ(sv.line_stride, stride);
	CHECK_EQ(sv.frame_rate_n, 60000);
	CHECK_EQ(sv.timestamp, 1234);
	CHECK_EQ(sv.timecode, 5678);
	CHECK_EQ(sv.data_size, (int64_t)stride * h);
	CHECK(sv.async == 1 && sv.touched_too_early == 0);
	FakeNdiSendInfo si;
	CHECK(c.sender_info(id, &si) == 1);
	CHECK_EQ(si.touched_too_early, 0);
	CHECK_EQ(si.video_frames, 3);

	// the buffer that is still being sent is changed: noticed at the next call
	a[5] = 99;
	f.p_data = b.data();
	n->send_send_video_async_v2(sender, &f);
	CHECK(c.sender_video(id, 2, &sv) == 1);
	CHECK_EQ(sv.touched_too_early, 1);
	CHECK(c.sender_video(id, -1, &sv) == 1 && sv.touched_too_early == 0 && sv.index == 3);
	CHECK(c.sender_info(id, &si) == 1);
	CHECK_EQ(si.touched_too_early, 1);
	CHECK_EQ(c.error_count(), 1);

	// a copy of the bytes of a recent frame; a line stride that is too small is refused
	std::vector<uint8_t> copy(stride * h);
	CHECK_EQ(c.sender_video_data(id, 3, copy.data(), copy.size()), (int64_t)stride * h);
	CHECK(copy[0] == 9);
	f.line_stride_in_bytes = stride - 4;
	n->send_send_video_v2(sender, &f);
	CHECK(c.sender_info(id, &si) == 1);
	CHECK_EQ(si.bad_calls, 1);
	CHECK_EQ(si.video_frames, 4);

	// sound, tally and metadata from the receivers
	std::vector<float> samples(2 * 480, 0.5f);
	NDIlib_audio_frame_v3_t af;
	af.sample_rate = 48000;
	af.no_channels = 2;
	af.no_samples = 480;
	af.timestamp = 42;
	af.p_data = (uint8_t *)samples.data();
	af.channel_stride_in_bytes = 480 * 4;
	n->send_send_audio_v3(sender, &af);
	FakeNdiSentAudio sa;
	CHECK(c.sender_audio(id, 0, &sa) == 1);
	CHECK_EQ(sa.kind, 3);
	CHECK_EQ(sa.no_samples, 480);
	CHECK_EQ(sa.channel_stride_in_bytes, 480 * 4);
	CHECK_EQ(sa.timestamp, 42);

	NDIlib_tally_t tally;
	CHECK(!n->send_get_tally(sender, &tally, 0));
	c.set_sender_tally(id, 1, 0);
	CHECK(n->send_get_tally(sender, &tally, 100));
	CHECK(tally.on_program && !tally.on_preview);
	CHECK(!n->send_get_tally(sender, &tally, 0));

	c.sender_push_metadata(id, "<ndi_capabilities/>");
	NDIlib_metadata_frame_t md;
	CHECK(n->send_capture(sender, &md, 100) == NDIlib_frame_type_metadata);
	CHECK(md.p_data && std::string(md.p_data) == "<ndi_capabilities/>");
	n->send_free_metadata(sender, &md);
	CHECK(n->send_capture(sender, &md, 10) == NDIlib_frame_type_none);

	n->send_destroy(sender);
	CHECK(c.sender_info(id, &si) == 1 && si.alive == 0);
	unload_runtime();
	module_close(m);
}

} // namespace

int main(int argc, char **argv)
{
	g_dir = argc > 1 ? argv[1] : FAKE_NDI_DIR;
	g_old_dir = argc > 2 ? argv[2] : argc > 1 ? "" : FAKE_NDI_V5_DIR;

	test_not_tried();
	test_missing_then_installed();
	test_ready_stays();
	test_versions();
	test_version_text();
	test_processor();
	test_table_with_a_hole();
	test_broken_file();
	test_old_runtime();
	test_relative_folder_is_not_searched();
	test_trailing_slash();
#ifndef _WIN32
	test_system_library();
#endif
	test_threads();
	test_no_errors_in_fake();
	test_stand_in_finder_and_receiver();
	test_stand_in_sender();
	unload_runtime();

	std::printf("ndi_runtime_test: %d checks passed, %d failed\n", check::passes(), check::failures());
	return check::failures() ? 1 : 0;
}
