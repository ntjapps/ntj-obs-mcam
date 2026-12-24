# ntj-obs-mcam

An OBS Studio plugin for the phone camera app **ntj-mcam**. It adds one source, "NTJ MCam Phone". The source asks the phone which protocol it sends (WebRTC, SRT or NDI), shows the matching OBS source, and switches by itself when the operator changes the protocol on the phone.

The contract with the phone app is `docs/control-api.md` in the project **ntj-mcam** (`/home/GitProjects/ntj-mcam/docs/control-api.md`). This plugin follows it. Change both together.

## How it works

- One thread per source sends `POST /api/receiver` to the phone once a second, with `{"srtPort": N}`. The thread uses a small HTTP client on plain sockets (timeouts of 1 s, 3 s in total per request, answers of at most 64 KB).
- The answer is untrusted. The plugin checks `app`, `api` and every field it uses (protocol, sizes 1 to 7680, latency 0 to 10000, NDI name). The phone address you type is checked too (letters, digits, dots and dashes, or an IPv6 address in brackets).
- The phone only accepts an IP address in the `Host` header. If you type a name, the plugin turns it into an IPv4 address and uses that address everywhere, also in the Browser Source URL.
- Depending on the answer, the plugin source holds one private child source:

| Phone sends | Child | Main settings |
|---|---|---|
| WebRTC | Browser Source | `http://<phone ip>:8080/`, size of the video |
| SRT | Media Source (`ffmpeg_source`) | `srt://0.0.0.0:<SRT port>?mode=listener&latency=<ms * 1000>`, format `mpegts`, 1 MB buffer, no restart on activate, reconnect after 1 s, stays open when hidden |
| NDI | NDI Source of DistroAV (`ndi_source`) | the NDI name from the phone, lowest latency, keeps running when hidden |

- The old child stays on screen until the new one has a picture, at most 5 seconds. Two SRT children never overlap (they would fight for the port), so for SRT the old one is closed first.
- One failed poll does not blank the picture. The phone counts as gone after 5 seconds without a good answer. When the phone says `live: false`, nothing is shown.
- The child is only recreated when something it uses has changed: protocol, size (WebRTC), latency, SRT port, NDI name or phone address.
- Decision logic (status in, clock in, child and status text out) is in `src/decision.cpp`. It has no libobs calls and is unit tested.

## Files

```
CMakeLists.txt
src/decision.*       decision logic, no libobs
src/http.*           HTTP client and response parser, no libobs
src/poller.*         the polling thread, no libobs
src/phone_client.*   the real request to the phone
src/status_json.cpp  JSON to checked status (libobs obs_data)
src/mcam-source.cpp  the OBS source
src/plugin-main.cpp  module entry
data/locale/en-US.ini
tests/unit_tests.cpp, tests/headless_test.cpp, tests/fake_phone.py
installer/windows.nsi  Windows installer (NSIS)
docker/              scripts that run inside the build containers
build.sh             tests and builds, in Docker
```

## Build and test

Everything runs in Docker. Nothing is installed on the host. It needs Docker, network access and about 2.5 GB of free memory.

```
./build.sh            # Linux tests and Windows build
./build.sh linux      # only the Linux part
./build.sh windows    # only the Windows DLL and installer
```

Every container is limited to 1500 MB of memory and 2 CPUs. `build.sh` refuses to start when less than 2.5 GB is free or when a `flutter-cli` container is running.

What `build.sh linux` does, in an Ubuntu 26.04 container (OBS 32.1.0 packages):

1. Builds with `-Wall -Wextra -Werror`.
2. Runs the unit tests (address checks, answer validation, decisions, switching, HTTP parser, HTTP client against a local test server, poller thread).
3. Runs `tests/headless_test.cpp`: the built `.so` is loaded into a real libobs under Xvfb (video and audio threads running) and driven against `tests/fake_phone.py`. Instead of the Browser, Media and NDI sources of OBS, the test registers stand-ins with the same ids. They record the settings they are created with and report a picture after a delay.
4. Runs `tests/srt_test.cpp`: the plugin with OBS's real Media Source and a real SRT stream from ffmpeg. The picture and the sound (a sine as AAC mono 48 kHz, checked in OBS's mix) must arrive, follow a new size, a switch to WebRTC and back, and come back after 3 seconds without the phone.

What `build.sh windows` does, in a mingw-w64 container:

1. Downloads the OBS 33.0.3 source release and the OBS 33.0.3 Windows x64 zip. Both are checked against a pinned SHA-256 and unpacked into their own directories. Nothing from them is run.
2. Uses the headers of `libobs` from the sources and makes an import library for `obs.dll` (taken from the Windows zip) with `gendef` and `dlltool`.
3. Cross-compiles the DLL. libgcc, libstdc++ and winpthread are linked statically.
4. Checks with `objdump` that the DLL imports only `obs.dll`, `KERNEL32.dll`, `WS2_32.dll` and `msvcrt.dll`, and that the module functions are exported.
5. Builds the installer with NSIS.
6. Tries the installer in Wine: refuses an OBS that is too old, installs, replaces the old folder layout, updates, stops while the DLL is in use, removes only its own files.

