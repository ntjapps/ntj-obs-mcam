# ntj-obs-mcam

An OBS Studio plugin for the phone camera app **ntj-mcam**. The phone app is a separate app and is not public; this repository holds only the plugin. The NDI receiver and the NDI output (below) work without the app. The plugin adds one source for the app, "NTJ MCam Phone". The source asks the phone which protocol it sends (WebRTC, SRT or NDI), shows the matching OBS source, and switches by itself when the operator changes the protocol on the phone.

It also does what the plugin DistroAV did, so DistroAV is not needed:

- **Receive**: the source "NTJ Camera (NDI®)" shows any NDI® camera. Old scenes with DistroAV's "NDI Source" are taken over (see "Move from DistroAV").
- **Send**: Tools, "NTJ NDI output" sends OBS's program picture and sound over NDI.

Both use the free **NDI 6 Runtime**, which you install once: <https://ndi.link/NDIRedistV6>. NDI® is a registered trademark of Vizrt NDI AB, <https://ndi.video/>. If you used DistroAV before, read "Move from DistroAV" below.

The plugin talks to the phone app over a small HTTP interface that belongs to the app (its description is not public). What the plugin sends and checks is described under "How it works".

## Download

Get the Windows installer from the [Releases](../../releases) page of this repository: `ntj-obs-mcam-<version>-windows-x64-installer.exe`, a zip for a portable OBS, and a SHA-256 file to check the download against. Needs OBS Studio 33 or later (64 bit). Install steps are under "Install on Windows".

To build the installer yourself from a checkout, run `./build.sh` (see "Build and test"). Or let GitHub build it: Actions, "release", "Run workflow" (command line: `gh workflow run release.yml --ref <branch or tag>`). The workflow is manual only and has no automatic trigger. It runs the Linux tests and the Windows build and keeps the installer, the zip and the SHA-256 file as a downloadable artifact named `<plugin>-<version>-<commit>`. When it is started on a tag `vX.Y.Z` that equals the version in `CMakeLists.txt`, it also creates a draft release with the same files. A draft stays invisible until a maintainer publishes it.

## How it works

- One thread per source sends `POST /api/receiver` to the phone once a second, with `{"srtPort": N}`. The thread uses a small HTTP client on plain sockets (timeouts of 1 s, 3 s in total per request, answers of at most 64 KB).
- The answer is untrusted. The plugin checks `app`, `api` and every field it uses (protocol, sizes 1 to 7680, latency 0 to 10000, NDI name). The phone address you type is checked too (letters, digits, dots and dashes, or an IPv6 address in brackets).
- The phone only accepts an IP address in the `Host` header. If you type a name, the plugin turns it into an IPv4 address and uses that address everywhere, also in the Browser Source URL.
- Depending on the answer, the plugin source holds one private child source:

| Phone sends | Child | Main settings |
|---|---|---|
| WebRTC | Browser Source | `http://<phone ip>:8080/`, size of the video |
| SRT | Media Source (`ffmpeg_source`) | `srt://0.0.0.0:<SRT port>?mode=listener&latency=<ms * 1000>`, format `mpegts`, 1 MB buffer, no restart on activate, reconnect after 1 s, stays open when hidden |
| NDI | this plugin's own source "NTJ Camera (NDI®)" (`ntj_ndi_source`) | the NDI name from the phone, lowest delay, stays connected when hidden |

- The old child stays on screen until the new one has a picture, at most 5 seconds. Two SRT children never overlap (they would fight for the port), so for SRT the old one is closed first.
- One failed poll does not blank the picture. The phone counts as gone after 5 seconds without a good answer. When the phone says `live: false`, nothing is shown.
- The child is only recreated when something it uses has changed: protocol, size (WebRTC), latency, SRT port, NDI name or phone address.
- Decision logic (status in, clock in, child and status text out) is in `src/decision.cpp`. It has no libobs calls and is unit tested.

## Files

