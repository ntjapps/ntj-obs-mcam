// Unit tests of the doctor module (src/doctor) for everything that needs no libobs.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <string>
#include <vector>

#include "../src/doctor/encoders.hpp"
#include "../src/doctor/estimate.hpp"
#include "../src/doctor/json.hpp"
#include "../src/doctor/measure_plan.hpp"
#include "../src/doctor/measure_store.hpp"
#include "../src/doctor/owner.hpp"
#include "../src/doctor/section.hpp"
#include "../src/doctor/sysinfo.hpp"
#include "../src/doctor/text.hpp"
#include "../src/doctor/verdict.hpp"
#include "../src/doctor/view.hpp"
#include "check.hpp"

using namespace ntj::doctor;

#ifdef _WIN32
#define NTJ_PROCESSOR_WINDOW "Task Manager"
#elif defined(__APPLE__)
#define NTJ_PROCESSOR_WINDOW "Activity Monitor"
#else
#define NTJ_PROCESSOR_WINDOW "the system monitor"
#endif

static bool contains(const std::string &hay, const std::string &needle)
{
	return hay.find(needle) != std::string::npos;
}

// ------------------------------------------------------------------ json

static void test_json()
{
	json::Value v;
	std::string err;
	CHECK(json::parse(R"({"a":1,"b":[true,false,null,"x"],"c":{"d":-2.5e1}})", v, err));
	CHECK(v.is(json::Value::Type::Object));
	CHECK(v.get("a") && v.get("a")->is_int && v.get("a")->num == 1);
	CHECK(v.get("b") && v.get("b")->items.size() == 4);
	CHECK(v.get("c") && v.get("c")->get("d") && v.get("c")->get("d")->num == -25 && !v.get("c")->get("d")->is_int);
	CHECK(v.get("missing") == nullptr);

	// the last of two members of the same name counts
	CHECK(json::parse(R"({"a":1,"a":2})", v, err));
	CHECK(v.get("a")->num == 2);

	// text
	CHECK(json::parse(R"("a\"b\\c\n\u00e9\ud83d\ude00")", v, err));
	CHECK_STR(v.str, "a\"b\\c\n\xC3\xA9\xF0\x9F\x98\x80");

	// everything that must be refused
	const char *bad[] = {"",
			     "{",
			     "{\"a\":1,}",
			     "[1,2,]",
			     "{\"a\" 1}",
			     "{'a':1}",
			     "[1] x",
			     "01",
			     "1.",
			     "-",
			     "tru",
			     "\"abc",
			     "\"a\x01\"",
			     "\"\\ud83d\"",
			     "\"\\ude00\"",
			     "\"\\x\"",
			     "\"\xff\"",
			     "\"\xC0\xAF\"",
			     "1e999",
			     "// c\n1"};
	for (const char *b : bad) {
		bool ok = json::parse(b, v, err);
		CHECK(!ok);
		if (ok)
			std::printf("  accepted: %s\n", b);
		CHECK(!err.empty() || ok);
	}

	// depth
	std::string deep;
	for (int i = 0; i < 10; i++)
		deep += "[";
	for (int i = 0; i < 10; i++)
		deep += "]";
	CHECK(!json::parse(deep, v, err));
	std::string ok_depth;
	for (int i = 0; i < 8; i++)
		ok_depth += "[";
	for (int i = 0; i < 8; i++)
		ok_depth += "]";
	CHECK(json::parse(ok_depth, v, err));

	// number of values
	std::string many = "[";
	for (int i = 0; i < 5000; i++)
		many += i ? ",1" : "1";
	many += "]";
	CHECK(!json::parse(many, v, err));

	CHECK_STR(json::quote("a\"b\n\x01"), "\"a\\\"b\\n\\u0001\"");
}

// ------------------------------------------------------------------ text

static void test_text()
{
	CHECK(valid_utf8("abc \xC3\xA9"));
	CHECK(!valid_utf8("\xC3"));
	CHECK(!valid_utf8("\xED\xA0\x80")); // a surrogate

	CHECK_STR(clean_text("  a \t b\n\n<b>c</b>  ", 100), "a b (b)c(/b)");
	CHECK_STR(clean_text("abcdef", 3), "abc");
	CHECK_STR(clean_text("ab\xC3\xA9", 3), "ab"); // does not cut a character
	CHECK_STR(clean_text("a\xff" "b", 10), "a b");
	CHECK_STR(clean_text("a\x01\x7f" "b", 10), "a b");
	CHECK_STR(clean_text("", 10), "");

	// privacy
	CHECK_STR(redact("stream to rtmp://live.example.com/app/abc123"), "stream to [address]");
	CHECK_STR(redact("see (srt://10.1.2.3:9999?x=1)."), "see ([address]).");
	CHECK_STR(redact("phone at 192.168.1.20 and 10.0.0.5:8080 ok"), "phone at [address] and [address] ok");
	CHECK_STR(redact("OBS 33.0.3 on Windows 10.0.19045 at 1.5 Mbps"), "OBS 33.0.3 on Windows 10.0.19045 at 1.5 Mbps");
	CHECK_STR(redact("300.1.1.1 is not an address"), "300.1.1.1 is not an address");
	CHECK_STR(redact("link fe80::1 up"), "link [address] up");
	CHECK_STR(redact("at 12:30:45 today"), "at 12:30:45 today");
	CHECK_STR(redact("Stream key: live_123456789_abcdefghijklmnop"), "Stream key: [hidden]");
	CHECK_STR(redact("key=abcdef"), "key=[hidden]");
	CHECK_STR(redact("password = hunter2 ok"), "password = [hidden] ok");
	CHECK_STR(redact("Wi-Fi: HomeNet5G is slow"), "Wi-Fi: [hidden] is slow");
	CHECK_STR(redact("SSID:Cafe"), "SSID:[hidden]");
	CHECK_STR(redact("user: bob on host: PC-BOB"), "user: [hidden] on host: [hidden]");
	CHECK_STR(redact("a key frame every 2 seconds"), "a key frame every 2 seconds");
	CHECK_STR(redact("mail me@example.com now"), "mail [email] now");
	CHECK_STR(redact("in C:\\Users\\bob\\Videos\\x.mp4 and D:/rec"), "in C:\\...");
	CHECK_STR(redact("in D:/rec"), "in D:\\...");
	CHECK_STR(redact("in /home/bob/Videos"), "in /home/[user]/...");
	CHECK_STR(redact("in /Users/amy/x"), "in /Users/[user]/...");
	CHECK_STR(redact("in /root/y and /mnt/rec"), "in /root/y and /mnt/rec"); // no name in it
	CHECK_STR(redact("token abcdefghij1234567890abcdefghij12"), "token [hidden]");
	CHECK_STR(redact("abcdefghij1234567890abcdefghij12"), "[hidden]");
	CHECK_STR(redact("plain text stays"), "plain text stays");
	// a folder with a space in the user name does not leave the surname behind
	CHECK_STR(redact("Cannot write in C:\\Users\\Budi Santoso\\Videos is full"), "Cannot write in C:\\...");
	CHECK(!contains(redact("Cannot write in C:\\Users\\Budi Santoso\\Videos. Choose another."), "Santoso"));
	CHECK(!contains(redact("folder C:\\Users\\Budi Santoso failed"), "Santoso"));
	CHECK_STR(redact("folder 'C:\\Users\\Budi Santoso\\x y' failed"), "folder 'C:\\...' failed");
	CHECK_STR(redact("in /home/Budi Santoso/Videos is full"), "in /home/[user]/...");
	CHECK_STR(redact("on \\\\PC-NAME\\share\\x ok"), "on \\\\...");
	CHECK_STR(redact("path=C:\\Users\\bob"), "path=C:\\...");
	CHECK(!contains(redact("note C:\\My Recordings\\2026 Show\\a.mp4 done"), "Show"));
	// folders with two or more spaces in them: nothing of the path is left, whatever the words in it
	CHECK_STR(redact("C:\\Users\\Budi\\OneDrive - Gereja Contoh\\Videos"), "C:\\...");
	CHECK_STR(redact("Cannot write to C:\\Users\\Budi\\OneDrive - Gereja Contoh\\Videos"), "Cannot write to C:\\...");
	CHECK_STR(redact("C:\\Users\\Budi Santoso Putra\\OneDrive - Gereja Contoh\\Videos\\2026 Show"), "C:\\...");
	for (const char *leak : {"Gereja", "Contoh", "Santoso", "Putra", "Budi", "Show", "Sunday", "Church"}) {
		CHECK(!contains(redact("Full: C:\\Users\\Budi Santoso Putra\\OneDrive - Gereja Contoh\\Videos\\2026 Show"), leak));
		CHECK(!contains(redact("Full: D:/My Church Folder/Sunday Service Recordings 2026/Cam 1 is full"), leak));
		CHECK(!contains(redact("on \\\\PC-BUDI\\Gereja Contoh Share\\Videos ok"), leak));
		CHECK(!contains(redact("in /home/budi/OneDrive - Gereja Contoh/Videos/Sunday Service"), leak));
		CHECK(!contains(redact("in /Users/budi/Movies/Gereja Contoh/Sunday Service"), leak));
	}
	CHECK_STR(redact("on \\\\PC-BUDI\\Gereja Contoh Share\\Videos ok"), "on \\\\...");
	CHECK_STR(redact("in /home/budi/OneDrive - Gereja Contoh/Videos/Sunday Service"), "in /home/[user]/...");
	// in quotes the path ends at the closing quote, and the rest of the text stays
	CHECK_STR(redact("folder \"C:\\Users\\Budi\\OneDrive - Gereja Contoh\\Videos\" failed"), "folder \"C:\\...\" failed");
	CHECK_STR(redact("folder '/home/budi/My Videos/Gereja Contoh' failed"), "folder '/home/[user]/...' failed");
	CHECK_STR(redact("folder '\\\\PC-BUDI\\Gereja Contoh Share' failed"), "folder '\\\\...' failed");
	// a quote that is never closed takes the rest
	CHECK_STR(redact("folder 'C:\\Users\\Budi\\Gereja Contoh"), "folder 'C:\\...");
	// an Instagram key has ? and & in it; an address can sit inside a word
	CHECK_STR(redact("Instagram refused 17900000000000000?s_bl=1&s_sw=0&s_vt=ig&a=AbxDEFGH12345678"), "Instagram refused [hidden]");
	CHECK_STR(redact("url=rtmp://h.io/a/KEY"), "url=[address]");
	CHECK(!contains(redact("url=rtmp://host.example/live2/KEY1"), "host.example")); // long: hidden as a key
	CHECK_STR(redact("ip=192.168.1.20 and (10.0.0.2:8080)"), "ip=[address] and ([address])");
	CHECK_STR(redact("v=33.0.3.1x"), "v=33.0.3.1x"); // not an address: a letter follows
	CHECK_STR(redact("Impact of NTJ Capture, 1 encoder x264 ultrafast, 320x180 at 30 fps"), "Impact of NTJ Capture, 1 encoder x264 ultrafast, 320x180 at 30 fps");
	// idempotent
	std::string once = redact("rtmp://a.b/c key: zzz C:\\Users\\x 1.2.3.4");
	CHECK_STR(redact(once), once);
	once = redact("a C:\\Users\\Budi Santoso\\Videos b /home/Budi Santoso/x c url=rtmp://h/k ip=1.2.3.4");
	CHECK_STR(redact(once), once);
	once = redact("in /home/budi/OneDrive - Gereja Contoh/Videos and \\\\PC-BUDI\\Gereja Contoh");
	CHECK_STR(redact(once), once);
	once = redact("folder '/home/budi/My Videos' failed and \"C:\\Users\\Budi\\Gereja Contoh\" too");
	CHECK_STR(redact(once), once);
	// an already shortened network path is left alone (it used to cut the rest of the text), in the middle too
	CHECK_STR(redact("Cannot write to \\\\... and then more"), "Cannot write to \\\\... and then more");
	once = redact("Cannot write to \\\\PC-BUDI\\Share\\Videos\nnext line\nC:\\Users\\Budi\\x\nlast");
	CHECK_STR(once, "Cannot write to \\\\...\nnext line\nC:\\...\nlast");
	CHECK_STR(redact(once), once);
	CHECK_STR(redact("/home/budi/My Videos\nlast"), "/home/[user]/...\nlast");
	// a "..." that is the start of a name is not a shortened path
	CHECK(!contains(redact("on \\\\...secret\\share ok"), "secret"));
	CHECK(!contains(redact("in C:\\...secret\\x ok"), "secret"));

	CHECK_STR(drive_of("C:\\Users\\bob\\Videos"), "C:");
	CHECK_STR(drive_of("d:/rec"), "D:");
	CHECK_STR(drive_of("/home/x"), "/");
	CHECK_STR(drive_of("relative/path"), "");
	// network paths in both forms are no drive
	CHECK_STR(drive_of("\\\\PC-BOB\\Folder Name\\Videos"), "");
	CHECK_STR(drive_of("//PC-BOB/Folder Name/Videos"), "");
	// network paths with forward slashes, as Qt gives them, are hidden like \\server\share, with spaces in the names too
	for (const char *leak : {"PC-BOB", "Folder", "Name", "Videos"}) {
		CHECK(!contains(redact("Cannot write to //PC-BOB/Folder Name/Videos"), leak));
		CHECK(!contains(redact("folder '//PC-BOB/Folder Name/Videos' failed"), leak));
	}
	CHECK_STR(redact("Cannot write to //PC-BOB/Folder Name/Videos\nnext line"), "Cannot write to //...\nnext line");
	CHECK_STR(redact("folder '//PC-BOB/Folder Name' failed"), "folder '//...' failed");
	CHECK_STR(redact(redact("on //PC-BOB/share/x ok")), redact("on //PC-BOB/share/x ok")); // an already shortened path is left alone
	CHECK_STR(redact("Cannot write to //... and then more"), "Cannot write to //... and then more");
	CHECK(!contains(redact("on //...secret/share ok"), "secret"));
	// what is not a network path stays: a comment marker followed by a space
	CHECK_STR(redact("a // b"), "a // b");

	// an apostrophe inside a folder name does not end a single-quoted path
	CHECK_STR(redact("folder 'C:\\Users\\O'Brien\\Videos' failed"), "folder 'C:\\...' failed");
	CHECK_STR(redact("folder 'D:\\Rec\\Bob's Church\\Videos' failed"), "folder 'D:\\...' failed");
	CHECK_STR(redact("folder '\\\\PC-O'BOB\\Share' failed"), "folder '\\\\...' failed");
	CHECK_STR(redact("folder '//PC-O'BOB/Share' failed"), "folder '//...' failed");
	CHECK_STR(redact(redact("folder 'C:\\Users\\O'Brien\\Videos' failed")), "folder 'C:\\...' failed");
	for (const char *leak : {"Brien", "Church", "Videos", "BOB"})
		CHECK(!contains(redact("a 'C:\\Users\\O'Brien\\Videos' b 'D:\\Bob's Church\\x' c 'E:\\x\\BOB'"), leak));
	// ... while an ordinary closing apostrophe still ends it
	CHECK_STR(redact("'C:\\Users\\Bob' failed and 'D:\\x' too"), "'C:\\...' failed and 'D:\\...' too");
	CHECK_STR(redact("failed ('C:\\Users\\Bob')."), "failed ('C:\\...').");
	CHECK_STR(drive_of(""), "");

	CHECK(is_software_renderer("Microsoft Basic Render Driver"));
	CHECK(is_software_renderer("llvmpipe (LLVM 17.0.6, 256 bits)"));
	CHECK(is_software_renderer("Microsoft WARP"));
	CHECK(is_software_renderer("Direct3D WARP"));
	CHECK(is_software_renderer("SwiftShader Device"));
	CHECK(!is_software_renderer("NVIDIA GeForce RTX 3060"));
	CHECK(!is_software_renderer("Intel(R) UHD Graphics 630"));
	CHECK(!is_software_renderer("Awarpath Graphics")); // not the word WARP

	CHECK_STR(fmt_number(12.345, 1), "12.3");
	CHECK_STR(fmt_number(12.6, 0), "13");
	CHECK_STR(fmt_rate(640), "640 kbps");
	CHECK_STR(fmt_rate(9800), "9.8 Mbps");
	CHECK_STR(fmt_rate(120000), "120 Mbps");
	CHECK_STR(fmt_size(812000), "812 MB");
	CHECK_STR(fmt_size(1.5e6), "1.5 GB");
	CHECK_STR(fmt_size(2.1e9), "2.1 TB");
	CHECK_STR(fmt_hours(0.75), "45 minutes");
	CHECK_STR(fmt_hours(3.5), "3.5 hours");
	CHECK_STR(fmt_hours(72), "3 days");
	CHECK_STR(fmt_hours(5000), "more than 100 days");
	CHECK_STR(fmt_percent(0.4), "under 1%");
	CHECK_STR(fmt_percent(12.4), "12%");
}

// ------------------------------------------------------------------ section

static Section sample_section()
{
	Section s;
	s.plugin = "vertical";
	s.plugin_version = "0.2.0";
	s.state = "Not live. 2 destinations are set up.";
	Workload w;
	w.kind = Kind::Encode;
	w.label = "Vertical picture";
	w.count = 1;
	w.width = 720;
	w.height = 1280;
	w.fps = 30;
	w.encoder = Encoder::X264;
	w.preset = "veryfast";
	w.threads = 2;
	w.bitrate_kbps = 4500;
	w.active = false;
	s.workloads.push_back(w);
	Workload c;
	c.kind = Kind::Compose;
	c.label = "Cut from the program";
	c.width = 720;
	c.height = 1280;
	c.fps = 30;
	s.workloads.push_back(c);
	s.network_up_kbps = 9000;
	s.disk_kb_per_s = 0;
	s.disk_path = "D:\\Streams";
	s.measured_cpu_cores = 0.75;
	s.notes.push_back({Level::Ok, "One encoder serves both destinations."});
	s.notes.push_back({Level::Warning, "Upload is tight."});
	return s;
}

static void test_section()
{
	CHECK(is_known_plugin("mcam") && is_known_plugin("vertical") && is_known_plugin("capture"));
	CHECK(!is_known_plugin("other") && !is_known_plugin(""));
	CHECK_EQ(known_plugins().size(), static_cast<size_t>(3));
	CHECK_STR(known_plugins()[0], "mcam");

	// writer and reader agree
	Section s = sample_section();
	ParseResult r = parse_section(section_to_json(s), "vertical");
	CHECK(r.ok);
	CHECK(r.problems.empty());
	CHECK_STR(r.section.plugin_version, "0.2.0");
	CHECK_STR(r.section.state, s.state);
	CHECK_EQ(r.section.workloads.size(), static_cast<size_t>(2));
	CHECK(r.section.workloads[0].encoder == Encoder::X264);
	CHECK_STR(r.section.workloads[0].preset, "veryfast");
	CHECK_EQ(r.section.workloads[0].threads, 2);
	CHECK_EQ(r.section.workloads[0].bitrate_kbps, 4500);
	CHECK(r.section.workloads[1].kind == Kind::Compose);
	CHECK(r.section.workloads[1].encoder == Encoder::None);
	// the optional settings are not written when not set, and old readers ignore them anyway
	CHECK(!contains(section_to_json(s), "rate_control") && !contains(section_to_json(s), "fallback"));
	CHECK(r.section.workloads[0].rate_control.empty() && r.section.workloads[0].quality == 0 &&
	      r.section.workloads[0].bframes == -1 && r.section.workloads[0].profile.empty() &&
	      r.section.workloads[0].fallback_encoder == Encoder::None && r.section.workloads[0].fallback_preset.empty());
	{
		Section more = sample_section();
		Workload &mw = more.workloads[0];
		mw.rate_control = "crf";
		mw.quality = 20;
		mw.bframes = 0;
		mw.profile = "high";
		mw.fallback_encoder = Encoder::X264;
		mw.fallback_preset = "ultrafast";
		ParseResult mr = parse_section(section_to_json(more), "vertical");
		CHECK(mr.ok && mr.problems.empty());
		const Workload &back = mr.section.workloads[0];
		CHECK_STR(back.rate_control, "crf");
		CHECK_EQ(back.quality, 20);
		CHECK_EQ(back.bframes, 0);
		CHECK_STR(back.profile, "high");
		CHECK(back.fallback_encoder == Encoder::X264);
		CHECK_STR(back.fallback_preset, "ultrafast");
		CHECK_EQ(mr.section.contract, 1); // old readers ignore them; the contract stays 1
		// "none": the plugin takes no fallback
		more.workloads[0].no_fallback = true;
		CHECK(contains(section_to_json(more), "\"fallback_encoder\":\"none\""));
		mr = parse_section(section_to_json(more), "vertical");
		CHECK(mr.ok && mr.problems.empty() && mr.section.workloads[0].no_fallback &&
		      mr.section.workloads[0].fallback_encoder == Encoder::None);
		CHECK(!parse_section(section_to_json(sample_section()), "vertical").section.workloads[0].no_fallback);
		// wrong values leave a field out, not the section; a rate control in capitals is accepted
		mr = parse_section(R"({"plugin":"vertical","contract":1,"workloads":[{"kind":"encode","rate_control":"vbr9","quality":500,
		                      "bframes":-2,"profile":"hi gh!","fallback_encoder":"cuda","fallback_preset":"x y"},
		                      {"kind":"encode","rate_control":"CRF","quality":23,"bframes":2}]})",
				   "vertical");
		CHECK(mr.ok && mr.section.workloads.size() == 2);
		const Workload &bad = mr.section.workloads[0];
		CHECK(bad.rate_control.empty() && bad.quality == 0 && bad.bframes == -1 && bad.profile.empty() &&
		      bad.fallback_encoder == Encoder::None && bad.fallback_preset.empty());
		CHECK(mr.problems.size() >= 6);
		CHECK_STR(mr.section.workloads[1].rate_control, "crf");
		CHECK(mr.section.workloads[1].quality == 23 && mr.section.workloads[1].bframes == 2);
	}
	CHECK(r.section.network_up_kbps == 9000);
	CHECK_STR(r.section.disk_path, "D:\\Streams");
	CHECK(r.section.measured_cpu_cores && std::fabs(*r.section.measured_cpu_cores - 0.75) < 1e-9);
	CHECK_EQ(r.section.notes.size(), static_cast<size_t>(2));
	CHECK(r.section.notes[1].level == Level::Warning);

	// measured_cpu_cores absent means not running
	s.measured_cpu_cores.reset();
	r = parse_section(section_to_json(s), "vertical");
	CHECK(r.ok && !r.section.measured_cpu_cores);

	// what is refused as a whole
	CHECK(!parse_section("", "vertical").ok);
	CHECK(!parse_section("not json", "vertical").ok);
	CHECK(!parse_section("[1]", "vertical").ok);
	CHECK(!parse_section(section_to_json(sample_section()), "capture").ok); // another plugin than asked
	CHECK(!parse_section(R"({"plugin":"vertical"})", "vertical").ok);        // no contract
	CHECK(!parse_section(R"({"plugin":"vertical","contract":"1"})", "vertical").ok);
	CHECK(!parse_section(R"({"plugin":"vertical","contract":0})", "vertical").ok);
	CHECK(!parse_section(R"({"plugin":"vertical","contract":1.5})", "vertical").ok);
	CHECK(!parse_section(R"({"plugin":"vertical","contract":1000000})", "vertical").ok);
	CHECK(!parse_section(R"({"plugin":7,"contract":1})", "vertical").ok);
	std::string big = R"({"plugin":"vertical","contract":1,"state":")" + std::string(70000, 'x') + "\"}";
	CHECK(!parse_section(big, "vertical").ok);
	CHECK(parse_section(R"({"plugin":"vertical","contract":1})", "vertical").ok);

	// a newer contract is read as far as this reader knows it; unknown fields are ignored
	r = parse_section(R"({"plugin":"vertical","contract":2,"state":"hi","future":{"x":[1,2]},
	                      "workloads":[{"kind":"encode","future":1,"width":640,"height":360,"fps":30}]})",
			  "vertical");
	CHECK(r.ok);
	CHECK_EQ(r.section.contract, 2);
	CHECK_EQ(r.section.workloads.size(), static_cast<size_t>(1));
	CHECK_EQ(r.section.workloads[0].width, 640);

	// wrong types and ranges leave a field out, not the section
	r = parse_section(R"({"plugin":"vertical","contract":1,"state":5,"network_up_kbps":"fast","disk_kb_per_s":-3,
	                      "network_down_kbps":1e12,"measured_cpu_cores":-1,"plugin_version":[],
	                      "workloads":[{"kind":"encode","width":"big","height":999999,"fps":-1,"count":1000,
	                                    "encoder":"magic","threads":1.5,"bitrate_kbps":null,"active":"yes"}]})",
			  "vertical");
	CHECK(r.ok);
	CHECK_STR(r.section.state, "");
	CHECK(!r.section.network_up_kbps && !r.section.network_down_kbps && r.section.disk_kb_per_s == 0);
	CHECK(!r.section.measured_cpu_cores);
	CHECK_EQ(r.section.workloads.size(), static_cast<size_t>(1));
	const Workload &w = r.section.workloads[0];
	CHECK(w.width == 0 && w.height == 0 && w.fps == 0 && w.count == 1 && w.encoder == Encoder::None && !w.active);
	CHECK_EQ(w.threads, 2); // 1.5 is rounded; it is in range
	CHECK(r.problems.size() >= 8);

	// a workload without a known kind is dropped; so is a note without level or text
	r = parse_section(R"({"plugin":"mcam","contract":1,"workloads":[{"kind":"fly"},{"width":1},5,{"kind":"receive"}],
	                      "notes":[{"level":"loud","text":"x"},{"level":"ok"},{"level":"ok","text":""},
	                               {"level":"advice","text":"fine"},"x"]})",
			  "mcam");
	CHECK(r.ok);
	CHECK_EQ(r.section.workloads.size(), static_cast<size_t>(1));
	CHECK(r.section.workloads[0].kind == Kind::Receive);
	CHECK_EQ(r.section.notes.size(), static_cast<size_t>(1));
	CHECK_STR(r.section.notes[0].text, "fine");

	// sizes of lists and texts
	std::string wl = R"({"plugin":"capture","contract":1,"workloads":[)";
	for (int i = 0; i < 40; i++)
		wl += std::string(i ? "," : "") + R"({"kind":"canvas"})";
	wl += R"(],"notes":[)";
	for (int i = 0; i < 40; i++)
		wl += std::string(i ? "," : "") + R"({"level":"ok","text":"n"})";
	wl += "]}";
	r = parse_section(wl, "capture");
	CHECK(r.ok);
	CHECK_EQ(r.section.workloads.size(), kMaxWorkloads);
	CHECK_EQ(r.section.notes.size(), kMaxNotes);

	r = parse_section(R"({"plugin":"capture","contract":1,"state":")" + std::string(1000, 'y') + R"(","notes":[{"level":"ok","text":")" +
				  std::string(1000, 'z') + R"("}],"workloads":[{"kind":"encode","label":")" + std::string(500, 'l') +
				  R"(","preset":"x y"}]})",
			  "capture");
	CHECK(r.ok);
	CHECK(r.section.state.size() <= kMaxState);
	CHECK(r.section.notes[0].text.size() <= kMaxNote);
	CHECK(r.section.workloads[0].label.size() <= kMaxLabel);
	CHECK_STR(r.section.workloads[0].preset, ""); // odd characters

	// markup and control characters in text are made harmless
	r = parse_section(R"({"plugin":"capture","contract":1,"state":"<b>hi</b>\u0001\n there"})", "capture");
	CHECK_STR(r.section.state, "(b)hi(/b) there");

	CHECK(parse_kind("encode") && !parse_kind("Encode"));
	CHECK(parse_encoder("amf") && !parse_encoder("") && !parse_encoder("cuda"));
}