Result in `dist/` (not in git):

```
dist/linux/ntj-obs-mcam/bin/64bit/ntj-obs-mcam.so
dist/linux/ntj-obs-mcam/data/locale/en-US.ini
dist/ntj-obs-mcam-<version>-windows-x64-installer.exe
dist/ntj-obs-mcam-windows-x64.zip
dist/windows/ntj-obs-mcam/ntj-obs-mcam.dll
dist/windows/ntj-obs-mcam/data/locale/en-US.ini
```

The Windows DLL has not been run in OBS on Windows. It is only compiled and checked as described above. The installer has only run in Wine.

## Install on Windows

You need OBS Studio 33.0 or later (64 bit): the plugin is built against OBS 33.0.3, and OBS refuses plugins built for a newer version than its own. For NDI, which the phone uses unless you choose another protocol, you also need [DistroAV](https://github.com/DistroAV/DistroAV) and the NDI runtime.

1. Close OBS.
2. Run `ntj-obs-mcam-<version>-windows-x64-installer.exe`. Windows warns about an unknown publisher, because the installer is not signed: choose "More info", then "Run anyway".
3. Start OBS. In the log (Help, Log Files) look for `[ntj-obs-mcam] version ... loaded`.
4. Windows asks to allow OBS through the firewall for SRT. Allow it on private networks. SRT needs incoming UDP on the SRT port (default 9999).

Run a newer installer to update. Remove the plugin in the Windows settings, under installed apps: "NTJ MCam for OBS Studio". `/S` installs or removes without questions.

Without the installer, for example for a portable OBS: unpack `ntj-obs-mcam-windows-x64.zip` and copy the folder `ntj-obs-mcam` to `C:\ProgramData\obs-studio\plugins\`, or to the folder `plugins` inside a portable OBS. The result must be `...\plugins\ntj-obs-mcam\ntj-obs-mcam.dll` and `...\plugins\ntj-obs-mcam\data\locale\en-US.ini`.

## Use

1. In OBS add a source: "NTJ MCam Phone".
2. Type the phone address: an IP address, or a name, with `:port` if the port is not 8080.
3. Leave the SRT port at 9999, or change it if another program uses it. It is sent to the phone with every request.
4. The status line in the properties shows what happens: "Phone not reachable", "Phone is not live", "WebRTC, 1280 x 720", "SRT, 1280 x 720, 120 ms", "NDI, 1280 x 720", "DistroAV is not installed", "SRT is sent to another PC" and so on. The name of the phone stands in front of it, for example "Cam 1: NDI, 1280 x 720". The line is read when the properties open. Press "Refresh status" to read it again.
5. With several phones, give each a name in the app (sending settings, "Name of this camera") and press "Name this source after the phone". Then OBS's source list shows "Cam 1", "Cam 2" and so on.
6. On the phone, press "Go live" and pick the protocol. Changing it while live switches the picture by itself.

## Limits

- Untested on Windows, with a real phone, and with the real Browser Source. On Linux it was tested with the real Media Source (OBS 32.1.0, part of `build.sh`) and, by hand on 2026-12-24, with DistroAV 6.1.1 and NDI 6.4: full NDI and NDI HX3 from the app's own sending code, 480p to 1080p, each with its picture in under a second. OBS's preview and program state reached the phone's code too (tally, NDI only).
- libobs does not allow a composite source to have the audio flag. The audio of the child reaches the mix, but this source has no fader or mute button of its own in the audio mixer. Use the volume of the scene item or the child, or hide the source. The sound of the phone's microphone comes with the video in every protocol and is turned on in the app (it is off at first, and the stream is silent until then).
- A Browser Source gives no sign that the video plays. WebRTC counts as having a picture 1.5 seconds after the child is created.
- The SRT settings (`fflags=nobuffer`, 0.5 s probing) were tried on one PC only: the first picture came after about 1 second in FFmpeg and 2 seconds in OBS, and the delay did not grow in 12 seconds. They have not been tried with a phone on Wi-Fi. Raise the latency on the phone if the picture breaks up.
- Two plugin sources with the same SRT port cannot both receive. The phone sends SRT to one receiver only.
- A name is resolved to an IPv4 address only. An IPv6 address can be typed in brackets.
- The source keeps asking the phone while it exists, also when it is not shown. For SRT this keeps this PC as the receiver of the phone. Remove the source or close OBS to free the place; the phone drops a receiver after 5 seconds of silence.
- The phone allows 6 connections at once per PC. Each source uses one for a moment every second, so keep the number of sources small.
- Name lookups cannot be interrupted. If one hangs, the polling thread is let go 2 seconds after the source is removed. It touches no OBS state.
- The connection is plain HTTP without login, as in the contract. Use it on a trusted network.

## Licence

The plugin links against libobs, which is GPL-2.0-or-later. A plugin that links libobs is therefore GPL-2.0-or-later as well when it is given to other people. Inside the company this has no effect. It matters only if the plugin leaves the company. Then the source code must be offered under the same licence, and the licences of the other parts have to fit (the static runtime of mingw-w64 has an exception for this use).