```
LICENSE              GPL version 2 (the plugin is GPL-2.0-or-later)
THIRD_PARTY_NOTICES.md
.github/workflows/release.yml  manual build of the installer (see "Download")
CMakeLists.txt
src/decision.*       decision logic, no libobs
src/http.*           HTTP client and response parser, no libobs
src/poller.*         the polling thread, no libobs
src/phone_client.*   the real request to the phone
src/status_json.cpp  JSON to checked status (libobs obs_data)
src/mcam-source.cpp  the OBS source
src/plugin-main.cpp  module entry
src/doctor_section.* the section of this plugin for the NTJ Doctor, no libobs
src/ndi/runtime.*    finds and loads the NDI Runtime at run time, no libobs
src/ndi/camera.*     the source "NTJ Camera (NDI®)" and the take-over of DistroAV's NDI source
src/ndi/output.*     the NDI output and its window in the Tools menu
src/ndi/output_logic.*, clock.*  decisions, texts and time handling of the above, no libobs
third_party/ndi-headers/  NDI's own headers (MIT licence), nothing else of the NDI SDK
src/doctor/          the NTJ Doctor module, copied unchanged into every NTJ plugin (docs/doctor.md)
data/locale/en-US.ini
tests/unit_tests.cpp, tests/headless_test.cpp, tests/fake_phone.py
tests/doctor_unit_tests.cpp, tests/doctor_headless_test.cpp, tests/fake_frontend.cpp
tests/ndi_*_test.cpp, tests/fake_ndi.*  tests of the NDI parts, on a stand-in for NDI's library
docs/doctor.md       contract of the doctor sections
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
2. Runs the unit tests (address checks, answer validation, decisions, switching, HTTP parser, HTTP client against a local test server, poller thread) and the NDI unit tests (loading the runtime, also one that is too old, time handling, texts, network figures, name cleaning).
3. Runs `tests/ndi_camera_test.cpp` and `tests/ndi_output_test.cpp` in a real libobs, on a stand-in for NDI's library (`tests/fake_ndi.cpp`): receiving, picture and sound, losing and finding the camera, taking over DistroAV's source (also when DistroAV loads first), sending, receivers coming and going, the window. Then `tests/headless_test.cpp`: the built `.so` is loaded into a real libobs under Xvfb (video and audio threads running) and driven against `tests/fake_phone.py`. Instead of the Browser, Media and NDI sources of OBS, the test registers stand-ins with the same ids. They record the settings they are created with and report a picture after a delay.
4. Runs `tests/srt_test.cpp`: the plugin with OBS's real Media Source and a real SRT stream from ffmpeg. The picture and the sound (a sine as AAC mono 48 kHz, checked in OBS's mix) must arrive, follow a new size, a switch to WebRTC and back, and come back after 3 seconds without the phone.
5. Runs `tests/doctor_unit_tests.cpp` (JSON and section checks, privacy, estimate, verdict, measuring plan) and `tests/doctor_headless_test.cpp`, twice (the menu owner is this plugin, or a newer copy of the doctor): real libobs and OBS's x264 encoder, a stand-in for the OBS user interface, two other plugins with good and broken sections, a real small measurement, cancelling, a plugin that starts working or OBS that starts streaming during a measurement, closing the window or OBS during a measurement, and the stream settings of OBS's Advanced output (the preset and bitrate in `streamEncoder.json`).

What `build.sh windows` does, in a mingw-w64 container:

1. Downloads the OBS 33.0.3 source release and the OBS 33.0.3 Windows x64 zip. Both are checked against a pinned SHA-256 and unpacked into their own directories. Nothing from them is run.
2. Uses the headers of `libobs` and the frontend API from the sources and makes import libraries for `obs.dll` and `obs-frontend-api.dll` (taken from the Windows zip) with `gendef` and `dlltool`. It checks that `obs-frontend-api.dll` has every `obs_frontend_*` function that the plugin calls.
3. Cross-compiles the DLL. libgcc, libstdc++ and winpthread are linked statically.
4. Checks with `objdump` that the DLL imports only `obs.dll`, `obs-frontend-api.dll` and Windows system DLLs (never NDI's library: that is loaded at run time), and that the module functions are exported.
5. Builds the installer with NSIS (warnings are errors).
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

The Windows DLL has not been run in OBS on Windows. It is only compiled and checked as described above. The installer has only run in Wine. The version number is in `CMakeLists.txt` (`project(... VERSION ...)`) and the installer gets its name and version from it.

## Install on Windows

You need OBS Studio 33.0 or later (64 bit): the plugin is built against OBS 33.0.3, and OBS refuses plugins built for a newer version than its own.

1. For NDI (receiving an NDI camera, sending OBS over NDI, or a phone that sends NDI): install the free **NDI 6 Runtime** from NDI: <https://ndi.link/NDIRedistV6> (it downloads `NDI 6 Runtime.exe` from downloads.ndi.tv; link checked on 2026-12-24). It is not part of our installer. WebRTC and SRT do not need it. To see whether it is there, open a new Command Prompt and type `echo %NDI_RUNTIME_DIR_V6%`: a folder means yes, the same text again means no.
2. Close OBS.
3. Run `ntj-obs-mcam-<version>-windows-x64-installer.exe`. Windows warns about an unknown publisher, because the installer is not signed: choose "More info", then "Run anyway". If the runtime is missing, the last page of the installer says so and has a link to it.
4. Start OBS. In the log (Help, Log Files) look for `[ntj-obs-mcam] version 0.1.0 (own NDI, no DistroAV needed) loaded`. The version number stays 0.1.0 for every build, so the text in brackets tells this build from an older installer with the same file name; if the line ends with `loaded` right after the version, it is an old build. If you installed the runtime after OBS was started, restart OBS.
5. Windows asks to allow OBS through the firewall for SRT and NDI. Allow it on private networks. SRT needs incoming UDP on the SRT port (default 9999).

Run a newer installer to update. Remove the plugin in the Windows settings, under installed apps: "NTJ MCam for OBS Studio". `/S` installs or removes without questions. DistroAV is not needed. NDI® is a registered trademark of Vizrt NDI AB, <https://ndi.video/>.

Without the installer, for example for a portable OBS: unpack `ntj-obs-mcam-windows-x64.zip` and copy the folder `ntj-obs-mcam` to `C:\ProgramData\obs-studio\plugins\`, or to the folder `plugins` inside a portable OBS. The result must be `...\plugins\ntj-obs-mcam\ntj-obs-mcam.dll` and `...\plugins\ntj-obs-mcam\data\locale\en-US.ini`.

## Use

1. In OBS add a source: "NTJ MCam Phone".
2. Type the phone address: an IP address, or a name, with `:port` if the port is not 8080. The app on the phone shows it at the top left, for example `Cam 1 (192.168.1.24:8080)`; type only the part in brackets. While it is missing, the status line and OBS's log say "Enter the phone address".
3. Leave the SRT port at 9999, or change it if another program uses it. It is sent to the phone with every request.
4. The status line in the properties shows what happens: "Phone not reachable", "Phone is not live", "WebRTC, 1280 x 720", "SRT, 1280 x 720, 120 ms", "NDI, 1280 x 720", "NDI is not available", "SRT is sent to another PC" and so on. The name of the phone stands in front of it, for example "Cam 1: NDI, 1280 x 720". The line is read when the properties open. Press "Refresh status" to read it again.
5. With several phones, give each a name in the app (sending settings, "Name of this camera") and press "Name this source after the phone". Then OBS's source list shows "Cam 1", "Cam 2" and so on.
6. On the phone, press "Go live" and pick the protocol. Changing it while live switches the picture by itself.

## Receive an NDI camera

1. Install the NDI 6 Runtime (see "Install on Windows") and start OBS.
2. Add a source: "NTJ Camera (NDI®)".
3. Pick the camera in the list "Camera". The names look like `COMPUTER (Camera name)`. If it is not in the list, press "Refresh list". You can also type the name.
4. The text under the settings says what happens: "Receiving 1920x1080 at 30.0 fps", "The camera is not there. Waiting for it to come back.", or that the runtime is missing, with the link to it. When the runtime turns up later (you installed it while the window was open), the window updates itself.

Settings: "Keep ready while hidden" is on by default. It keeps the connection open and the picture decoded when the source is not shown, so a cut to it has a picture at once, also after minutes in another scene. It costs network and processor for each camera, so untick it on a slow PC or with many cameras; an unticked camera disconnects about 10 seconds after it was last shown and needs a moment to connect again. "Play the sound of this camera" (on by default) switches the camera's sound off. "Smooth instead of lowest delay" trades some delay for smoother motion; in this mode the sound can come some tens of milliseconds before the picture (measured 48 to 108 ms with the real NDI library), so leave it off when lip sync matters. "Sound gain" and "Ask for hardware decoding" are there for the cases that need them. The source follows NDI's own picture format by itself ("Automatic"); the automatic colour is BT.709 at every size, as NDI's own library does it, and BT.601 can be chosen by hand.

The camera's own sound comes with the picture, and OBS's mixer controls it (volume, mute).

If the camera's connection breaks for a moment, the last picture stays for up to 4 seconds. After that the source shows nothing until the camera is back. While no camera is picked, or the runtime is missing, the text under the settings says so. OBS's log also names each source that has no camera picked ("no NDI sender is chosen").

The phone source above uses this same source for NDI. You do not need to add it yourself for a phone.

## Send OBS over NDI

1. Install the NDI 6 Runtime and start OBS.
2. Open Tools, "NTJ NDI output".
3. Tick "Send OBS's picture and sound over NDI". The default NDI name is `OBS`: receivers see `COMPUTER (OBS)`. Change "NDI name" if you want another one, then press "Use this name" (or close the window): a new name is only used then, because receivers lose the picture while the source is made again under it. The name is cleaned (no `/ \ : * ? " < > | ( )`, at most 40 characters).
4. Choose "Pictures per second" (30 is recommended), "Picture size" (OBS's own size, or 1280x720 to use less network) and the sound level (as in OBS, or +20 dB).
5. Tick "Start sending when OBS starts" if you want it on at every start. A hotkey "NTJ NDI output on/off" is in OBS's settings, under Hotkeys.

The window shows the state: "Off", "Ready, nobody is watching", or "Sending 1080p30, about 113 Mbps for each receiver" (the number of receivers is not shown: NDI counts a Windows receiver as two connections). If the NDI source cannot be made, the window says so in red and tries again every few seconds. The settings are kept per PC in OBS's configuration folder for this plugin (a portable OBS uses its own folder); the hotkey is kept in the scene collection. While nobody watches, the output does nothing and OBS is not slowed down. It sends OBS's program picture (what the stream and recording get) and OBS's main sound mix. While it sends, OBS locks its video settings (size, frame rate, colour format).

To check that it works: on another PC with NDI Tools (free from NDI, <https://ndi.video/>) open "Studio Monitor" and choose `COMPUTER (OBS)`, or add an "NTJ Camera (NDI®)" source in a second OBS.

Windows asks about the firewall when something connects the first time. Allow OBS on private networks. PC and receiver must be on the same network.

## Move from DistroAV

You have removed DistroAV from OBS (or you will). Do this:

1. Install the NDI 6 Runtime from <https://ndi.link/NDIRedistV6> if this PC does not have it.
2. Close OBS.
3. Run our installer.
4. Open OBS. Your old scenes with DistroAV's "NDI Source" show their cameras again by themselves. This plugin takes the source over and finds the camera by the name that was saved in the scene. A camera whose sound was switched off there stays off. A source that was hidden keeps its connection ready, as before (see "Keep ready while hidden" above). In the source list the type is called "NDI® Source (taken over by NTJ Camera)".
5. Look at each camera once: picture and sound. If a camera is not there, open its properties, choose it again and press "Refresh list".
6. To send OBS over NDI again: Tools, "NTJ NDI output". Type the name you used before in DistroAV (for example `OBS PGM`), press "Use this name" and tick "Start sending when OBS starts". Receivers that looked for `COMPUTER (OBS PGM)` find it again by that name. DistroAV's output setting is not taken over: it must be set here again.

What does not come over:

- DistroAV's NDI output setting (see step 6).
- DistroAV's filters. There is no preview output, no output of a single source or scene and no output groups here. A scene that has such a filter shows no error, but the filter does nothing.
- DistroAV's own settings.

If DistroAV is installed again: do not use both. Remove DistroAV first. When OBS finds the NDI source type already provided by another plugin, this plugin leaves that type alone and the old sources then belong to DistroAV; the new source "NTJ Camera (NDI®)" works on its own either way. Two NDI outputs with the same name cannot both send, so only one plugin may send as `OBS`.

If you remove this plugin, scenes keep the settings of the taken-over sources, so DistroAV finds them again.

## Doctor

Tools, "NTJ Doctor" opens a window that tells in plain English what this PC and this OBS can do and what the settings of the NTJ plugins cost: a verdict (Fine, Tight, Too much for this PC) with one piece of advice; processor, memory, graphics adapter (and whether OBS draws in software), free disk; OBS's canvas, frame rate, encoder and its lagged, skipped and dropped frames; which encoders exist (Quick Sync, NVENC, AMF, x264), NDI, SRT and Browser Source; and, per plugin, processor share, upload, download, disk per hour and how long the free space lasts, with cheaper choices and their saving. For this plugin the download of each phone is shown, with a note that full NDI does not fit through a home router.

- "Check again" reads everything again. "Save report" writes a text file (no keys, addresses or user names; the disk is shown as a drive only).
- "Measure this PC" encodes about 20 seconds at most of synthetic pictures with the real encoders and replaces the rough estimates with measured numbers. It is refused while OBS streams or records, can be cancelled, and runs at low priority. Results are kept per processor and OBS version.
- Without a measurement the figures are marked "a rough estimate".
- While the window is closed the doctor runs nothing. One entry appears in the menu even when several NTJ plugins are installed. How it works and how a plugin adds its section: `docs/doctor.md`.

## Limits

- The Doctor was not seen in OBS on Windows, and the hardware encoders (Quick Sync, AMF) were not run on real hardware. NVENC is never tried by the doctor: its soft encoder asks OBS for the mix of its video and OBS crashes when it gets a video of our own. The graphics adapter name and the low priority of the measurement on Windows are untested. On Linux it was tested with real libobs and x264 and a stand-in for OBS's menu and window.
- Untested on Windows, with a real phone, and with the real Browser Source. On Linux it was tested with the real Media Source (OBS 32.1.0, part of `build.sh`).
- The NDI parts (receiving, sending, the take-over, the window) are tested in a real libobs against a stand-in for NDI's library. The real NDI 6 library (6.4.0.2) was tried by loading it, sending and receiving by name and by address, between processes and between Windows and Linux, and with the plugin in the real `obs.dll` in Wine (OpenGL renderer, camera to OBS to NDI output to receiver). It was not tried on real Windows, with the D3D11 renderer, a graphics card, a real network or Wi-Fi, a real phone or NDI camera, or OBS's window (menu, dialogs, hotkey). Treat the first run on the real PC as a test, and keep the stream's scenes safe until you have seen each camera.
- A sender that hands over the picture later than the sound (a phone that encodes first) can be out of sync by that difference, about 60 ms measured with a test sender; the plugin keeps the sender's own time stamps and does not read its time codes. Look at a phone's lip sync once before the show.
- Sending at 30 pictures per second from OBS at 60 with a 30 fps camera in the program repeated about 1 picture in 9 in a test (the two rhythms meet at an unlucky phase). Choose 60 for moving pictures.
- On Linux, compressed NDI (HX) needs FFmpeg 7's `libavcodec.so.61`; with another version the NDI library itself sends a picture saying "Video decoder not found", and the status line still says "Receiving". Not seen on Windows, which was not tried with HX.
- Cameras that connect in the first moments after OBS started (all at once) wait together for their address, up to about 0.7 seconds, then NDI's own discovery; later connections do not wait. On Linux the NDI runtime also needs the package `libavahi-client3`; Linux is only used for the tests here.
- NDI out is full NDI only. Devices and programs that take only compressed NDI (NDI HX) cannot show it.
- Full NDI needs a lot of network: about 113 Mbps at 1080p30, 137 Mbps at 1080p60, 75 Mbps at 720p30 and 103 Mbps at 720p60 for each receiver (measured with one receiver; other sizes in proportion). That means a network cable and gigabit ports and cables all the way to the receiver. Wi-Fi is too slow. "1280x720" in the output window saves network, not processor.
- The sound of the NDI output follows OBS's own sound handling and is not held back to match the picture. A receiver that plays at once can hear it a little late. The window says so when it is 60 ms or more behind, and then restarting OBS clears it. The stream and the recording are not affected. In OBS's colour format BGRA the picture goes out as BGRX (alpha ignored), so empty parts of the program show black.
- The phone's compressed NDI stops after 5 minutes in the phone app (a limit of the phone app). The picture then stops while the phone still says it is live. The status line says that the picture has stopped.
- NDI discovery needs PC and camera on the same network. NDI groups are not supported.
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

GPL-2.0-or-later. The full text of version 2 is in [LICENSE](LICENSE). You may use, change and share the plugin under version 2 of the licence, or (at your option) any later version.

The plugin links against libobs, which is GPL-2.0-or-later, so the plugin has the same licence. The Windows installer carries the same licence in its file information. Other parts and their licences: [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

NDI® is a registered trademark of Vizrt NDI AB, <https://ndi.video/>. This plugin is not made, approved or supported by Vizrt NDI AB. The NDI runtime is not part of this repository or of the installer.
