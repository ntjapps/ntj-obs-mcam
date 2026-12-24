// Controls of tests/fake_ndi.cpp, a stand-in for NDI's own library (libndi.so.6 on Linux,
// Processing.NDI.Lib.x64.dll on Windows). It is written from the MIT headers in third_party/ndi-headers only.
//
// How a test uses it
//   * Build tests/fake_ndi.cpp as a shared library whose file name is the one of the real runtime, in a folder of
//     its own: Linux libndi.so.6 (soname libndi.so.6), Windows Processing.NDI.Lib.x64.dll.
//   * The test executable links that library (to call the functions below) and sets NDI_RUNTIME_DIR_V6 to its
//     folder before ntj::ndi::load_runtime(). The runtime then opens the very same file, so both see one set of
//     state. (dlopen of a file that is already mapped returns the same object.)
//   * fake_ndi_reset() at the start of each test case. Call it when no receiver, finder or sender of the
//     previous case is alive any more (the plugin code has stopped); it forgets everything, including history.
//   * No function here needs the NDI headers, so this file can be included anywhere. Handles are plain ints
//     (ids from 1, never reused); 0 means "none". The history of a destroyed receiver or sender stays readable
//     until fake_ndi_reset().
//
// What the fake does
//   * Exports NDIlib_v6_load, NDIlib_v6_3_load, NDIlib_v5_load and the plain NDIlib_initialize / destroy /
//     version / is_supported_CPU. Every call that creates or uses an instance before initialize() is counted
//     as an error (fake_ndi_error_count).
//   * Function table entries that are filled (all others are nullptr, so do not call them):
//       initialize destroy version is_supported_CPU
//       find_create_v2 find_destroy find_wait_for_sources find_get_current_sources
//       recv_create_v3 recv_destroy recv_connect recv_capture_v2 recv_capture_v3
//       recv_free_video_v2 recv_free_audio_v2 recv_free_audio_v3 recv_free_metadata recv_free_string
//       recv_send_metadata recv_set_tally recv_get_performance recv_get_queue recv_get_no_connections
//       recv_add_connection_metadata recv_clear_connection_metadata recv_get_source_name recv_get_web_control
//       recv_ptz_is_supported (always false; the other ptz entries return false)
//       send_create send_destroy send_send_video_v2 send_send_video_async_v2 send_send_audio_v2
//       send_send_audio_v3 util_send_send_audio_interleaved_16s util_send_send_audio_interleaved_32f
//       send_send_metadata send_capture send_free_metadata send_get_tally send_get_no_connections
//       send_add_connection_metadata send_clear_connection_metadata send_set_failover send_get_source_name
//   * Every source has a full name "HOST (Name)"; a sender called "OBS" shows up as "FAKEHOST (OBS)"
//     in every finder that has show_local_sources on. Sources added with fake_ndi_add_source are given as the
//     full name and count as remote.
//   * Time stamps and time codes are in 100 ns units on the clock of fake_ndi_now_100ns().
//
// Environment variables read by the library on every call (so a test can set them before the first load):
//   FAKE_NDI_VERSION  dotted version that version() reports, default 6.4.0.2
//   FAKE_NDI_CPU      "0": initialize() fails like on a processor that NDI does not support
//   FAKE_NDI_HOLE     any value: the table has no recv_capture_v3 (read when the library is loaded)
// The setters below win over the variables.
#pragma once

#include <cstddef>
#include <cstdint>

#if defined(_WIN32)
#ifdef FAKE_NDI_BUILDING
#define FAKE_NDI_API extern "C" __declspec(dllexport)
#else
#define FAKE_NDI_API extern "C" __declspec(dllimport)
#endif
#else
#define FAKE_NDI_API extern "C" __attribute__((visibility("default")))
#endif

#define FAKE_NDI_HOST "FAKEHOST" // the machine name in "HOST (Name)"

// ---- what a test can hand to a receiver ---------------------------------------------------------------------