// ------------------------------------------------------------------ owner

static void test_owner()
{
	using Offers = std::vector<std::pair<std::string, int>>;
	CHECK_STR(choose_owner({}), "");
	CHECK_STR(choose_owner(Offers{{"capture", 1}}), "capture");
	CHECK_STR(choose_owner(Offers{{"vertical", 1}, {"capture", 1}}), "vertical");
	CHECK_STR(choose_owner(Offers{{"capture", 1}, {"vertical", 1}, {"mcam", 1}}), "mcam"); // a tie: the order decides
	CHECK_STR(choose_owner(Offers{{"mcam", 1}, {"vertical", 2}, {"capture", 1}}), "vertical");
	CHECK_STR(choose_owner(Offers{{"mcam", 1}, {"vertical", 2}, {"capture", 3}}), "capture");
	CHECK_STR(choose_owner(Offers{{"capture", 3}, {"vertical", 3}}), "vertical");
	CHECK_STR(choose_owner(Offers{{"other", 9}, {"mcam", 1}}), "mcam"); // unknown names do not count
	CHECK_STR(choose_owner(Offers{{"mcam", 0}, {"vertical", -4}}), "");
}

// ------------------------------------------------------------------ encoders

static void test_encoders()
{
	CHECK_STR(obs_encoder_id(Encoder::X264), "obs_x264");
	CHECK_STR(obs_encoder_id(Encoder::QuickSync), "obs_qsv11_soft_v2");
	CHECK_STR(obs_encoder_id(Encoder::Nvenc), "obs_nvenc_h264_soft");
	CHECK_STR(obs_encoder_id(Encoder::Amf), "h264_fallback_amf");
	CHECK_STR(obs_encoder_id(Encoder::None), "");
	CHECK(encoder_from_obs_id("obs_qsv11_soft_v2") == Encoder::QuickSync);
	CHECK(encoder_from_obs_id("nope") == Encoder::None);
	CHECK(is_hardware(Encoder::Nvenc) && !is_hardware(Encoder::X264));

	CHECK_STR(stream_encoder_title("obs_x264"), "x264");
	CHECK_STR(stream_encoder_title("x264_lowcpu"), "x264");
	CHECK_STR(stream_encoder_title("jim_nvenc"), "NVIDIA NVENC");
	CHECK_STR(stream_encoder_title("obs_qsv11"), "Intel Quick Sync");
	CHECK_STR(stream_encoder_title("h264_texture_amf"), "AMD AMF");
	CHECK_STR(stream_encoder_title("amd"), "AMD AMF");
	CHECK_STR(stream_encoder_title("apple_h264"), "apple_h264");

	auto find = [](const EncoderSettings &s, const std::string &k) -> std::string {
		for (auto &kv : s.strings) {
			if (kv.first == k)
				return kv.second;
		}
		return "<none>";
	};
	auto number = [](const EncoderSettings &s, const std::string &k) -> long long {
		for (auto &kv : s.ints) {
			if (kv.first == k)
				return kv.second;
		}
		return -999;
	};
	EncoderSettings x = encoder_settings(Encoder::X264, "veryfast", make_setup("", 0, -1, "", 2, 4500));
	CHECK_STR(find(x, "preset"), "veryfast");
	CHECK_STR(find(x, "x264opts"), "threads=2");
	CHECK_STR(find(x, "rate_control"), "CBR");
	CHECK_EQ(number(x, "bitrate"), 4500);
	CHECK_STR(find(x, "profile"), "<none>"); // nothing is set that the plugin did not say
	CHECK_EQ(number(x, "bf"), -999);
	CHECK_STR(find(encoder_settings(Encoder::X264, "", make_setup("", 0, -1, "", 0, 0)), "preset"), "veryfast");
	CHECK_EQ(number(encoder_settings(Encoder::X264, "", make_setup("", 0, -1, "", 0, 0)), "bitrate"), 6000);
	CHECK_STR(find(encoder_settings(Encoder::X264, "fast", make_setup("", 0, -1, "", 0, 0)), "x264opts"), "<none>");
	CHECK_STR(find(encoder_settings(Encoder::QuickSync, "TU7", make_setup("", 0, -1, "", 0, 1000)), "target_usage"), "TU7");
	CHECK_STR(find(encoder_settings(Encoder::Nvenc, "", make_setup("", 0, -1, "", 0, 1000)), "preset"), "p3");
	CHECK_STR(find(encoder_settings(Encoder::Nvenc, "", make_setup("", 0, -1, "", 0, 1000)), "rate_control"), "cbr");
	CHECK_STR(find(encoder_settings(Encoder::Amf, "", make_setup("", 0, -1, "", 0, 1000)), "preset"), "speed");

	// what the capture plugin really sets: constant quality, no B-frames, profile high, one thread
	EncoderSettings crf = encoder_settings(Encoder::X264, "ultrafast", make_setup("crf", 20, 0, "High", 1, 6000));
	CHECK_STR(find(crf, "rate_control"), "CRF");
	CHECK_EQ(number(crf, "crf"), 20);
	CHECK_EQ(number(crf, "bitrate"), -999); // not for constant quality
	CHECK_EQ(number(crf, "bf"), 0);
	CHECK_STR(find(crf, "profile"), "high");
	CHECK_STR(find(crf, "x264opts"), "threads=1");
	// what the capture plugin sets for x264: "threads=1 qp=21", a constant quantizer without CRF's lookahead
	EncoderSettings xqp = encoder_settings(Encoder::X264, "ultrafast", make_setup("cqp", 21, 0, "high", 1, 0));
	CHECK_STR(find(xqp, "x264opts"), "threads=1 qp=21");
	CHECK_STR(find(xqp, "rate_control"), "CRF");
	CHECK_STR(find(encoder_settings(Encoder::X264, "ultrafast", make_setup("cqp", 21, 0, "high", 0, 0)), "x264opts"), "qp=21");
	CHECK_STR(find(encoder_settings(Encoder::X264, "ultrafast", make_setup("cqp", 0, 0, "high", 0, 0)), "x264opts"), "<none>");
	CHECK_STR(find(encoder_settings(Encoder::X264, "ultrafast", make_setup("crf", 21, 0, "high", 1, 0)), "x264opts"), "threads=1");
	CHECK(!(make_setup("cqp", 21, 0, "", 1, 0) == make_setup("crf", 21, 0, "", 1, 0)));
	// the hardware encoders do not get x264 options
	CHECK_STR(find(encoder_settings(Encoder::Nvenc, "p1", make_setup("cqp", 21, 0, "", 1, 0)), "x264opts"), "<none>");
	// the size that OBS scales its own stream to
	{
		int w = 0, h = 0;
		CHECK(rescale_size(2, "1280x720", w, h) && w == 1280 && h == 720);
		w = h = 0;
		CHECK(!rescale_size(0, "1280x720", w, h) && w == 0 && h == 0); // filter off: RescaleRes is only a leftover
		for (const char *bad : {"", "x", "1280x", "x720", "1280", "12a0x720", "1280x720x1", "0x0", "99999x720", "-1280x720", "1280 x 720"})
			CHECK(!rescale_size(1, bad, w, h));
		CHECK(w == 0 && h == 0);
	}
	EncoderSettings icq = encoder_settings(Encoder::QuickSync, "TU7", make_setup("icq", 22, 0, "high", 0, 0));
	CHECK_STR(find(icq, "rate_control"), "ICQ");
	CHECK_EQ(number(icq, "icq_quality"), 22);
	CHECK_EQ(number(icq, "bframes"), 0);
	EncoderSettings cqp = encoder_settings(Encoder::Nvenc, "p1", make_setup("cqp", 23, 0, "high", 0, 0));
	CHECK_STR(find(cqp, "rate_control"), "cqp");
	CHECK_EQ(number(cqp, "cqp"), 23);
	CHECK_EQ(number(cqp, "bf"), 0);
	CHECK_STR(find(encoder_settings(Encoder::Amf, "speed", make_setup("cqp", 23, -1, "", 0, 0)), "rate_control"), "CQP");

	// the setup that keys a measurement: sloppy input is made the same
	CHECK(make_setup("", 0, -1, "", 0, 0) == make_setup("CBR", 30, -5, "", -1, 6000)); // cbr has no quality; 6000 is the default
	CHECK(make_setup("nonsense", 0, -1, "", 0, 0) == make_setup("cbr", 0, -1, "", 0, 0));
	CHECK(!(make_setup("crf", 20, 0, "", 1, 0) == make_setup("crf", 23, 0, "", 1, 0)));
	CHECK(!(make_setup("crf", 20, 0, "", 1, 0) == make_setup("cbr", 0, 0, "", 1, 6000)));
	CHECK(!(make_setup("crf", 20, 0, "", 1, 0) == make_setup("crf", 20, 2, "", 1, 0)));
	CHECK(!(make_setup("crf", 20, 0, "high", 1, 0) == make_setup("crf", 20, 0, "main", 1, 0)));
	CHECK(!(make_setup("crf", 20, 0, "", 1, 0) == make_setup("crf", 20, 0, "", 2, 0)));
	CHECK(!(make_setup("", 0, -1, "", 0, 4500) == make_setup("", 0, -1, "", 0, 6000)));
	CHECK(make_setup("crf", 20, 0, "", 1, 4500) == make_setup("crf", 20, 0, "", 1, 9000)); // a bitrate means nothing for crf
	CHECK_STR(setup_text(make_setup("", 0, -1, "", 0, 0)), "");
	CHECK_STR(setup_text(make_setup("crf", 20, 0, "", 1, 0)), "constant quality 20");

	// OBS's streamEncoder.json: only the preset (or target usage) and the bitrate are taken
	StreamEncoderFile f;
	CHECK(read_stream_encoder_file(R"({"bitrate":4500,"preset":"medium","rate_control":"CBR","key":"live_123456789_abcdefghijklmnop","server":"rtmp://a.b/c"})", f));
	CHECK_STR(f.preset, "medium");
	CHECK_EQ(f.bitrate_kbps, 4500);
	f = StreamEncoderFile();
	CHECK(read_stream_encoder_file(R"({"target_usage":"TU4","bitrate":2500.0})", f));
	CHECK_STR(f.preset, "TU4");
	CHECK_EQ(f.bitrate_kbps, 2500);
	f = StreamEncoderFile();
	CHECK(read_stream_encoder_file(R"({"bitrate":"lots","preset":5})", f));
	CHECK_STR(f.preset, "");
	CHECK_EQ(f.bitrate_kbps, 0);
	CHECK(!read_stream_encoder_file("", f) && !read_stream_encoder_file("[1]", f) && !read_stream_encoder_file("not json", f));
}

// ------------------------------------------------------------------ estimate

static Workload vertical_encode(const char *preset = "veryfast", int w = 1080, int h = 1920, double fps = 30)
{
	Workload x;
	x.kind = Kind::Encode;
	x.label = "Vertical picture";
	x.width = w;
	x.height = h;
	x.fps = fps;
	x.encoder = Encoder::X264;
	x.preset = preset;
	x.bitrate_kbps = 6000;
	return x;
}

static void test_estimate()
{
	Context ctx;
	ctx.cores = 8;
	// 13 ms per megapixel: 13 * 2.0736 * 30 / 1000 = 0.809 cores of 8
	Cost c = estimate_workload(vertical_encode(), ctx);
	CHECK(c.known && !c.measured);
	CHECK(std::fabs(c.cores - 0.8087) < 0.001);
	CHECK(std::fabs(c.percent - 10.11) < 0.01);

	// count multiplies
	Workload two = vertical_encode();
	two.count = 2;
	CHECK(std::fabs(estimate_workload(two, ctx).cores - 1.6174) < 0.001);

	// a slower preset costs more, an unknown one is read as medium
	CHECK(estimate_workload(vertical_encode("slow"), ctx).cores > estimate_workload(vertical_encode("veryfast"), ctx).cores);
	CHECK(std::fabs(estimate_workload(vertical_encode("nonsense"), ctx).cores - estimate_workload(vertical_encode("medium"), ctx).cores) <
	      1e-9);

	// missing data gives an unknown cost, not zero
	CHECK(!estimate_workload(vertical_encode("veryfast", 0, 0, 30), ctx).known);
	CHECK(!estimate_workload(vertical_encode("veryfast", 1920, 1080, 0), ctx).known);
	Workload none = vertical_encode();
	none.count = 0;
	CHECK(!estimate_workload(none, ctx).known);

	// hardware encoders from memory still cost the copy
	Workload hw = vertical_encode();
	hw.encoder = Encoder::Nvenc;
	hw.preset = "p3";
	CHECK(std::fabs(estimate_workload(hw, ctx).cores - 2.5 * 2.0736 * 30 / 1000) < 1e-6);

	// a picture made in memory costs the same with and without a graphics card (about 2.5 ms for 1080x1920)
	Workload draw;
	draw.kind = Kind::Compose;
	draw.width = 1080;
	draw.height = 1920;
	draw.fps = 30;
	double on_gpu = estimate_workload(draw, ctx).cores;
	ctx.software_render = true;
	double soft = estimate_workload(draw, ctx).cores;
	CHECK(std::fabs(soft - on_gpu) < 1e-12);
	CHECK(std::fabs(on_gpu - 1.2 * 2.0736 * 30 / 1000) < 1e-9);
	// an extra canvas is really drawn by the renderer: far more on the processor, and at OBS's own rate
	Workload canvas = draw;
	canvas.kind = Kind::Canvas;
	canvas.fps = 30;
	double canvas_soft = estimate_workload(canvas, ctx).cores;
	ctx.software_render = false;
	double canvas_gpu = estimate_workload(canvas, ctx).cores;
	CHECK(canvas_soft > canvas_gpu * 20);
	ctx.obs_fps = 60;
	CHECK(std::fabs(estimate_workload(canvas, ctx).cores - canvas_gpu * 2) < 1e-9);
	CHECK(std::fabs(estimate_workload(draw, ctx).cores - on_gpu) < 1e-12); // a compose keeps its own rate
	ctx.obs_fps = 0;

	Workload rx;
	rx.kind = Kind::Receive;
	rx.width = 1920;
	rx.height = 1080;
	rx.fps = 30;
	CHECK(std::fabs(estimate_workload(rx, ctx).cores - 6.0 * 2.0736 * 30 / 1000) < 1e-6);
	rx.kind = Kind::Send; // measured: 0.29 of a thread for full NDI of 1920x1080 at 30
	CHECK(std::fabs(estimate_workload(rx, ctx).cores - 0.29) < 0.01);
	CHECK(parse_kind("send") == Kind::Send);

	// a measurement replaces the table; at the same size and rate it is "measured", at another it is calculated
	Measured m;
	Measurement item;
	item.encoder = Encoder::X264;
	item.preset = "veryfast";
	item.width = 1280;
	item.height = 720;
	item.fps = 30;
	item.works = true;
	item.core_ms_per_frame = 9.216; // 10 ms per megapixel
	m.items.push_back(item);
	ctx.measured = &m;
	Cost mc = estimate_workload(vertical_encode(), ctx);
	CHECK(!mc.measured && mc.scaled_width == 1280 && mc.scaled_height == 720);
	CHECK(std::fabs(mc.cores - 10.0 * 2.0736 * 30 / 1000) < 1e-6);
	Cost same = estimate_workload(vertical_encode("veryfast", 1280, 720, 30), ctx);
	CHECK(same.measured && same.scaled_width == 0);
	CHECK(!estimate_workload(vertical_encode("veryfast", 1280, 720, 60), ctx).measured); // another rate
	// not for another preset, not for another encoder, not when it did not work
	CHECK(!estimate_workload(vertical_encode("slow"), ctx).measured && estimate_workload(vertical_encode("slow"), ctx).scaled_width == 0);
	CHECK(!estimate_workload(hw, ctx).measured);
	m.items[0].works = false;
	CHECK(estimate_workload(vertical_encode(), ctx).scaled_width == 0 && !estimate_workload(vertical_encode(), ctx).measured);
	m.items[0].works = true;
	m.items[0].core_ms_per_frame = -1; // too small to measure
	CHECK(estimate_workload(vertical_encode(), ctx).scaled_width == 0 && !estimate_workload(vertical_encode(), ctx).measured);
	m.items[0].core_ms_per_frame = 9.216;
	// a measurement of another setting says nothing about this one: constant quality, B-frames, threads, bitrate
	{
		Workload crf20 = vertical_encode("veryfast", 1280, 720, 30);
		crf20.rate_control = "crf";
		crf20.quality = 20;
		crf20.bframes = 0;
		crf20.profile = "high";
		Cost not_same = estimate_workload(crf20, ctx);
		CHECK(!not_same.measured && not_same.scaled_width == 0); // the cbr measurement above is not used
		Measurement crf_item = item;
		crf_item.rate_control = "crf";
		crf_item.quality = 20;
		crf_item.bframes = 0;
		crf_item.profile = "high";
		crf_item.core_ms_per_frame = 4.608;
		m.items.push_back(crf_item);
		Cost now_same = estimate_workload(crf20, ctx);
		CHECK(now_same.measured && std::fabs(now_same.cores - 5.0 * 0.9216 * 30 / 1000) < 1e-6);
		Workload crf23 = crf20;
		crf23.quality = 23;
		CHECK(!estimate_workload(crf23, ctx).measured && estimate_workload(crf23, ctx).scaled_width == 0);
		Workload bf2 = crf20;
		bf2.bframes = 2;
		CHECK(!estimate_workload(bf2, ctx).measured && estimate_workload(bf2, ctx).scaled_width == 0);
		Workload threads1 = vertical_encode("veryfast", 1280, 720, 30);
		threads1.threads = 1;
		CHECK(!estimate_workload(threads1, ctx).measured && estimate_workload(threads1, ctx).scaled_width == 0);
		Workload lower_rate = vertical_encode("veryfast", 1280, 720, 30);
		lower_rate.bitrate_kbps = 2500;
		CHECK(!estimate_workload(lower_rate, ctx).measured && estimate_workload(lower_rate, ctx).scaled_width == 0);
		m.items.pop_back();
	}
	// a measurement of a size far from the wanted one is not scaled: a small picture costs more per pixel
	{
		Workload hd = vertical_encode("veryfast", 1920, 1080, 30); // 2.25 times the pixels of 1280x720
		CHECK(estimate_workload(hd, ctx).scaled_width == 1280);
		Workload full_hd_vertical_x2 = vertical_encode("veryfast", 2560, 1440, 30); // 4 times: still scaled
		CHECK(estimate_workload(full_hd_vertical_x2, ctx).scaled_width == 1280);
		Workload uhd = vertical_encode("veryfast", 3840, 2160, 30); // 9 times
		Cost far = estimate_workload(uhd, ctx);
		CHECK(far.scaled_width == 0 && !far.measured && std::fabs(far.cores - 13.0 * 8.2944 * 30 / 1000) < 1e-6);
		Workload tiny = vertical_encode("veryfast", 320, 180, 30); // 1/16
		Cost small = estimate_workload(tiny, ctx);
		CHECK(small.scaled_width == 0 && !small.measured && std::fabs(small.cores - 13.0 * 0.0576 * 30 / 1000) < 1e-6);
		Workload sd = vertical_encode("veryfast", 640, 360, 30); // exactly 1/4
		CHECK(estimate_workload(sd, ctx).scaled_width == 1280);
	}
	// the nearest size wins
	Measurement big = item;
	big.width = 1920;
	big.height = 1080;
	big.core_ms_per_frame = 2.0736 * 20.0;
	m.items.push_back(big);
	CHECK(std::fabs(estimate_workload(vertical_encode(), ctx).cores - 20.0 * 2.0736 * 30 / 1000) < 1e-6);

	// a hardware encoder whose trial failed here: the plugins take x264, so it is counted as x264
	Context failed;
	failed.cores = 8;
	failed.failed_hardware.push_back(Encoder::Nvenc);
	Cost fc = estimate_workload(hw, failed);
	CHECK(fc.fell_back && fc.fallback_encoder == Encoder::X264 && std::fabs(fc.cores - 13.0 * 2.0736 * 30 / 1000) < 1e-6);
	// without the plugin's word the preset is a guess, and the cost says so
	CHECK(fc.fallback_preset_assumed && fc.fallback_preset == "veryfast");
	CHECK(!estimate_workload(hw, ctx).fell_back);
	CHECK(!estimate_workload(vertical_encode(), failed).fell_back);
	// no fallback (an encoder chosen by hand): nothing is counted, and the cost says it will not start
	Workload hw_none = hw;
	hw_none.no_fallback = true;
	Cost nc = estimate_workload(hw_none, failed);
	CHECK(nc.known && nc.blocked && !nc.fell_back && nc.cores == 0 && nc.percent == 0);
	CHECK(!estimate_workload(hw_none, ctx).blocked); // the encoder works here
	Workload x264_none = vertical_encode();
	x264_none.no_fallback = true;
	CHECK(!estimate_workload(x264_none, failed).blocked); // x264 is never blocked
	{
		Section vs;
		vs.plugin = "vertical";
		vs.workloads = {hw_none, hw_none};
		PluginImpact vi = impact_of(vs, failed);
		CHECK(vi.cpu_percent == 0 && !vi.any_estimated && vi.blocked.size() == 1);
		CHECK_STR(vi.blocked[0].text, "NTJ Vertical is set to NVIDIA NVENC, which does not work on this PC, so it will not start");
		CHECK_STR(vi.blocked[0].action, "Choose Automatic as the encoder in NTJ Vertical.");
	}
	// the capture plugin falls back to ultrafast: 5 ms per megapixel instead of 13
	Workload hw_told = hw;
	hw_told.fallback_preset = "ultrafast";
	Cost told = estimate_workload(hw_told, failed);
	CHECK(told.fell_back && !told.fallback_preset_assumed && told.fallback_preset == "ultrafast");
	CHECK(std::fabs(told.cores - 5.0 * 2.0736 * 30 / 1000) < 1e-6);
	// a measurement is not used for a fallback, and what the plugin set for the hardware encoder does not carry over
	Measured fm;
	Measurement fitem;
	fitem.encoder = Encoder::X264;
	fitem.preset = "ultrafast";
	fitem.width = 1920;
	fitem.height = 1080;
	fitem.fps = 30;
	fitem.works = true;
	fitem.core_ms_per_frame = 50;
	fm.items.push_back(fitem);
	failed.measured = &fm;
	Cost not_measured = estimate_workload(hw_told, failed);
	CHECK(!not_measured.measured && not_measured.scaled_width == 0 && std::fabs(not_measured.cores - told.cores) < 1e-9);
	failed.measured = nullptr;
	// another fallback encoder is taken when it is there, and x264 when it failed too
	Workload hw_qsv = hw_told;
	hw_qsv.fallback_encoder = Encoder::QuickSync;
	hw_qsv.fallback_preset = "TU7";
	Cost qsv = estimate_workload(hw_qsv, failed);
	CHECK(qsv.fell_back && qsv.fallback_encoder == Encoder::QuickSync && qsv.fallback_preset == "TU7");
	CHECK(std::fabs(qsv.cores - 2.5 * 2.0736 * 30 / 1000) < 1e-6);
	failed.failed_hardware.push_back(Encoder::QuickSync);
	Cost both_gone = estimate_workload(hw_qsv, failed);
	CHECK(both_gone.fallback_encoder == Encoder::X264 && both_gone.fallback_preset_assumed && both_gone.fallback_preset == "veryfast");
	failed.failed_hardware.pop_back();

	// hyper-threading: 4 cores with 8 threads can do about 5 cores of work, not 8
	CHECK(processor_capacity(8, 4) == 5.0);
	CHECK(processor_capacity(4, 4) == 4.0);
	CHECK(processor_capacity(4, 0) == 4.0);
	CHECK(processor_capacity(2, 1) == 1.25);
	Context ht;
	ht.cores = 8;
	ht.physical_cores = 4;
	CHECK(std::fabs(estimate_workload(vertical_encode(), ht).percent - 0.8087 / 5.0 * 100) < 0.01);

	// a reading counts busy threads, not work: Windows fills whole cores first (4 cores, 8 threads, capacity 5)
	CHECK(std::fabs(work_percent(50, 8, 4) - 80) < 1e-9);  // 4 threads busy: 4 cores of 5
	CHECK(std::fabs(work_percent(57, 8, 4) - 82.8) < 0.1); // not 91
	CHECK(std::fabs(work_percent(75, 8, 4) - 90) < 1e-9);
	CHECK(std::fabs(work_percent(100, 8, 4) - 100) < 1e-9);
	CHECK(std::fabs(work_percent(25, 8, 4) - 40) < 1e-9);
	CHECK(std::fabs(work_percent(57, 4, 4) - 57) < 1e-9); // no hyper-threading: the reading itself
	CHECK(std::fabs(work_percent(57, 4, 0) - 57) < 1e-9); // physical cores not known
	CHECK(std::fabs(work_percent(60, 8, 7) - 60) < 1e-9); // capacity is all of the threads
	for (double use = 0; use <= 100; use += 5) {
		CHECK(work_percent(use, 8, 4) >= use - 1e-9 && work_percent(use, 8, 4) <= 100 + 1e-9);
		CHECK(work_percent(use + 1, 8, 4) >= work_percent(use, 8, 4) || use >= 100);
	}

	// savings
	Context plain;
	plain.cores = 8;
	std::vector<Saving> sv = savings_for(vertical_encode(), plain);
	bool found_size = false;
	for (const Saving &s : sv) {
		if (contains(s.text, "720x1280 instead of 1080x1920"))
			found_size = true;
	}
	CHECK(found_size);
	// 10.11% * (1 - 0.4444) = 5.6 points, shown as 6%
	CHECK(!sv.empty() && contains(sv[0].text, "Vertical picture: 720x1280 instead of 1080x1920 saves about 6% of the processor"));
	CHECK(sv.size() == 1); // veryfast and 30 fps leave nothing else to save

	std::vector<Saving> medium = savings_for(vertical_encode("medium", 1920, 1080, 60), plain);
	std::string all;
	for (const Saving &s : medium)
		all += s.text + "\n";
	CHECK(contains(all, "1280x720 instead of 1920x1080"));
	CHECK(contains(all, "30 frames per second instead of 60"));
	CHECK(contains(all, "preset veryfast instead of medium"));
	for (size_t i = 1; i < medium.size(); i++)
		CHECK(medium[i - 1].percent >= medium[i].percent);

	// hardware only when its trial worked
	CHECK(!contains(all, "instead of x264"));
	Context with_hw = plain;
	with_hw.usable_hardware.push_back(Encoder::QuickSync);
	std::string all_hw;
	for (const Saving &s : savings_for(vertical_encode("medium", 1920, 1080, 60), with_hw))
		all_hw += s.text + "\n";
	CHECK(contains(all_hw, "Intel Quick Sync instead of x264 (it works on this PC)"));

	// a canvas is not helped by fewer frames for the encoder: OBS draws it at its own rate
	Workload cv = vertical_encode("veryfast", 1920, 1080, 60);
	cv.kind = Kind::Canvas;
	cv.encoder = Encoder::None;
	std::string cvs;
	Context drawn_by_cpu = plain;
	drawn_by_cpu.software_render = true;
	for (const Saving &sv : savings_for(cv, drawn_by_cpu))
		cvs += sv.text + "\n";
	CHECK(contains(cvs, "1280x720 instead of 1920x1080"));
	CHECK(!contains(cvs, "frames per second"));

	// small pictures and little cost give no advice
	CHECK(savings_for(vertical_encode("ultrafast", 640, 360, 30), plain).empty());

	// portrait and landscape
	std::string land;
	for (const Saving &s : savings_for(vertical_encode("veryfast", 2560, 1440, 30), plain))
		land += s.text;
	CHECK(contains(land, "1280x720 instead of 2560x1440"));

	// impact of a section
	Section sec = sample_section();
	sec.plugin = "vertical";
	sec.workloads[0].width = 1080;
	sec.workloads[0].height = 1920;
	PluginImpact imp = impact_of(sec, plain);
	CHECK_EQ(imp.items.size(), static_cast<size_t>(2));
	CHECK(imp.cpu_percent > 10 && imp.any_estimated && !imp.any_measured && !imp.any_active);
	CHECK(std::fabs(imp.cpu_percent_planned - imp.cpu_percent) < 1e-9);
	CHECK(imp.up_kbps && *imp.up_kbps == 9000);
	CHECK(imp.has_encoders);
	CHECK_STR(imp.disk_drive, "D:");
	CHECK(imp.measured_percent && std::fabs(*imp.measured_percent - 0.75 / 8 * 100) < 1e-9);
	CHECK(!imp.any_measurable); // nothing in the context can be measured
	CHECK(!imp.savings.empty() && imp.savings.size() <= 4);
	sec.workloads[0].active = true;
	imp = impact_of(sec, plain);
	CHECK(imp.any_active && imp.cpu_percent_planned < imp.cpu_percent);
	// an upload that the plugin does not give is not guessed from the bitrates (a recording has one too), and 0 stays 0
	sec.workloads[0].count = 2;
	sec.workloads[0].bitrate_kbps = 3000;
	sec.network_up_kbps.reset();
	CHECK(!impact_of(sec, plain).up_kbps);
	sec.network_up_kbps = 0;
	CHECK(impact_of(sec, plain).up_kbps && *impact_of(sec, plain).up_kbps == 0);
	// the hint "press Measure this PC" only where a measurement could replace the estimate
	Context can = plain;
	can.measurable.push_back(Encoder::X264);
	CHECK(impact_of(sec, can).any_measurable);
	sec.workloads[0].encoder = Encoder::Nvenc; // cannot be measured
	sec.workloads[1].kind = Kind::Receive;
	CHECK(!impact_of(sec, can).any_measurable);
	// a hardware encoder that is in this OBS but whose trial failed is counted as its fallback, which no measurement
	// replaces: no hint to measure
	{
		Section hs;
		hs.plugin = "capture";
		Workload hq = vertical_encode("TU7", 1280, 720, 30);
		hq.encoder = Encoder::QuickSync;
		hs.workloads = {hq};
		Context failed_ctx = can;
		failed_ctx.measurable.push_back(Encoder::QuickSync);
		CHECK(impact_of(hs, failed_ctx).any_measurable && impact_of(hs, failed_ctx).items[0].can_measure);
		failed_ctx.failed_hardware.push_back(Encoder::QuickSync);
		PluginImpact fi = impact_of(hs, failed_ctx);
		CHECK(fi.items[0].cost.fell_back && !fi.items[0].can_measure && !fi.any_measurable && fi.any_estimated);
	}
}

// ------------------------------------------------------------------ verdict

static Model quiet_model()
{
	Model m;
	m.pc.cpu_name = "Test CPU";
	m.pc.cores = 8;
	m.pc.cpu_use_percent = 10;
	m.pc.mem_total_mb = 16000;
	m.pc.mem_free_mb = 8000;
	m.obs.version = "33.0.3";
	m.obs.base_width = m.obs.out_width = 1920;
	m.obs.base_height = m.obs.out_height = 1080;
	m.obs.fps = 60;
	m.obs.total_frames = 10000;
	m.obs.recent_frames = 10000;
	m.obs.recent_seconds = 166;
	for (Encoder e : {Encoder::X264, Encoder::QuickSync, Encoder::Nvenc, Encoder::Amf}) {
		EncoderInfo i;
		i.encoder = e;
		i.obs_id = obs_encoder_id(e);
		i.registered = e == Encoder::X264;
		m.encoders.push_back(i);
	}
	m.measured.cpu_name = m.pc.cpu_name;
	m.measured.obs_version = m.obs.version;
	return m;
}

static SectionEntry entry_of(const Section &s)
{
	SectionEntry e;
	e.plugin = s.plugin;
	e.ok = true;
	e.section = s;
	return e;
}

static Judgement judge_model(const Model &m)
{
	return build_view(m).judgement;
}

static void test_verdict()
{
	// nothing configured
	Model m = quiet_model();
	Judgement j = judge_model(m);
	CHECK(j.verdict == Verdict::Fine);
	CHECK(contains(j.advice, "Nothing is set up"));
	CHECK_STR(verdict_title(Verdict::Fine), "Fine");
	CHECK_STR(verdict_title(Verdict::Tight), "Tight");
	CHECK_STR(verdict_title(Verdict::TooMuch), "Too much for this PC");

	// a small load
	Section small = sample_section();
	small.notes.clear();
	m.sections.push_back(entry_of(small));
	j = judge_model(m);
	CHECK(j.verdict == Verdict::Fine);
	CHECK(j.projected_percent > 10 && j.projected_percent < 70);

	// what runs now is already in the use of the PC; what is planned is added
	Model busy = m;
	busy.pc.cpu_use_percent = 60;
	CHECK(j.verdict == Verdict::Fine);
	Section big = sample_section();
	big.notes.clear();
	big.workloads[0] = vertical_encode("medium", 1920, 1080, 60);
	busy.sections = {entry_of(big)};
	j = judge_model(busy);
	CHECK(j.verdict == Verdict::TooMuch);
	CHECK(contains(j.advice, "saves about"));
	CHECK(!j.reasons.empty());
	big.workloads[0].active = true; // the same work, running: already inside the 60%
	busy.sections = {entry_of(big)};
	j = judge_model(busy);
	CHECK(j.verdict == Verdict::Fine || j.verdict == Verdict::Tight);
	CHECK(std::fabs(j.projected_percent - 60) < 1.0);

	// tight between 70 and 90
	Model t = quiet_model();
	t.pc.cpu_use_percent = 75;
	CHECK(judge_model(t).verdict == Verdict::Tight);
	t.pc.cpu_use_percent = 90;
	CHECK(judge_model(t).verdict == Verdict::TooMuch);
	t.pc.cpu_use_percent = 69.9;
	CHECK(judge_model(t).verdict == Verdict::Fine);
	// no reading of the processor: only the plugins count
	t.pc.cpu_use_percent = -1;
	CHECK(judge_model(t).verdict == Verdict::Fine);
	CHECK(judge_model(t).projected_percent < 0);

	// frames that OBS missed
	Model lag = quiet_model();
	lag.obs.recent_lagged = 50; // 0.5%
	CHECK(judge_model(lag).verdict == Verdict::Fine);
	lag.obs.recent_lagged = 150; // 1.5%
	CHECK(judge_model(lag).verdict == Verdict::Tight);
	lag.obs.recent_lagged = 600; // 6%
	CHECK(judge_model(lag).verdict == Verdict::TooMuch);
	lag.obs.recent_frames = 50; // too early to say
	CHECK(judge_model(lag).verdict == Verdict::Fine);
	Model skip = quiet_model();
	skip.obs.recent_skipped = 700;
	CHECK(judge_model(skip).verdict == Verdict::TooMuch);
	// the counters since OBS started do not decide: hours of idle time or a loading scene say nothing about now
	Model old = quiet_model();
	old.obs.total_frames = 648000;
	old.obs.lagged_frames = 5400;
	old.obs.recent_lagged = 0;
	CHECK(judge_model(old).verdict == Verdict::Fine);
	Model loading = quiet_model();
	loading.obs.total_frames = 600;
	loading.obs.lagged_frames = 40;
	loading.obs.recent_frames = 0;
	CHECK(judge_model(loading).verdict == Verdict::Fine);

	// time of one frame
	Model draw = quiet_model();
	draw.obs.render_ms = 8; // of 16.7
	CHECK(judge_model(draw).verdict == Verdict::Fine);
	draw.obs.render_ms = 13;
	CHECK(judge_model(draw).verdict == Verdict::Tight);
	draw.obs.render_ms = 17;
	CHECK(judge_model(draw).verdict == Verdict::TooMuch);

	// network
	Model net = quiet_model();
	net.obs.streaming = true;
	net.obs.net_total_frames = 1000;
	net.obs.net_dropped_frames = 20;
	CHECK(judge_model(net).verdict == Verdict::Tight);
	net.obs.net_dropped_frames = 80;
	CHECK(judge_model(net).verdict == Verdict::TooMuch);
	net.obs.streaming = false;
	CHECK(judge_model(net).verdict == Verdict::Fine);

	// disk
	Model disk = quiet_model();
	Section rec = sample_section();
	rec.notes.clear();
	rec.workloads.clear();
	rec.disk_kb_per_s = 2000; // 7.2 GB per hour
	rec.disk_path = "E:\\rec";
	disk.sections = {entry_of(rec)};
	disk.disks.push_back({"E:", 100e6}); // 100 GB: 13 hours
	CHECK(judge_model(disk).verdict == Verdict::Fine);
	disk.disks[0].free_kb = 10e6; // 1.4 hours
	CHECK(judge_model(disk).verdict == Verdict::Tight);
	disk.disks[0].free_kb = 2e6; // 17 minutes
	CHECK(judge_model(disk).verdict == Verdict::TooMuch);
	disk.disks[0].free_kb = -1; // not known: no verdict from it
	CHECK(judge_model(disk).verdict == Verdict::Fine);

	// a warning of a plugin makes it tight and becomes the advice when nothing saves more
	Model warn = quiet_model();
	Section w = sample_section();
	w.workloads.clear();
	w.notes = {{Level::Warning, "Full NDI does not fit through a home router."}};
	warn.sections = {entry_of(w)};
	j = judge_model(warn);
	CHECK(j.verdict == Verdict::Tight);
	CHECK_STR(j.advice, "Full NDI does not fit through a home router.");

	// software drawing gives its own advice when nothing else does
	Model soft = quiet_model();
	soft.pc.software_render = true;
	soft.pc.cpu_use_percent = 80;
	j = judge_model(soft);
	CHECK(j.verdict == Verdict::Tight);
	CHECK(contains(j.advice, "OBS draws on the processor"));

	// a section that cannot be read does not count
	Model broken = quiet_model();
	SectionEntry bad;
	bad.plugin = "capture";
	bad.ok = false;
	bad.error = "x";
	broken.sections = {bad};
	CHECK(judge_model(broken).verdict == Verdict::Fine);
}

static void test_causes()
{
	// the advice fits the worst reason: a full disk is not helped by a smaller picture
	Model m = quiet_model();
	Section rec = sample_section();
	rec.notes.clear();
	rec.workloads = {vertical_encode("medium", 1920, 1080, 60)}; // there are processor savings to offer
	rec.disk_kb_per_s = 2000;
	rec.disk_path = "E:\\rec";
	m.sections = {entry_of(rec)};
	m.disks.push_back({"E:", 2e6}); // 17 minutes
	Judgement j = judge_model(m);
	CHECK(j.verdict == Verdict::TooMuch);
	CHECK(!j.causes.empty() && j.causes[0].cause == Cause::Disk);
	CHECK(contains(j.advice, "The disk E: is full in 17 minutes."));
	CHECK(contains(j.advice, "Free some space on E:"));
	CHECK(!contains(j.advice, "saves about"));
	CHECK_EQ(j.reasons.size(), j.causes.size());
	CHECK_STR(j.reasons[0], j.causes[0].text);

	// network
	Model net = quiet_model();
	net.obs.streaming = true;
	net.obs.net_total_frames = 1000;
	net.obs.net_dropped_frames = 80;
	j = judge_model(net);
	CHECK(contains(j.advice, "8.0% of the frames were dropped on the network."));
	CHECK(contains(j.advice, "fewer places"));
	CHECK(!contains(j.advice, "saves about"));

	// the worst reason first; the processor still gets its saving when it is the worst
	Model both = quiet_model();
	both.pc.cpu_use_percent = 10; // with the planned load about 72%: Tight
	both.sections = {entry_of(rec)};
	both.disks.push_back({"E:", 2e6}); // TooMuch
	j = judge_model(both);
	CHECK(j.causes.size() >= 2 && j.causes[0].severity == Verdict::TooMuch && j.causes[0].cause == Cause::Disk);
	Model cpu = quiet_model();
	cpu.pc.cpu_use_percent = 50;
	rec.disk_kb_per_s = 0;
	cpu.sections = {entry_of(rec)};
	j = judge_model(cpu);
	CHECK(j.verdict == Verdict::TooMuch && j.causes[0].cause == Cause::Processor);
	CHECK(contains(j.advice, "The processor would be") && contains(j.advice, "saves about"));

	// OBS's own stream counts when it does not run yet, and not twice when it runs
	Model st = quiet_model();
	st.pc.cores = 4;
	st.pc.cpu_use_percent = 12;
	st.obs.out_width = 1920;
	st.obs.out_height = 1080;
	st.obs.fps = 60;
	st.obs.stream_encoder = "x264";
	st.obs.stream_kind = Encoder::X264;
	st.obs.stream_preset = "veryfast";
	st.obs.stream_bitrate_kbps = 6000;
	View v = build_view(st);
	CHECK(std::fabs(v.judgement.projected_percent - (12 + 13.0 * 2.0736 * 60 / 1000 / 4 * 100)) < 0.5);
	bool has_block = false;
	for (const Block &b : v.blocks)
		has_block = has_block || b.title == "Impact of OBS stream";
	CHECK(has_block);
	CHECK(v.judgement.unknowns.empty());
	st.obs.streaming = true;
	CHECK(std::fabs(build_view(st).judgement.projected_percent - 12) < 0.5);
	// a stream encoder that is not known is said, and "Fine" says as far as known
	Model unk = quiet_model();
	unk.sections = {entry_of(sample_section())};
	unk.sections[0].section.notes.clear();
	j = judge_model(unk);
	CHECK(j.verdict == Verdict::Fine && !j.unknowns.empty());
	CHECK_STR(j.headline, "Fine as far as it is known");
	CHECK(contains(j.advice, "stream of OBS itself is not counted") && !contains(j.advice, "Fine as far as it is known"));
	// a section that cannot be read is said too
	SectionEntry bad;
	bad.plugin = "capture";
	bad.ok = false;
	unk.sections.push_back(bad);
	j = judge_model(unk);
	CHECK(contains(j.advice, "NTJ Capture gave something that cannot be read"));

	// hyper-threading: half of the threads busy on 4 cores with 8 threads is already 80% of what the PC can do
	Model ht = quiet_model();
	ht.pc.cores = 8;
	ht.pc.physical_cores = 4;
	ht.pc.cpu_use_percent = 50;
	CHECK(judge_model(ht).verdict == Verdict::Tight);
	ht.pc.physical_cores = 0;
	CHECK(judge_model(ht).verdict == Verdict::Fine);

	// the counters of the last seconds: the reference is the newest reading that is at least 10 seconds old
	FrameHistory h;
	ObsInfo o;
	h.add({0, 0, 0, 0}, o);
	CHECK(o.recent_frames == 0 && o.recent_seconds == 0);
	h.add({5000, 150, 3, 0}, o);
	CHECK(o.recent_frames == 150 && o.recent_lagged == 3 && o.recent_seconds == 5);
	h.add({12000, 360, 20, 1}, o);
	CHECK(o.recent_frames == 360 && o.recent_lagged == 20 && o.recent_skipped == 1 && o.recent_seconds == 12);
	h.add({20000, 600, 20, 1}, o);
	CHECK(o.recent_frames == 450 && o.recent_lagged == 17 && o.recent_skipped == 1 && o.recent_seconds == 15);
	h.add({25000, 10, 0, 0}, o); // OBS started its video again
	CHECK(o.recent_frames == 0 && o.recent_lagged == 0);

	// a reference older than a minute is dropped: ten bad minutes must not vanish in hours of calm
	FrameHistory old_ref;
	ObsInfo oo;
	old_ref.add({0, 0, 0, 0}, oo);
	old_ref.add({3 * 3600 * 1000, 600000, 10, 0}, oo); // 3 hours later
	CHECK(oo.recent_frames == 0 && oo.recent_seconds == 0);
	old_ref.add({3 * 3600 * 1000 + 12000, 600360, 10, 0}, oo);
	CHECK(oo.recent_frames == 360 && oo.recent_seconds == 12);
	FrameHistory steady;
	int64_t t = 0;
	uint32_t total = 0;
	for (int i = 0; i < 30; i++) {
		steady.add({t, total, 0, 0}, oo);
		CHECK(oo.recent_seconds <= kRecentMaxMs / 1000.0);
		t += 20000;
		total += 1200;
	}
	CHECK(oo.recent_seconds >= 10 && oo.recent_seconds <= 30);
	// only the newest reading is young enough: nothing to compare with yet
	FrameHistory gap;
	gap.add({0, 0, 0, 0}, oo);
	gap.add({50000, 1500, 0, 0}, oo);
	CHECK(oo.recent_seconds == 50 && oo.recent_frames == 1500);
	gap.add({100000, 3000, 900, 0}, oo); // the one at 0 is now 100 s old; the one at 50 s is 50 s old
	CHECK(oo.recent_seconds == 50 && oo.recent_frames == 1500 && oo.recent_lagged == 900);
	gap.add({200000, 6000, 900, 0}, oo); // everything before is older than a minute
	CHECK(oo.recent_frames == 0);
	// a measurement loads the processor itself: after clear() the next reading is a first reading, so the span that
	// holds the measurement is never judged
	FrameHistory measured;
	measured.add({0, 0, 0, 0}, oo);
	measured.add({15000, 900, 0, 0}, oo);
	CHECK(oo.recent_frames == 900 && oo.recent_seconds == 15);
	measured.clear();
	measured.add({30000, 1800, 400, 0}, oo); // lagged while the doctor measured
	CHECK(oo.recent_frames == 0 && oo.recent_lagged == 0 && oo.recent_seconds == 0);
	measured.add({45000, 2700, 400, 0}, oo);
	CHECK(oo.recent_frames == 900 && oo.recent_lagged == 0 && oo.recent_seconds == 15);
}

// build_view returns a View by value: keep it alive while its blocks are read.
static Block block_of(const Model &m, size_t index)
{
	View v = build_view(m);
	return v.blocks[index];
}

static std::string text_of_block(const Model &m, const std::string &title)
{
	View v = build_view(m);
	std::string out;
	for (const Block &b : v.blocks) {
		if (b.title == title) {
			for (const Line &l : b.lines)
				out += l.text + "\n";
		}
	}
	return out;
}

static void test_judging_details()
{
	// hyper-threading: Task Manager says 57% and everything runs smoothly; that is about 83% of the work, not 91%
	Model ht = quiet_model();
	ht.pc.cores = 8;
	ht.pc.physical_cores = 4;
	for (double use : {50.0, 57.0, 75.0, 100.0}) {
		ht.pc.cpu_use_percent = use;
		Judgement j = judge_model(ht);
		CHECK(std::fabs(j.now_percent - work_percent(use, 8, 4)) < 1e-9);
		CHECK(std::fabs(j.projected_percent - j.now_percent) < 1e-9); // nothing planned
	}
	ht.pc.cpu_use_percent = 57;
	Judgement j57 = judge_model(ht);
	CHECK(j57.projected_percent > 82 && j57.projected_percent < 84);
	CHECK(j57.verdict == Verdict::Tight);
	ht.pc.cpu_use_percent = 75;
	CHECK(std::fabs(judge_model(ht).projected_percent - 90) < 1e-9 && judge_model(ht).verdict == Verdict::TooMuch);
	ht.pc.cpu_use_percent = 50;
	CHECK(std::fabs(judge_model(ht).projected_percent - 80) < 1e-9);
	ht.pc.cpu_use_percent = 100;
	CHECK(std::fabs(judge_model(ht).projected_percent - 100) < 1e-9);
	// the window does not contradict itself: the total says what the reading is in words
	ht.pc.cpu_use_percent = 57;
	std::string total_text;
	for (const Line &l : block_of(ht, 0).lines)
		total_text += l.text + "\n";
	CHECK(contains(total_text, "about 83% busy when everything runs (83% of what this processor can do now, which " NTJ_PROCESSOR_WINDOW " shows as 57%)"));
	// with something planned, the converted figure and the planned share add up to the total
	Section planned = sample_section();
	planned.notes.clear();
	planned.workloads = {vertical_encode("veryfast", 1920, 1080, 60)};
	ht.sections = {entry_of(planned)};
	total_text.clear();
	for (const Line &l : block_of(ht, 0).lines)
		total_text += l.text + "\n";
	CHECK(contains(total_text, "83% of what this processor can do now, which " NTJ_PROCESSOR_WINDOW " shows as 57%, plus "));
	// without hyper-threading the reading is the same everywhere and nothing needs explaining
	ht.sections.clear();
	ht.pc.physical_cores = 8;
	total_text.clear();
	for (const Line &l : block_of(ht, 0).lines)
		total_text += l.text + "\n";
	CHECK(contains(total_text, "about 57% busy when everything runs") && !contains(total_text, NTJ_PROCESSOR_WINDOW));

	// the first time the window opens there is one reading, so the late frames cannot be judged, and that is said
	Model first = quiet_model();
	first.obs.recent_frames = 0;
	first.obs.recent_lagged = 0;
	first.sections = {entry_of(sample_section())};
	first.sections[0].section.notes.clear();
	first.obs.stream_encoder = "x264";
	first.obs.stream_kind = Encoder::X264;
	first.obs.stream_preset = "veryfast";
	Judgement jf = judge_model(first);
	CHECK(jf.verdict == Verdict::Fine);
	CHECK_STR(jf.headline, "Fine as far as it is known");
	bool said = false;
	for (const std::string &u : jf.unknowns)
		said = said || u == "Late frames are not checked yet. Press Check again in 10 seconds.";
	CHECK(said);
	CHECK(contains(jf.advice, "Late frames are not checked yet"));
	std::string obs_text;
	for (const Line &l : block_of(first, 2).lines)
		obs_text += l.text + "\n";
	CHECK(contains(obs_text, "In the last seconds: not checked yet. Press Check again in 10 seconds."));
	// too few frames to judge is the same
	first.obs.recent_frames = 50;
	CHECK_STR(judge_model(first).headline, "Fine as far as it is known");
	// a real reading takes it away
	first.obs.recent_frames = 600;
	Judgement jr = judge_model(first);
	CHECK_STR(jr.headline, "Fine");
	CHECK(jr.unknowns.empty());
	// and the late frames of a first reading are not hidden by a calm verdict from something else
	first.obs.recent_frames = 0;
	first.pc.cpu_use_percent = 75;
	first.sections.clear();
	first.obs.stream_kind = Encoder::None;
	first.obs.stream_encoder.clear();
	CHECK(judge_model(first).verdict == Verdict::Tight && judge_model(first).headline == "Tight");
	// OBS without video has no frames to wait for
	Model idle = quiet_model();
	idle.obs.fps = 0;
	idle.obs.recent_frames = 0;
	idle.sections = {entry_of(sample_section())};
	idle.sections[0].section.notes.clear();
	bool none_said = true;
	for (const std::string &u : judge_model(idle).unknowns)
		none_said = none_said && !contains(u, "Late frames");
	CHECK(none_said);

	// the stream of OBS: an encoder that is not mapped is said, with its name; an unknown x264 preset too
	Model st = quiet_model();
	st.obs.stream_encoder = "ffmpeg_svt_av1";
	st.obs.stream_kind = Encoder::None;
	st.obs.streaming = true;
	Judgement js = judge_model(st);
	bool named = false;
	for (const std::string &u : js.unknowns)
		named = named || (contains(u, "ffmpeg_svt_av1") && contains(u, "not counted"));
	CHECK(named);
	st.obs.stream_encoder = "x264";
	st.obs.stream_kind = Encoder::X264;
	st.obs.stream_preset = "";
	st.obs.out_width = 1920;
	st.obs.out_height = 1080;
	st.obs.stream_bitrate_kbps = 6000;
	js = judge_model(st);
	bool preset_said = false;
	for (const std::string &u : js.unknowns)
		preset_said = preset_said || contains(u, "preset of the OBS stream could not be read, so veryfast is assumed");
	CHECK(preset_said);
	std::string obs_lines;
	for (const Line &l : block_of(st, 2).lines)
		obs_lines += l.text + "\n";
	CHECK(contains(obs_lines, "Stream encoder: x264, preset not known (veryfast is assumed)"));
	st.obs.stream_preset = "medium";
	for (const std::string &u : judge_model(st).unknowns)
		CHECK(!contains(u, "preset"));

	// an encoder that this OBS does not have at all is as good as one that failed: 8 recordings on Quick Sync
	Model hw = quiet_model();
	Section rec = sample_section();
	rec.plugin = "capture";
	rec.notes.clear();
	Workload w = vertical_encode("TU7", 1280, 720, 30);
	w.encoder = Encoder::QuickSync;
	w.count = 8;
	rec.workloads = {w};
	hw.sections = {entry_of(rec)};
	Context ctx = context_of(hw);
	CHECK(std::find(ctx.failed_hardware.begin(), ctx.failed_hardware.end(), Encoder::QuickSync) != ctx.failed_hardware.end());
	CHECK(std::find(ctx.failed_hardware.begin(), ctx.failed_hardware.end(), Encoder::Nvenc) != ctx.failed_hardware.end());
	CHECK(std::find(ctx.failed_hardware.begin(), ctx.failed_hardware.end(), Encoder::Amf) != ctx.failed_hardware.end());
	CHECK(std::find(ctx.failed_hardware.begin(), ctx.failed_hardware.end(), Encoder::X264) == ctx.failed_hardware.end());
	PluginImpact imp = impact_of(rec, ctx);
	CHECK(imp.items[0].cost.fell_back);
	CHECK(std::fabs(imp.items[0].cost.cores - 8 * 13.0 * 0.9216 * 30 / 1000) < 1e-6); // veryfast, not 0.55 cores
	std::string plugin_text;
	hw.sections[0].section.workloads[0].fallback_preset = "ultrafast";
	rec.workloads[0].fallback_preset = "ultrafast";
	CHECK(std::fabs(impact_of(rec, context_of(hw)).items[0].cost.cores - 8 * 5.0 * 0.9216 * 30 / 1000) < 1e-6);
	plugin_text = text_of_block(hw, "Impact of NTJ Capture");
	CHECK(contains(plugin_text, "Intel Quick Sync does not work on this PC, so x264 ultrafast is counted"));
	CHECK(!contains(plugin_text, "a guess"));
	hw.sections[0].section.workloads[0].fallback_preset.clear();
	plugin_text.clear();
	plugin_text = text_of_block(hw, "Impact of NTJ Capture");
	CHECK(contains(plugin_text, "so x264 veryfast is counted (a guess; the plugin does not say which preset it falls back to)"));
	// NVENC that is there but cannot be tried stays unknown: neither cheap by trial nor failed
	hw.encoders[2].registered = true;
	Context with_nvenc = context_of(hw);
	CHECK(std::find(with_nvenc.failed_hardware.begin(), with_nvenc.failed_hardware.end(), Encoder::Nvenc) == with_nvenc.failed_hardware.end());
	// Quick Sync registered: not failed, and costed as the cheap hardware value
	hw.encoders[1].registered = true;
	Context with_qsv = context_of(hw);
	CHECK(with_qsv.failed_hardware.size() == 1 && with_qsv.failed_hardware[0] == Encoder::Amf);
	CHECK(!estimate_workload(w, with_qsv).fell_back);

	// OBS's own stream: Advanced mode does not fall back to x264, so a hardware encoder that is not there stops the
	// stream, and the window says that instead of counting x264.
	Model adv = quiet_model();
	adv.obs.advanced_output = true;
	adv.obs.stream_encoder = "Intel Quick Sync";
	adv.obs.stream_kind = Encoder::QuickSync;
	adv.obs.stream_bitrate_kbps = 6000;
	CHECK(contains(stream_blocked_reason(adv), "Intel Quick Sync, which is not available on this PC, so the stream will not start"));
	CHECK(obs_stream_section(adv).workloads.empty());
	// OBS's own stream scaled down (Advanced mode): the section counts the scaled size, else the output size
	{
		Model sc = quiet_model();
		sc.obs.stream_kind = Encoder::X264;
		sc.obs.stream_preset = "veryfast";
		sc.obs.stream_bitrate_kbps = 6000;
		const Workload full = obs_stream_section(sc).workloads[0];
		CHECK(full.width == 1920 && full.height == 1080);
		sc.obs.stream_width = 1280;
		sc.obs.stream_height = 720;
		const Workload scaled = obs_stream_section(sc).workloads[0];
		CHECK(scaled.width == 1280 && scaled.height == 720);
		Context sctx = context_of(sc);
		CHECK(std::fabs(estimate_workload(scaled, sctx).cores - 13.0 * 0.9216 * 60 / 1000) < 1e-6);
		sc.obs.stream_width = 1280; // half a size is no size
		sc.obs.stream_height = 0;
		CHECK(obs_stream_section(sc).workloads[0].width == 1920);
	}
	Judgement ja = judge_model(adv);
	CHECK(ja.verdict == Verdict::TooMuch);
	CHECK(contains(ja.advice, "OBS is set to stream with Intel Quick Sync, which is not available on this PC, so the stream will not start."));
	CHECK(contains(ja.advice, "Choose x264 in Settings, Output."));
	CHECK(!contains(ja.advice, "veryfast"));
	std::string adv_text;
	for (const Block &b : build_view(adv).blocks) {
		for (const Line &l : b.lines)
			adv_text += l.text + "\n";
	}
	CHECK(!contains(adv_text, "x264 veryfast") && !contains(adv_text, "does not work on this PC, so x264"));
	CHECK(!contains(adv_text, "Impact of OBS stream"));
	// registered, but the newest trial failed: the same
	adv.encoders[1].registered = true;
	CHECK_STR(stream_blocked_reason(adv), "");
	Measurement bad;
	bad.encoder = Encoder::QuickSync;
	bad.preset = "TU7";
	bad.width = 1280;
	bad.height = 720;
	bad.fps = 30;
	bad.works = false;
	bad.reason = "driver too old";
	adv.measured.items = {bad};
	CHECK(contains(stream_blocked_reason(adv), "which does not work on this PC, so the stream will not start"));
	// a plugin set to an encoder by hand that does not work here, and takes no fallback: it will not start
	{
		Model bm = quiet_model();
		Section vs;
		vs.plugin = "vertical";
		Workload nw = vertical_encode("TU7", 1280, 720, 30);
		nw.encoder = Encoder::QuickSync;
		nw.no_fallback = true;
		vs.workloads = {nw};
		bm.sections = {entry_of(vs)};
		Judgement bj = judge_model(bm);
		CHECK(bj.verdict == Verdict::TooMuch && bj.causes[0].cause == Cause::Unusable);
		CHECK(contains(bj.advice, "NTJ Vertical is set to Intel Quick Sync, which does not work on this PC, so it will not start."));
		CHECK(contains(bj.advice, "Choose Automatic"));
		CHECK(contains(text_of_block(bm, "Impact of NTJ Vertical"), "will not start"));
		// with a fallback the same setting is only a cost
		vs.workloads[0].no_fallback = false;
		bm.sections = {entry_of(vs)};
		CHECK(judge_model(bm).verdict != Verdict::TooMuch && judge_model(bm).causes.empty());
	}
	// the same encoder in Simple mode, which does fall back, and a stream that is running, are not blocked
	adv.encoders[1].registered = false;
	adv.measured.items.clear();
	adv.obs.advanced_output = false;
	CHECK_STR(stream_blocked_reason(adv), "");
	CHECK(!obs_stream_section(adv).workloads.empty());
	// ... but in Simple mode too a registered encoder whose trial failed is not swapped: the stream does not start
	adv.encoders[1].registered = true;
	adv.measured.items = {bad};
	CHECK(contains(stream_blocked_reason(adv), "which does not work on this PC, so the stream will not start"));
	CHECK(obs_stream_section(adv).workloads.empty());
	CHECK(judge_model(adv).verdict == Verdict::TooMuch);
	adv.encoders[1].registered = false;
	adv.measured.items.clear();
	adv.obs.advanced_output = true;
	adv.obs.streaming = true;
	CHECK_STR(stream_blocked_reason(adv), "");
	// x264 is never blocked, and the same holds for the other hardware encoders
	adv.obs.streaming = false;
	adv.obs.stream_kind = Encoder::X264;
	CHECK_STR(stream_blocked_reason(adv), "");
	adv.obs.stream_kind = Encoder::Amf;
	CHECK(contains(stream_blocked_reason(adv), "AMD AMF"));
}

// ------------------------------------------------------------------ view and report

static void test_view()
{
	Model m = quiet_model();
	m.pc.gpu_name = "Microsoft Basic Render Driver";
	m.pc.software_render = true;
	m.disks.push_back({"C:", 120e6});
	m.disks.push_back({"D:", 800e6});

	Section v = sample_section();
	v.disk_path = "C:\\Users\\bob\\Videos\\rec";
	v.disk_kb_per_s = 1000;
	v.workloads[0].width = 1080;
	v.workloads[0].height = 1920;
	v.state = "Live to rtmp://live.example.com/app/live_123456789_abcdefghijklmnop at 192.168.1.20";
	v.notes.push_back({Level::Advice, "Key: live_123456789_abcdefghijklmnop password = hunter2 SSID: HomeWifi"});
	v.notes.push_back({Level::Advice, "Saved to C:\\Users\\bob\\Videos and /home/bob/rec for user: bob"});
	m.sections.push_back(entry_of(v));
	SectionEntry broken;
	broken.plugin = "capture";
	broken.error = "the section is not valid JSON";
	m.sections.push_back(broken);

	View view = build_view(m);
	std::string report = report_text(view);
	for (const char *secret : {"live.example.com", "192.168.1.20", "123456789_abcdefghijklmnop", "hunter2", "HomeWifi", "bob", "Users\\"}) {
		CHECK(!contains(report, secret));
		if (contains(report, secret))
			std::printf("  leaked: %s\n", secret);
	}
	for (const Block &b : view.blocks) {
		for (const Line &l : b.lines) {
			CHECK(!contains(l.text, "192.168"));
			CHECK(!contains(l.text, "bob"));
			CHECK(!contains(l.text, "<"));
		}
	}
	CHECK(contains(report, "C: "));  // the drive stays
	CHECK(contains(report, "NTJ Doctor report"));
	CHECK(contains(report, "Microsoft Basic Render Driver"));
	CHECK(contains(report, "OBS draws in software"));
	CHECK(contains(report, "NTJ Vertical"));
	CHECK(contains(report, "NTJ MCam: not installed"));
	CHECK(contains(report, "NTJ Capture: installed, but it needs an update"));
	CHECK(!contains(report, "not valid JSON")); // the reason of a broken section is for the log
	CHECK(contains(report, "NTJ Capture did not answer in a way the doctor understands"));
	CHECK(contains(report, "Impact of NTJ Vertical"));
	CHECK(contains(report, "a rough estimate"));
	CHECK(contains(report, "A cheaper choice"));
	CHECK(contains(report, "[warning]"));

	// the blocks that the window shows
	std::vector<std::string> titles;
	for (const Block &b : view.blocks)
		titles.push_back(b.title);
	CHECK_STR(titles[0], "In total");
	CHECK_STR(titles[1], "This PC");
	CHECK_STR(titles[2], "OBS");
	CHECK_STR(titles[3], "Available");
	CHECK_STR(titles[4], "Plugins");
	CHECK_STR(titles[5], "Impact of NTJ Vertical");

	// what is available
	std::string avail;
	for (const Line &l : view.blocks[3].lines)
		avail += l.text + "\n";
	CHECK(contains(avail, "x264 (processor): ready"));
	CHECK(contains(avail, "Intel Quick Sync: this OBS cannot use it here"));
	CHECK(contains(avail, "NDI cameras: NTJ MCam is missing. Only needed if you use NDI."));
	CHECK(contains(avail, "SRT cameras: "));
	CHECK(contains(avail, "WebRTC cameras: "));
	CHECK(!contains(avail, "obs_")); // no internal ids in the window
	for (const Line &l : view.blocks[3].lines)
		CHECK(l.tone != Tone::Warning); // nothing yellow that only matters to somebody who uses it

	// hardware encoder states: registered but not tried, works, does not work
	m.encoders[1].registered = true;
	m.encoders[2].registered = true;
	m.encoders[3].registered = true;
	Measurement q;
	q.encoder = Encoder::QuickSync;
	q.preset = "TU7";
	q.width = 1280;
	q.height = 720;
	q.fps = 30;
	q.works = true;
	q.core_ms_per_frame = 1.2;
	Measurement n = q;
	n.encoder = Encoder::Nvenc;
	n.works = false;
	n.reason = "no NVIDIA device";
	n.core_ms_per_frame = -1;
	m.measured.items = {q, n};
	view = build_view(m);
	avail.clear();
	for (const Line &l : view.blocks[3].lines)
		avail += l.text + "\n";
	CHECK(contains(avail, "Intel Quick Sync: found, and a trial worked"));
	// NVENC is never tried (it would crash OBS), so an old result of a trial does not count for the window
	CHECK(contains(avail, "NVIDIA NVENC: found, but the doctor cannot try it without risk"));
	CHECK(contains(avail, "AMD AMF: found, not tried yet. Press Measure this PC to try it"));
	CHECK(context_of(m).usable_hardware.size() == 1 && context_of(m).usable_hardware[0] == Encoder::QuickSync);
	CHECK(context_of(m).failed_hardware.empty()); // NVENC is not tried, so an old failure of it does not count
	// the newest trial of an encoder decides, not an older success at another size
	Measurement q_old = q;
	q_old.width = 640;
	q_old.height = 360;
	Measurement q_new = q;
	q_new.works = false;
	q_new.reason = "driver too old";
	q_new.core_ms_per_frame = -1;
	m.measured.items = {q_old, q_new};
	CHECK(context_of(m).usable_hardware.empty() && context_of(m).failed_hardware.size() == 1);
	m.measured.items = {q_new, q_old};
	CHECK(context_of(m).usable_hardware.size() == 1 && context_of(m).failed_hardware.empty());
	m.measured.items = {q, n};

	// measuring lines
	Measurer::Progress p;
	CHECK(measuring_lines(p).empty());
	p.state = Measurer::Progress::State::Running;
	p.step = 2;
	p.steps = 4;
	p.text = "Measuring x264 veryfast 1920x1080 at 60 fps";
	p.results = {q, n};
	std::vector<Line> lines = measuring_lines(p);
	CHECK_EQ(lines.size(), static_cast<size_t>(3));
	CHECK(contains(lines[0].text, "Step 2 of 4"));
	CHECK(contains(lines[1].text, "works, 1.2 ms"));
	CHECK(contains(lines[2].text, "does not work (no NVIDIA device)"));
	p.state = Measurer::Progress::State::Cancelled;
	p.text = "Cancelled. Nothing was kept.";
	p.results.clear();
	CHECK_EQ(measuring_lines(p).size(), static_cast<size_t>(1));

	// an OBS that is streaming says why measuring will be refused
	m.obs.streaming = true;
	CHECK(contains(report_text(build_view(m)), "OBS is streaming now"));

	// a plugin warning with a network path becomes the advice, near the top of the report; the report is redacted
	// a second time as a whole, and everything after that line must survive
	Model net = quiet_model();
	Section ns = sample_section();
	ns.notes = {{Level::Warning, "Cannot write to \\\\PC-BUDI\\Share\\Videos"}};
	net.sections = {entry_of(ns)};
	View nv = build_view(net);
	CHECK(contains(nv.advice, "Cannot write to \\\\..."));
	std::string nr = report_text(nv);
	CHECK(!contains(nr, "PC-BUDI"));
	CHECK(contains(nr, "This PC\n-------") && contains(nr, "\nOBS\n---") && contains(nr, "Impact of NTJ Vertical"));
	CHECK(contains(nr, nv.blocks.back().title + "\n"));
	CHECK(contains(nr, nv.blocks.back().lines.back().text));
}

// ------------------------------------------------------------------ plan of the measurement

static void test_plan()
{
	Model m = quiet_model();
	CHECK_STR(refusal_reason(m), "");
	m.obs.streaming = true;
	CHECK(contains(refusal_reason(m), "streaming"));
	m.obs.streaming = false;
	m.obs.recording = true;
	CHECK(contains(refusal_reason(m), "recording"));
	m.obs.recording = false;
	Section s = sample_section();
	s.plugin = "capture";
	s.workloads[0].active = true;
	m.sections = {entry_of(s)};
	CHECK_STR(refusal_reason(m), "NTJ Capture is working. Stop it first.");
	m.sections[0].section.workloads[0].active = false;
	CHECK_STR(refusal_reason(m), "");
	// a section that cannot be read cannot hold the measurement back
	m.sections[0].ok = false;
	m.sections[0].section.workloads[0].active = true;
	CHECK_STR(refusal_reason(m), "");

	// only x264 is registered; one workload: baseline plus one step
	m.sections = {entry_of(sample_section())};
	m.sections[0].section.workloads[0].active = false;
	MeasurePlan p = plan_measurement(m);
	CHECK_EQ(p.configs.size(), static_cast<size_t>(1));
	CHECK(p.configs[0].encoder == Encoder::X264 && p.configs[0].preset == "veryfast");
	CHECK(p.configs[0].width == 720 && p.configs[0].height == 1280 && p.configs[0].fps == 30);
	CHECK(p.configs[0].threads == 2 && p.configs[0].bitrate_kbps == 4500 && !p.configs[0].trial);
	CHECK_EQ(p.left_out, 0);
	CHECK_EQ(planned_ms(p), 1000 + 2000 + 300);

	// the settings of the plugin go into the step, and a different setting is a step of its own
	{
		Section crf = sample_section();
		crf.workloads.resize(1);
		crf.workloads[0].rate_control = "crf";
		crf.workloads[0].quality = 20;
		crf.workloads[0].bframes = 0;
		crf.workloads[0].profile = "high";
		m.sections = {entry_of(crf)};
		MeasurePlan cp = plan_measurement(m);
		CHECK_EQ(cp.configs.size(), static_cast<size_t>(1));
		CHECK_STR(cp.configs[0].rate_control, "crf");
		CHECK(cp.configs[0].quality == 20 && cp.configs[0].bframes == 0 && cp.configs[0].profile == "high");
		CHECK(contains(cp.configs[0].label, "constant quality 20"));
		Section both = crf;
		both.workloads.push_back(sample_section().workloads[0]); // the same picture at constant bitrate
		m.sections = {entry_of(both)};
		CHECK_EQ(plan_measurement(m).configs.size(), static_cast<size_t>(2));
		both.workloads[1] = crf.workloads[0];
		both.workloads[1].quality = 23;
		m.sections = {entry_of(both)};
		CHECK_EQ(plan_measurement(m).configs.size(), static_cast<size_t>(2));
		m.sections = {entry_of(sample_section())};
		m.sections[0].section.workloads[0].active = false;
	}
	// a plugin that starts while measuring is named
	{
		Section live = sample_section();
		live.plugin = "vertical";
		live.workloads[0].active = true;
		SectionEntry quiet_entry = entry_of(sample_section());
		quiet_entry.section.workloads[0].active = false;
		quiet_entry.plugin = "mcam";
		CHECK_STR(working_plugin({quiet_entry}), "");
		CHECK_STR(working_plugin({quiet_entry, entry_of(live)}), "NTJ Vertical");
		SectionEntry unreadable = entry_of(live);
		unreadable.ok = false;
		CHECK_STR(working_plugin({unreadable}), "");
		CHECK_STR(working_plugin({}), "");
	}

	// cameras that are received do not hold the measurement back; they are counted and said
	{
		Section cameras = sample_section();
		cameras.plugin = "mcam";
		cameras.workloads.clear();
		Workload rx;
		rx.kind = Kind::Receive;
		rx.label = "NDI cameras";
		rx.count = 2;
		rx.width = 1920;
		rx.height = 1080;
		rx.fps = 30;
		rx.active = true;
		cameras.workloads.push_back(rx);
		rx.count = 1;
		rx.active = false; // off now: not received
		cameras.workloads.push_back(rx);
		Model cm = quiet_model();
		cm.sections = {entry_of(cameras)};
		CHECK_STR(working_plugin(cm.sections), "");
		CHECK_STR(refusal_reason(cm), "");
		CHECK_EQ(receiving_now(cm.sections).pictures, 2);
		CHECK_STR(receiving_now(cm.sections).plugin, "NTJ MCam");
		MeasurePlan with = plan_measurement(cm);
		CHECK_EQ(with.receiving.pictures, 2);
		CHECK_EQ(with.configs.size(), static_cast<size_t>(1)); // the x264 reference
		CHECK(contains(receiving_note(with.receiving), "NTJ MCam was receiving cameras meanwhile."));
		CHECK(contains(receiving_note(with.receiving), "less sure"));
		CHECK_STR(receiving_note(plan_measurement(quiet_model()).receiving), "");
		// sending next to receiving still counts as work
		Workload tx = rx;
		tx.kind = Kind::Send;
		tx.active = true;
		cm.sections[0].section.workloads.push_back(tx);
		CHECK_STR(refusal_reason(cm), "NTJ MCam is working. Stop it first.");
		cm.sections[0].ok = false; // a section that cannot be read counts for nothing
		CHECK_EQ(receiving_now(cm.sections).pictures, 0);
	}

	// the same setting twice is measured once; other settings are added
	Section twice = sample_section();
	twice.workloads.push_back(twice.workloads[0]);
	Workload other = twice.workloads[0];
	other.preset = "fast";
	twice.workloads.push_back(other);
	m.sections = {entry_of(twice)};
	p = plan_measurement(m);
	CHECK_EQ(p.configs.size(), static_cast<size_t>(2));

	// hardware encoders that exist are tried first, unless a workload uses them
	m.encoders[1].registered = true;
	m.encoders[2].registered = true;
	Section hwsec = sample_section();
	hwsec.workloads[0].encoder = Encoder::Nvenc;
	hwsec.workloads[0].preset = "p3";
	m.sections = {entry_of(hwsec)};
	p = plan_measurement(m);
	CHECK(p.configs.size() >= 2);
	CHECK(p.configs[0].encoder == Encoder::QuickSync && p.configs[0].trial);
	CHECK(p.configs[1].encoder == Encoder::X264 && p.configs[1].trial); // a reference, no workload uses x264
	// NVENC is never tried, not as a trial and not for a workload: OBS would crash (see can_measure)
	for (const MeasureConfig &c : p.configs)
		CHECK(c.encoder != Encoder::Nvenc);
	CHECK(!can_measure(Encoder::Nvenc) && can_measure(Encoder::X264) && can_measure(Encoder::QuickSync) && can_measure(Encoder::Amf));

	// a workload that wants an encoder this OBS does not have is left out
	m.encoders[2].registered = false;
	p = plan_measurement(m);
	for (const MeasureConfig &c : p.configs)
		CHECK(c.encoder != Encoder::Nvenc);

	// a size from another DLL that would eat the memory is left out and counted as left out
	m.encoders[2].registered = false;
	Section huge = sample_section();
	huge.workloads.resize(1);
	huge.workloads[0].width = 16384;
	huge.workloads[0].height = 16384;
	m.sections = {entry_of(huge)};
	p = plan_measurement(m);
	for (const MeasureConfig &c : p.configs)
		CHECK(static_cast<double>(c.width) * c.height <= kMaxMeasuredPixels);
	CHECK(p.left_out >= 1);
	huge.workloads[0].width = 3840;
	huge.workloads[0].height = 2160;
	m.sections = {entry_of(huge)};
	p = plan_measurement(m);
	CHECK(std::any_of(p.configs.begin(), p.configs.end(), [](const MeasureConfig &c) { return c.width == 3840; }));

	// OBS's own stream is measured too
	Model own = quiet_model();
	own.obs.out_width = 1920;
	own.obs.out_height = 1080;
	own.obs.fps = 60;
	own.obs.stream_kind = Encoder::X264;
	own.obs.stream_preset = "veryfast";
	own.obs.stream_bitrate_kbps = 6000;
	p = plan_measurement(own);
	CHECK(p.configs.size() == 1 && p.configs[0].width == 1920 && p.configs[0].fps == 60 && !p.configs[0].trial);

	// the time budget is never exceeded
	m.encoders[2].registered = false;
	Section many = sample_section();
	many.workloads.clear();
	for (int i = 0; i < 12; i++) {
		Workload w = vertical_encode("veryfast", 640 + 16 * i, 360, 30);
		many.workloads.push_back(w);
	}
	m.sections = {entry_of(many)};
	p = plan_measurement(m);
	CHECK(planned_ms(p) <= p.timing.budget_ms);
	CHECK(planned_ms(p) <= p.timing.hard_limit_ms - 1500);
	CHECK(p.left_out > 0);
	CHECK_EQ(static_cast<int>(p.configs.size()) + p.left_out, 12 + 1 + 0); // 12 workloads and the trial of Quick Sync
	// with a smaller time everything is left out, and the plan is empty
	Timing tiny;
	tiny.budget_ms = 500;
	CHECK(plan_measurement(m, tiny).configs.empty());
	CHECK_EQ(planned_ms(plan_measurement(m, tiny)), 0);

	// a PC with no encoder at all
	Model none = quiet_model();
	none.encoders[0].registered = false;
	CHECK(plan_measurement(none).configs.empty());
}

// ------------------------------------------------------------------ the file of measurements

static void test_store()
{
	std::vector<Measured> sets;
	Measurement a;
	a.encoder = Encoder::X264;
	a.preset = "veryfast";
	a.width = 1280;
	a.height = 720;
	a.fps = 30;
	a.works = true;
	a.core_ms_per_frame = 3.25;
	Measurement b = a;
	b.encoder = Encoder::Nvenc;
	b.preset = "p3";
	b.works = false;
	b.reason = "no device at 10.0.0.1 key: abc";
	b.core_ms_per_frame = -1;
	merge_measurements(sets, "CPU A", "33.0.3", 1000, {a, b});
	CHECK_EQ(sets.size(), static_cast<size_t>(1));
	CHECK_EQ(sets[0].items.size(), static_cast<size_t>(2));

	std::string text = store_to_json(sets);
	CHECK(!contains(text, "10.0.0.1"));
	std::vector<Measured> back;
	CHECK(store_from_json(text, back));
	CHECK_EQ(back.size(), static_cast<size_t>(1));
	CHECK_STR(back[0].cpu_name, "CPU A");
	CHECK_STR(back[0].obs_version, "33.0.3");
	CHECK_EQ(back[0].when_unix, 1000);
	CHECK_EQ(back[0].items.size(), static_cast<size_t>(2));
	CHECK(back[0].items[0].works && std::fabs(back[0].items[0].core_ms_per_frame - 3.25) < 1e-6);
	CHECK(!back[0].items[1].works && back[0].items[1].encoder == Encoder::Nvenc);
	CHECK(contains(back[0].items[1].reason, "[address]"));

	CHECK(find_set(back, "CPU A", "33.0.3") != nullptr);
	CHECK(find_set(back, "CPU A", "33.0.4") == nullptr);
	CHECK(find_set(back, "CPU B", "33.0.3") == nullptr);

	// the same setting is replaced, another is added; other sets stay apart
	Measurement a2 = a;
	a2.core_ms_per_frame = 4.5;
	Measurement c = a;
	c.width = 1920;
	c.height = 1080;
	merge_measurements(sets, "CPU A", "33.0.3", 2000, {a2, c});
	CHECK_EQ(sets[0].items.size(), static_cast<size_t>(3));
	CHECK_EQ(sets[0].when_unix, 2000);
	// the order is the age: the replaced result and the new one are the newest, last
	CHECK(std::fabs(find_set(sets, "CPU A", "33.0.3")->items[1].core_ms_per_frame - 4.5) < 1e-9);
	CHECK(find_set(sets, "CPU A", "33.0.3")->items[1].width == 1280 && find_set(sets, "CPU A", "33.0.3")->items[2].width == 1920);
	merge_measurements(sets, "CPU A", "33.0.4", 3000, {a});
	CHECK_EQ(sets.size(), static_cast<size_t>(2));
	CHECK_STR(sets.back().obs_version, "33.0.4"); // the newest is last
	// at most kMaxSets sets; the oldest go
	for (int i = 0; i < 12; i++)
		merge_measurements(sets, "CPU " + std::to_string(i), "1", 4000 + i, {a});
	CHECK_EQ(sets.size(), kMaxSets);
	CHECK(find_set(sets, "CPU A", "33.0.3") == nullptr);
	CHECK(find_set(sets, "CPU 11", "1") != nullptr);

	// the setting is part of the key: the same size at constant quality is a different measurement, and is kept apart
	{
		std::vector<Measured> ss;
		Measurement plain = a;
		Measurement crf = a;
		crf.rate_control = "crf";
		crf.quality = 20;
		crf.bframes = 0;
		crf.profile = "high";
		crf.threads = 1;
		crf.core_ms_per_frame = 9.5;
		Measurement more_threads = crf;
		more_threads.threads = 2;
		Measurement q23 = crf;
		q23.quality = 23;
		Measurement slow_cbr = a;
		slow_cbr.bitrate_kbps = 2500;
		merge_measurements(ss, "CPU A", "33.0.3", 1, {plain, crf, more_threads, q23, slow_cbr});
		CHECK_EQ(ss[0].items.size(), static_cast<size_t>(5));
		Measurement crf2 = crf;
		crf2.core_ms_per_frame = 8.0;
		crf2.bitrate_kbps = 7777; // means nothing for constant quality: the same key
		merge_measurements(ss, "CPU A", "33.0.3", 2, {crf2});
		CHECK_EQ(ss[0].items.size(), static_cast<size_t>(5));
		CHECK(std::fabs(ss[0].items.back().core_ms_per_frame - 8.0) < 1e-9);
		std::vector<Measured> again;
		CHECK(store_from_json(store_to_json(ss), again));
		CHECK_EQ(again[0].items.size(), static_cast<size_t>(5));
		CHECK(setup_of(again[0].items[4]) == setup_of(crf));
		CHECK(setup_of(again[0].items[0]) == setup_of(plain));
		CHECK(setup_of(again[0].items[3]) == setup_of(slow_cbr));
		CHECK_STR(again[0].items[4].rate_control, "crf");
		CHECK(again[0].items[4].quality == 20 && again[0].items[4].bframes == 0 && again[0].items[4].threads == 1);
		CHECK_STR(again[0].items[4].profile, "high");
		// a file from before the settings were kept holds plain constant-bitrate measurements
		CHECK(store_from_json(R"({"format":1,"sets":[{"cpu":"c","obs":"o","items":[
		      {"encoder":"x264","preset":"veryfast","width":640,"height":360,"fps":30,"works":true,"core_ms_per_frame":2}]}]})",
				      again));
		CHECK(again.size() == 1 && again[0].items.size() == 1);
		CHECK(setup_of(again[0].items[0]) == make_setup("", 0, -1, "", 0, 6000));
	}

	// damaged or foreign files
	CHECK(!store_from_json("", back) && back.empty());
	CHECK(!store_from_json("garbage", back));
	CHECK(!store_from_json("[]", back));
	CHECK(!store_from_json(R"({"format":2,"sets":[]})", back));
	CHECK(!store_from_json(R"({"format":1})", back));
	CHECK(!store_from_json(std::string(300 * 1024, ' '), back));
	CHECK(store_from_json(R"({"format":1,"sets":[5,{"cpu":"x"},{"cpu":"c","obs":"o","items":[
	      {"encoder":"x264","preset":"p","width":0,"height":1,"fps":30,"works":true,"core_ms_per_frame":1},
	      {"encoder":"cuda","preset":"p","width":8,"height":8,"fps":30,"works":true,"core_ms_per_frame":1},
	      {"encoder":"x264","preset":"p","width":8,"height":8,"fps":30,"works":"yes","core_ms_per_frame":1},
	      {"encoder":"x264","preset":"p","width":8,"height":8,"fps":30,"works":true,"core_ms_per_frame":1e9},
	      {"encoder":"x264","preset":"ok","width":8,"height":8,"fps":30,"works":true,"core_ms_per_frame":2}]}]})",
			      back));
	CHECK_EQ(back.size(), static_cast<size_t>(1));
	CHECK_EQ(back[0].items.size(), static_cast<size_t>(1));
	CHECK_STR(back[0].items[0].preset, "ok");
}