struct FakeNdiVideoSpec {
	int xres = 0, yres = 0;
	uint32_t fourcc = 0x59565955u; // NDIlib_FourCC_video_type_e, here UYVY. Known: UYVY UYVA P216 PA16 YV12 I420
	                               // NV12 BGRA BGRX RGBA RGBX
	int line_stride = 0;           // bytes per line of the first plane, 0 = the smallest one that fits
	int frame_rate_n = 30000, frame_rate_d = 1001;
	float aspect = 0.0f;           // picture_aspect_ratio, 0 = xres / yres
	int format_type = 1;           // NDIlib_frame_format_type_e, 1 = progressive
	int64_t timecode = 0;          // 0 = same as timestamp
	int64_t timestamp = 0;         // 0 = now (fake_ndi_now_100ns); INT64_MAX is "undefined" and is passed through
	const uint8_t *data = nullptr; // the whole frame (all planes, with line_stride), copied; null = every byte is fill
	uint8_t fill = 0x80;
	const char *metadata = nullptr; // frame metadata (p_metadata), may be null
};

struct FakeNdiAudioSpec {
	int sample_rate = 48000, no_channels = 2, no_samples = 960;
	int64_t timecode = 0, timestamp = 0; // as in the video
	const float *data = nullptr;         // planar: no_channels blocks of no_samples floats, copied; null = every sample is level
	float level = 0.0f;
};

// ---- what a test can read back ------------------------------------------------------------------------------

struct FakeNdiRecvInfo {
	int id = 0;
	int alive = 0;
	char source_name[256] = {}; // what the receiver was told to connect to ("" = nothing, also after recv_connect(NULL))
	char source_url[256] = {};
	int color_format = 0;       // NDIlib_recv_color_format_e as asked for
	int bandwidth = 0;          // NDIlib_recv_bandwidth_e as asked for
	int allow_video_fields = 0;
	char recv_name[128] = {};
	int connect_calls = 0;      // recv_create_v3 with a source counts as one, and every recv_connect
	int connections = 0;        // what recv_get_no_connections returns now
	int tally_calls = 0, tally_program = 0, tally_preview = 0; // recv_set_tally
	int metadata_sent = 0;                                     // recv_send_metadata
	char last_metadata_sent[512] = {};
	int connection_metadata_added = 0, connection_metadata_cleared = 0;
	int video_queued = 0, audio_queued = 0, metadata_queued = 0;             // waiting for capture
	int video_outstanding = 0, audio_outstanding = 0, metadata_outstanding = 0; // captured, not freed yet
	int64_t video_delivered = 0, audio_delivered = 0, metadata_delivered = 0;   // returned by capture
	int64_t video_dropped = 0, audio_dropped = 0;  // dropped by the queue limit or fake_ndi_drop_frames
	int64_t capture_calls = 0, capture_timeouts = 0;
	int stalled = 0;
};

struct FakeNdiFinderInfo {
	int id = 0;
	int alive = 0;
	int show_local_sources = 0;
	char groups[128] = {};
	char extra_ips[128] = {};
	int64_t get_calls = 0; // find_get_current_sources
	int64_t wait_calls = 0;
};

struct FakeNdiSendInfo {
	int id = 0;
	int alive = 0;
	char name[256] = {};      // as given to send_create
	char full_name[256] = {}; // "FAKEHOST (name)"
	char groups[128] = {};
	int clock_video = 0, clock_audio = 0;
	int connections = 0;      // what send_get_no_connections returns now
	int64_t video_frames = 0; // all calls of send_send_video_v2 and _async_v2 with a buffer
	int64_t video_async_frames = 0;
	int64_t audio_frames = 0; // all audio calls, of any version
	int64_t metadata_sent = 0;
	int connection_metadata_added = 0, connection_metadata_cleared = 0;
	int tally_program = 0, tally_preview = 0;
	char failover[256] = {};
	int touched_too_early = 0; // async buffers that were changed before the next send call or send_destroy
	int bad_calls = 0;         // calls with a null buffer, a too small line stride, an unknown format
};

struct FakeNdiSentVideo {
	int64_t index = 0; // number of the frame, from 0
	int xres = 0, yres = 0;
	uint32_t fourcc = 0;
	int frame_rate_n = 0, frame_rate_d = 0;
	float aspect = 0.0f;
	int format_type = 0;
	int64_t timecode = 0, timestamp = 0;
	int line_stride = 0;
	int64_t data_size = 0;    // bytes of the whole frame as the fake counts them from format, size and stride
	uint64_t checksum = 0;    // of those bytes when the frame was handed over
	int async = 0;            // came through send_send_video_async_v2
	int touched_too_early = 0; // async only: the buffer was changed before it was allowed
	int stride_ok = 1;        // 0 when line_stride is smaller than a line needs
	int has_data = 0;         // fake_ndi_sender_video_data still has a copy
	char metadata[128] = {};
	int64_t called_at = 0;    // fake_ndi_now_100ns() at the call
};