// ------------------------------------------------------------------ the system

static void test_system()
{
	CpuSample a, b;
	CHECK(cpu_use_between(a, b) < 0); // not read
	a.ok = b.ok = true;
	a.total = 1000;
	a.busy = 100;
	b.total = 2000;
	b.busy = 600;
	CHECK(std::fabs(cpu_use_between(a, b) - 50) < 1e-9);
	CHECK(cpu_use_between(b, a) < 0);
	b.total = a.total; // no time has passed
	CHECK(cpu_use_between(a, b) < 0);
	b.total = 2000;
	b.busy = 50; // went backwards
	CHECK(cpu_use_between(a, b) < 0);
	b.busy = 3000; // cannot be more than everything
	CHECK(cpu_use_between(a, b) <= 100);

	CHECK(!cpu_sample_too_old(0) && !cpu_sample_too_old(1500) && cpu_sample_too_old(2500) && cpu_sample_too_old(-1));
	CHECK(cpu_physical_cores() >= 0 && cpu_physical_cores() <= cpu_cores());
	CHECK(cpu_cores() >= 1);
	int64_t total = 0, avail = 0;
	CHECK(memory_mb(total, avail));
	CHECK(total > 0 && avail >= 0 && avail <= total);
	CHECK(read_cpu_sample().ok);
	CHECK(!cpu_name().empty());
	CHECK(disk_free_kb("") < 0);
#ifndef _WIN32
	CHECK(disk_free_kb("/") > 0);
	CHECK(disk_free_kb("/tmp/this/folder/does/not/exist/yet") > 0); // the parent answers
#endif

	uint64_t t0 = process_cpu_ns();
	volatile double sink = 0;
	for (int i = 0; i < 3000000; i++)
		sink = sink + std::sqrt(static_cast<double>(i));
	CHECK(process_cpu_ns() >= t0);
	CHECK(thread_cpu_ns() > 0);
	{
		LowPriorityScope low;
		low.lower_new_threads();
		low.lower_new_threads();
	}
}

int main()
{
	std::setvbuf(stdout, nullptr, _IOLBF, 0); // what was printed before a crash is not lost
	test_json();
	test_text();
	test_section();
	test_owner();
	test_encoders();
	test_estimate();
	test_verdict();
	test_causes();
	test_judging_details();
	test_view();
	test_plan();
	test_store();
	test_system();

	std::printf("%d checks passed, %d failed\n", check::passes(), check::failures());
	return check::failures() ? 1 : 0;
}