struct FakeNdiSentAudio {
	int64_t index = 0;
	int kind = 0; // 2 = send_send_audio_v2, 3 = send_send_audio_v3, 16 = interleaved 16 bit, 32 = interleaved float
	int sample_rate = 0, no_channels = 0, no_samples = 0;
	int64_t timecode = 0, timestamp = 0;
	int channel_stride_in_bytes = 0; // 0 for the interleaved kinds
	uint64_t checksum = 0;
	int64_t data_size = 0;
	int has_data = 0;
	int64_t called_at = 0;
};

// ---- the library as a whole ---------------------------------------------------------------------------------

FAKE_NDI_API void fake_ndi_reset(void); // all state, settings, sources, history back to the start
FAKE_NDI_API int64_t fake_ndi_now_100ns(void);

FAKE_NDI_API void fake_ndi_set_version(const char *dotted); // "6.1.0.0"; the text becomes "NDI SDK LINUX 10:00:00 Jan  1 2026 6.1.0.0"
FAKE_NDI_API void fake_ndi_set_version_text(const char *raw); // exactly this text, for odd ones
FAKE_NDI_API void fake_ndi_set_cpu_supported(int yes);

FAKE_NDI_API int fake_ndi_initialize_calls(void);
FAKE_NDI_API int fake_ndi_destroy_calls(void);
FAKE_NDI_API int fake_ndi_initialized(void); // 1 between initialize() and destroy()
FAKE_NDI_API int fake_ndi_v6_load_calls(void);
FAKE_NDI_API int fake_ndi_v5_load_calls(void); // must stay 0: the plugin never falls back to version 5

// Misuse that the fake notices: use before initialize, free of a frame that was not handed out or freed twice,
// destroy with frames not freed, use of a destroyed handle, null or too small buffers, bad stride.
FAKE_NDI_API int fake_ndi_error_count(void);
FAKE_NDI_API int fake_ndi_last_error(char *buffer, size_t size);

// Time that every receiver / finder / sender destroy call (resp. every synchronous send call) takes, to test
// closing that is slow, and clocked sending.
FAKE_NDI_API void fake_ndi_set_destroy_delay_ms(int ms);
FAKE_NDI_API void fake_ndi_set_send_delay_us(int us);
// The next `count` calls of send_create return NULL (as NDI does when it cannot make a source).
FAKE_NDI_API void fake_ndi_set_send_create_failures(int count);
// How often send_create was called with a name that another sender still had, also one inside send_destroy (NDI wants
// every name once).
FAKE_NDI_API int fake_ndi_duplicate_creates(void);
// A receiver reports 0 connections for this long after it was told to connect (default 0).
FAKE_NDI_API void fake_ndi_set_connect_delay_ms(int ms);

// ---- sources and finders ------------------------------------------------------------------------------------

FAKE_NDI_API void fake_ndi_add_source(const char *full_name, const char *url); // url may be null; a name that exists is replaced
FAKE_NDI_API void fake_ndi_remove_source(const char *full_name);
FAKE_NDI_API void fake_ndi_clear_sources(void); // only the added ones; senders stay
FAKE_NDI_API int fake_ndi_source_count(void);   // added ones and live senders

FAKE_NDI_API int fake_ndi_finder_count(void); // alive
FAKE_NDI_API int fake_ndi_finder_last(void);  // id of the newest, 0 = none
FAKE_NDI_API int fake_ndi_finder_info(int id, FakeNdiFinderInfo *out); // 1 = found

// ---- receivers ----------------------------------------------------------------------------------------------

FAKE_NDI_API int fake_ndi_receiver_count(void); // alive
FAKE_NDI_API int fake_ndi_receiver_last(void);  // id of the newest one, alive or not, 0 = none
FAKE_NDI_API int fake_ndi_receiver_find(const char *source_full_name); // newest alive one that is told to connect to this name (or url)
FAKE_NDI_API int fake_ndi_receiver_info(int id, FakeNdiRecvInfo *out);  // 1 = found

// Frames for capture. Per receiver, returns 1 when queued. The "_to_source" ones go to every alive receiver
// that is told to connect to that source and return how many got it. Capture hands them out in the order they
// were queued, one per call. Frames of a type for which capture got a null pointer are thrown away.
FAKE_NDI_API int fake_ndi_push_video(int recv_id, const FakeNdiVideoSpec *spec);
FAKE_NDI_API int fake_ndi_push_audio(int recv_id, const FakeNdiAudioSpec *spec);
FAKE_NDI_API int fake_ndi_push_metadata(int recv_id, const char *text);
// type: NDIlib_frame_type_status_change (100), _source_change (101) or _error (4): returned with no payload
FAKE_NDI_API int fake_ndi_push_event(int recv_id, int type);
FAKE_NDI_API int fake_ndi_push_video_to_source(const char *source_full_name, const FakeNdiVideoSpec *spec);
FAKE_NDI_API int fake_ndi_push_audio_to_source(const char *source_full_name, const FakeNdiAudioSpec *spec);
FAKE_NDI_API int fake_ndi_push_metadata_to_source(const char *source_full_name, const char *text);

// A stall: capture returns "none" after its timeout and nothing is handed out, queued frames wait.
// recv_id 0 = every receiver, also those created later.
FAKE_NDI_API void fake_ndi_set_stall(int recv_id, int on);
// What recv_get_no_connections returns: -1 = automatic (1 when the source exists in the list and the connect
// delay has passed, else 0), 0 or more = fixed. recv_id 0 = every receiver, also those created later.
FAKE_NDI_API void fake_ndi_set_recv_connections(int recv_id, int count);
// Counts as dropped frames that never reached the application (shown by recv_get_performance).
FAKE_NDI_API void fake_ndi_drop_frames(int recv_id, int video, int audio);
// When more video frames wait than this, the oldest are dropped and counted. 0 = no limit (default).
FAKE_NDI_API void fake_ndi_set_queue_limit(int video_frames);

// Text of recv_send_metadata number index (0 = first), copied into buffer; returns the length, -1 = none.
FAKE_NDI_API int fake_ndi_recv_sent_metadata(int recv_id, int index, char *buffer, size_t size);

// ---- senders ------------------------------------------------------------------------------------------------

FAKE_NDI_API int fake_ndi_sender_count(void); // alive
FAKE_NDI_API int fake_ndi_sender_last(void);  // id of the newest one, alive or not, 0 = none
FAKE_NDI_API int fake_ndi_sender_find(const char *name); // newest alive one with this name as given to send_create, or its full name
FAKE_NDI_API int fake_ndi_sender_info(int id, FakeNdiSendInfo *out); // 1 = found

// Number of receivers "watching". -1 = automatic (the receivers of this fake that are told to connect to the
// sender's full name), 0 or more = fixed. sender_id 0 = every sender, also those created later.
FAKE_NDI_API void fake_ndi_set_watchers(int sender_id, int count);
// What the receivers of a sender show as tally; send_get_tally reports a change once per call of this function.
FAKE_NDI_API void fake_ndi_set_sender_tally(int sender_id, int on_program, int on_preview);
// Metadata that a receiver sends to the sender; send_capture hands it out.
FAKE_NDI_API void fake_ndi_sender_push_metadata(int sender_id, const char *text);

// Frames that the sender got. index counts from 0; a negative one from the end (-1 = last). The newest 256 are
// kept. Return 1 when it is found. Asking for the newest async frame also checks its buffer at that moment.
FAKE_NDI_API int fake_ndi_sender_video(int sender_id, int64_t index, FakeNdiSentVideo *out);
FAKE_NDI_API int fake_ndi_sender_audio(int sender_id, int64_t index, FakeNdiSentAudio *out);
// Copies of the bytes, only for the newest few frames (default 2, fake_ndi_set_sender_data_keep). Returns the
// size of the data, copies min(size, cap) bytes, -1 = no copy. For audio the bytes are what the call gave, in its own layout.
FAKE_NDI_API int64_t fake_ndi_sender_video_data(int sender_id, int64_t index, uint8_t *buffer, size_t cap);
FAKE_NDI_API int64_t fake_ndi_sender_audio_data(int sender_id, int64_t index, uint8_t *buffer, size_t cap);
FAKE_NDI_API void fake_ndi_set_sender_data_keep(int frames);
// Text of send_send_metadata number index, copied into buffer; returns the length, -1 = none.
FAKE_NDI_API int fake_ndi_sender_sent_metadata(int sender_id, int index, char *buffer, size_t size);
// Looks at the buffer of the last async frame now, and counts it when it was changed. (Done by itself at the
// next send call, at send_destroy and by fake_ndi_sender_video / fake_ndi_sender_info.)
FAKE_NDI_API void fake_ndi_sender_check_now(int sender_id);
