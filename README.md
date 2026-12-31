# ntj-obs-mcam

A plugin for OBS Studio on Windows, Linux and macOS. It brings cameras into OBS over the network, and it can send the picture of OBS to other PCs over the network.

It uses NDI® for part of this. NDI® is a registered trademark of Vizrt NDI AB, <https://ndi.video/>.

**State: version 0.1.2, an early version.** Test machines without a graphics card start the real OBS with it on Windows, Ubuntu and macOS and connect it to a stand-in for a phone. It has not been used with a real phone, a real NDI camera or on a real streaming PC or Mac. Treat the first run on your computer as a test, and keep a stream's scenes safe until you have seen every camera. Details: [What was tested](#what-was-tested).

## Contents

- For the media team: [What it does](#what-it-does) | [What you need](#what-you-need) | [Install](#install) | [First use](#first-use) | [All settings](#all-settings) | [Example setups](#example-setups) | [The other NTJ plugins](#together-with-the-other-ntj-plugins) | [NTJ Doctor](#ntj-doctor) | [Resource use and delay](#resource-use-and-delay) | [Problems and solutions](#problems-and-solutions) | [Known limits](#known-limits)
- For developers: [How it works](#how-it-works) | [Building and testing](#building-and-testing) | [What was tested](#what-was-tested) | [Licence](#licence)

## What it does

| You want to | Use this in OBS | Needs the NDI 6 Runtime |
|---|---|---|
| Show a phone that runs the camera app Bildfunk | Source "Bildfunk Phone" | Only when the phone sends NDI |
| Show an NDI camera, or another PC that sends NDI | Source "NTJ Camera (NDI®)" | Yes |
| Send the picture and sound of OBS to other PCs | Tools, "NTJ NDI output" | Yes |
| Send the picture of OBS, compressed, to one program in the same network that takes WHIP | Tools, "Send program by WHIP" | No |
| Lay the words of a song, or another still picture with transparency, from a program on another PC over your cameras | Source "NTJ Network Picture (transparent)" | No |
| See whether this PC can carry all of it | Tools, "NTJ Doctor" | No |

- **The phone source follows the phone.** The phone can send in three ways ("protocols"): WebRTC, SRT or NDI. The source asks the phone which one it uses and shows the right picture. When somebody changes the protocol on the phone, OBS switches by itself.
- **It replaces DistroAV.** DistroAV is another NDI plugin for OBS. You do not need it any more. Old scenes with DistroAV's "NDI Source" are taken over, see [Move from DistroAV](#move-from-distroav).

What it does not do:

- It does not contain the phone app. The app Bildfunk is a separate app and is not public. It was called NTJ MCam before; phones with the old name work the same. This plugin keeps its name NTJ MCam. Everything about NDI cameras and the NDI output works without the app.
- It does not contain the NDI 6 Runtime. That is free software from NDI, and you install it once.
- It does not stream to YouTube or Instagram and it does not record. OBS does that, or the [other NTJ plugins](#together-with-the-other-ntj-plugins).
- It sends OBS's program picture only: no preview, no single source or scene.
- It sends full NDI only, not the compressed kind (NDI HX).

### Words used here

| Word | Meaning |
|---|---|
| Program | The picture that OBS sends to the stream and the recording |
| Receiver | A PC, program or device that shows an NDI picture |
| Protocol | The way a picture travels over the network: WebRTC, SRT or NDI |
| Full NDI | NDI with little compression. It needs a lot of network, about 113 Mbps for 1080p at 30 pictures per second. |
| NDI HX | NDI with strong compression, about 10 Mbps for each camera |
| WHIP | A way to hand a WebRTC picture to a server. The server gives an address and often a token. |
| Token | A long password that the server shows. Whoever has it can send to the server. |
| Latency | Delay. For SRT, a higher latency helps when the network is not steady. |
| 1080p, 720p | Pictures of 1920x1080 and 1280x720 |

## What you need

- **OBS Studio on one of these systems.** OBS refuses plugins that were built for a newer version than its own.

  | System | OBS Studio | A phone can send | Also needed |
  |---|---|---|---|
  | Windows, 64 bit | 33.0 or later | WebRTC, SRT, NDI | The right to install programs (administrator) |
  | Ubuntu 26.04, 64 bit (x86_64), **OBS from the OBS project's own `.deb`** | 33.0 or later | WebRTC, SRT, NDI | The right to install programs (`sudo`), or use the `.tar.gz` |
  | Ubuntu 26.04, 64 bit (x86_64), OBS from Ubuntu (`apt install obs-studio`) | 32.1 | **SRT, NDI. No WebRTC:** Ubuntu's OBS has no Browser Source. | The same |
  | macOS 13 or later, Apple Silicon or Intel | 33.0 or later | WebRTC, SRT, NDI | Permission for OBS to use the local network, see [below](#4-let-obs-use-the-network) |

  On Linux only Ubuntu 26.04 was tried. Ubuntu 24.04 has OBS 30, which is too old. **OBS from Flathub (Flatpak) is not supported**: nobody has tried the plugin there.
- **For NDI: the free NDI 6 Runtime** (on Linux the NDI library), see [step 2](#2-install-the-ndi-6-runtime-only-for-ndi). Version 6.4 or newer is best: with older ones OBS can freeze when it stops sending NDI. WebRTC and SRT do not need it.
- **For Send program by WHIP: the OBS of the OBS project.** The OBS from Ubuntu's own packages (`apt install obs-studio`) has no WHIP output.
- **For a phone:** the app Bildfunk on the phone, and phone and computer on the same trusted network. WebRTC needs OBS's own Browser Source, and SRT needs OBS's own Media Source. OBS's log says which of the two your OBS has, see [Check that OBS has loaded it](#5-check-that-obs-has-loaded-it).
- **For full NDI, in or out: a network cable** and gigabit ports and cables all the way. Wi-Fi is too slow for it. See [Network](#network) for the numbers.

## Install

### 1. Download

Open the [Releases](../../releases) page of this repository. If the page is empty, there is no finished release yet. A release has these files:

| File | For |
|---|---|
| `ntj-obs-mcam-<version>-windows-x64-installer.exe` | Windows. Most people want this one. |
| `ntj-obs-mcam-<version>-windows-x64.zip` | A portable OBS on Windows |
| `ntj-obs-mcam-<version>-linux-x86_64.deb` | Ubuntu |
| `ntj-obs-mcam-<version>-linux-x86_64.tar.gz` | Ubuntu, for one user, without `sudo` |
| `ntj-obs-mcam-<version>-macos-universal.pkg` | macOS, Apple Silicon and Intel in one file |
| `ntj-obs-mcam-<version>-SHA256SUMS.txt` | The check numbers (SHA-256) of all files above. With them you can see that a download is complete and unchanged. |

Two test builds of the same version have the same file names. The check number tells them apart.

### 2. Install the NDI 6 Runtime (only for NDI)

You need it for NDI cameras, for sending OBS over NDI, and for a phone that sends NDI.

**Windows**

1. Open <https://ndi.link/NDIRedistV6>. It downloads `NDI 6 Runtime.exe` from downloads.ndi.tv (link checked on 2026-12-24).
2. Run it.

**macOS**

Open <https://ndi.link/NDIRedistV6Apple>, which is NDI's address of its runtime for macOS, and install what it downloads. The plugin looks for `/usr/local/lib/libndi.dylib`. Nobody has tried this step here yet.

**Linux**

NDI has no installer of the runtime alone for Linux. The library is part of the free NDI SDK for Linux, <https://ndi.video/for-developers/ndi-sdk/>, under NDI's own licence.

1. Get the SDK from NDI and unpack it.
2. Copy `libndi.so.6` for x86_64 (with the file it points to) to `/usr/local/lib` and run `sudo ldconfig`.
3. Run `sudo apt install libavahi-client3 avahi-daemon`. The NDI library does not load without the first, and finds nothing without the second.

The plugin also takes the library from the folder in the environment variable `NDI_RUNTIME_DIR_V6`. For compressed NDI (HX) the library needs FFmpeg 7's `libavcodec.so.61`. With another version it sends a picture that says "Video decoder not found", and the status line still says "Receiving". Ubuntu 26.04 has FFmpeg 8, so use full NDI there.

**Is it there?** On Windows, to see whether the PC already has it, open a **new** Command Prompt and type `echo %NDI_RUNTIME_DIR_V6%`. If it shows a folder, the runtime is there. If it shows the same text again, it is not.

### 3. Install the plugin

**Windows**

1. Close OBS.
2. Run the installer. Windows asks for administrator rights. It also warns about an unknown publisher, because the installer is not signed. Choose "More info", then "Run anyway".
3. Read the last page. It says whether this PC has the NDI 6 Runtime, and shows a link when it does not.
4. Start OBS. If you installed the runtime while OBS was open, restart OBS.

**Ubuntu**

1. Close OBS.
2. Open a terminal in the folder of the download and run `sudo apt install ./ntj-obs-mcam-<version>-linux-x86_64.deb`. Over an earlier build, add `--reinstall` ([Update](#update)).
3. Start OBS.

Without `sudo`, for your user only: unpack the `.tar.gz` into OBS's own folder for plugins instead.

```
mkdir -p ~/.config/obs-studio/plugins
tar -xzf ntj-obs-mcam-<version>-linux-x86_64.tar.gz -C ~/.config/obs-studio/plugins
```

Use one of the two ways, not both.

**macOS**

1. Quit OBS.
2. Open the `.pkg`. **macOS stops it the first time**, because this project has no paid Apple developer certificate: the plugin is not checked by Apple ("notarized"), and macOS cannot say who made it. Compare the check number first (`shasum -a 256 <file>`).
3. If you trust it, open System Settings, Privacy & Security, scroll down to the message about the file and choose "Open Anyway". macOS asks for your password.
4. Open the `.pkg` again and follow the installer. It installs for you only, not for other users of the Mac.
5. Start OBS.

OBS itself loads the plugin without another question.

### 4. Let OBS use the network

| System | What to do |
|---|---|
| Windows | When Windows asks about the firewall, allow OBS on **private networks**. |
| Ubuntu | Nothing, unless you use a firewall. Then allow OBS's ports in it, for example `sudo ufw allow 9999/udp` for SRT and `sudo ufw allow 5353/udp` for the search for phones. NDI uses many ports, TCP and UDP. |
| macOS 15 or later | macOS asks whether OBS may find and use devices on the local network. **Choose "Allow".** Without it OBS gets no phone, no list of phones, no NDI and no network picture, also with a typed address, and Send program by WHIP does not reach a server in your network. To change it later: System Settings, Privacy & Security, Local Network, turn on OBS, then restart OBS. If the firewall of macOS is on, allow incoming connections for OBS there too. |

SRT and NDI need this, and the list of phones may need it too. SRT needs incoming UDP on the SRT port, which is 9999 unless you change it. Send program by WHIP and the network picture only call the other computer, so there the firewall of that computer matters most; the picture of WHIP goes over UDP.

### 5. Check that OBS has loaded it

In OBS, open Help, Log Files, and look at the current log for these lines:

```
[ntj-obs-mcam] version 0.1.2 loaded
[ntj-obs-mcam] Browser Source (for WebRTC): yes, Media Source (for SRT): yes
```

A "no" in the second line means that this OBS cannot show a phone that sends that way.

### Update

Close OBS and install the newer file in the same way over the old one. On Ubuntu, use `sudo apt install --reinstall ./ntj-obs-mcam-<version>-linux-x86_64.deb`: without `--reinstall`, apt can keep the old files without an error when both have the same version number, such as a test build and the release. With the `.tar.gz`, delete the old folder first. Your scenes and settings stay.

### Uninstall

Close OBS first.

| System | How |
|---|---|
| Windows | Open the installed apps in the Windows settings and remove "NTJ MCam for OBS Studio". |
| Ubuntu, `.deb` | `sudo apt remove ntj-obs-mcam` |
| Ubuntu, `.tar.gz` | Delete the folder `~/.config/obs-studio/plugins/ntj-obs-mcam`. |
| macOS | Delete `ntj-obs-mcam.plugin` in `~/Library/Application Support/obs-studio/plugins`. In the Finder: menu Go, Go to Folder. |

This removes only the plugin's own program files. Your scenes stay as they are, and the settings of the NDI output and of Send program by WHIP (with its token) and the files of the NTJ Doctor stay in OBS's configuration folder. The NDI 6 Runtime is a separate program and stays too.

### Portable OBS on Windows, or without the installer

1. Close OBS.
2. Unpack the zip.
3. Copy the folder `ntj-obs-mcam` into the folder `plugins` inside the portable OBS, next to its folder `bin`. Make the folder `plugins` if it is not there. For a normal OBS, copy it to `C:\ProgramData\obs-studio\plugins\`.

The result must look like this:

```
...\plugins\ntj-obs-mcam\ntj-obs-mcam.dll
...\plugins\ntj-obs-mcam\data\locale\en-US.ini
```

To update, replace the folder. To remove the plugin, delete the folder.

### Install without questions (Windows)

For somebody who looks after many PCs: `/S` after the installer's name installs without questions. To remove without questions, run `"C:\ProgramData\obs-studio\plugins\ntj-obs-mcam\uninstall.exe" /S`. Both need administrator rights. With `/S` the installer:

- installs also when it does not find OBS on the PC,
- ends with exit code 3 when OBS is older than 33.0,
- ends with exit code 2 when OBS still uses the plugin. Close OBS and run it again.

## First use

### Show a phone

1. Put the phone and the PC on the same network and open the app on the phone.
2. In OBS, add a source: **"Bildfunk Phone"**.
3. Choose the phone in the list **"Phone"**. It shows the name and the address, for example `Cam 1 (192.168.1.24)`. The list fills itself, usually within a second or two. If the phone is missing, press **"Search again"**. If it still does not come, [type the address](#type-the-address-by-hand).
4. Leave the **SRT port on this PC (for SRT only)** at 9999. WebRTC and NDI do not use it.
5. On the phone, pick the protocol and press "Go live". With NDI, the app sends full NDI. It needs a lot of network, see [Network](#network).
6. Press **"Refresh status"** and read the status line. It should say something like "Cam 1: SRT, 1280 x 720, 120 ms", "Cam 1: WebRTC, 1280 x 720" or "Cam 1: NDI, 1280 x 720". The 120 ms is the SRT delay that is set on the phone. Behind it is the [codec](#the-codec-h265-or-h264) that the phone uses, when the phone says it.

You can change the protocol on the phone while it is live. The old picture stays until the new one is there, for at most 5 seconds. From SRT to SRT, for example after a change of the delay, there is a short gap.

**When the phone gets another address.** OBS remembers which phone you chose, not only its address. When the phone does not answer there any more, for example after a restart of the router, the plugin looks for the same phone and goes on at its new address. If another phone has the old address now, its picture is not shown. After a start of OBS the last address is tried first, so nothing has to be searched when the phone is still there.

#### Type the address by hand

Leave "Phone" at **"Type the address by hand"** and type the **Phone address (port 8080)**. The app shows it at the top left, for example `Cam 1 (192.168.1.24:8080)`. `192.168.1.24` is enough: the plugin adds port 8080 by itself. Scenes that were made before the list came work like this and stay as they are.

You need this when:

- the network does not pass the search on. Guest Wi-Fi often keeps devices apart (then the typed address does not work either), and some routers and company networks block only the search (mDNS). A VPN on the PC or on the phone can do it too.
- phone and PC are in different parts of a larger network,
- the app is too old: it needs a version that can be found, and older ones are not in the list.

A typed address is never searched. When the phone gets another one, type the new one, or give the phone a fixed address in the router.

**Sound.** The phone's microphone comes with the picture in every protocol. You turn it on in the app: it is off at first, and the stream is silent until then.

**ON AIR and PREVIEW on the phone.** With every protocol the plugin tells the phone what OBS does with it: ON AIR while the source is visible in the program, PREVIEW while it is visible in the scene that Studio Mode has in its preview. Without Studio Mode there is no PREVIEW. The phone needs a version of the app that knows this (after build 2); older ones show it with NDI only. When OBS closes or the network fails, the phone turns it off after about 5 seconds. Not tried with a real phone yet.

**Several phones.** Add one source for each phone. Give each phone a name in the app (sending settings, "Name of this camera"), then press **"Name this source after the phone"** in OBS. The source list then shows "Cam 1", "Cam 2" and so on. If more than one phone sends SRT, give each source its own SRT port, for example 9999, 10000 and 10001.

#### The codec: H.265 or H.264

The codec is the way the phone compresses the picture. H.265 needs less network than H.264 for the same picture. The status line in the source's properties shows the one that is in use now, on a coloured field:

| Field | Codec |
|---|---|
| Green | H.265 |
| Blue | H.264 |
| Grey | VP8, VP9 or AV1 |

The name is always written on it. There is no field when the phone does not say its codec (older versions of the app), when no picture comes, and with full NDI. The list "Phone" shows the name without a colour, because OBS cannot colour the entries of a list, and only for a phone whose picture a source gets now. OBS's log and the NTJ Doctor have the name as plain text too.

With **WebRTC**, phone and OBS agree on the codec by themselves:

| OBS | Codec from the phone |
|---|---|
| 33 or newer | H.265 when the graphics chip of the PC can decode it and "Enable Browser Source Hardware Acceleration" is on (OBS Settings, Advanced). Otherwise H.264. |
| 31 to 32.1.2 | H.264, in the better "High" profile when the phone has it |

A phone with an older version of the app sends H.264 as before. **None of this was tried with a real phone.** What was seen: OBS 33.0.3 offers H.265 on a Mac with Apple Silicon, and does not on test machines without a graphics chip (Windows, Mac with Intel). The Windows and macOS files of this plugin need OBS 33 anyway.

### Show an NDI camera

1. Install the NDI 6 Runtime ([step 2 above](#2-install-the-ndi-6-runtime-only-for-ndi)) and start OBS.
2. In OBS, add a source: **"NTJ Camera (NDI®)"**.
3. Pick the camera in the list **"Camera"**. The names look like `COMPUTER (Camera name)`. If it is missing, press **"Refresh list"** and wait a few seconds: new cameras appear by themselves for about 30 seconds. You can also type the name. The NDI output of this same OBS is left out of the list.
4. Read the text under the settings. It should say something like "Receiving 1920x1080 at 30.0 fps (UYVY)". It is written again a few seconds after you picked a camera in the list, and when you press "Refresh list"; it does not follow every other change. Then close the window with OK and look at the picture.

The camera's sound comes with the picture. You control it in OBS's audio mixer (volume, mute).

You do not need this source for a phone. "Bildfunk Phone" uses it by itself when the phone sends NDI.

### Send OBS over NDI

1. Install the NDI 6 Runtime and start OBS.
2. Open Tools, **"NTJ NDI output"**.
3. Tick **"Send OBS's picture and sound over NDI"**.
4. Other PCs now see `COMPUTER (OBS)`, where `COMPUTER` is the name of this PC.
5. Tick **"Start sending when OBS starts"** if you want it on every time. Without this tick, the output is off again after a restart of OBS.
6. Close the window with OK.

To check it, use another PC with the free NDI Tools (<https://ndi.video/>): open "Studio Monitor" and choose `COMPUTER (OBS)`. Or add an "NTJ Camera (NDI®)" source in OBS on a second PC. Both PCs must be on the same network. [Let OBS use the network](#4-let-obs-use-the-network) on both.

The receivers get OBS's program picture, the same that the stream and the recording get, and OBS's main sound mix. While nobody watches, nothing is sent and OBS is not slowed down.

### Send the program by WHIP

For a program on another PC (a presentation program, a media server) that takes a picture by WHIP. OBS can do this by itself only in place of the stream. This sends next to it: OBS goes on streaming and recording as before.

1. In the receiving program, switch its WHIP input on. Copy its address (for example `http://192.168.1.20:8080/whip/main`) and its token.
2. In OBS, open Tools, **"Send program by WHIP"**.
3. Paste the **Server address** and the **Token**. Leave the bit rate at 10 Mbps and the encoder at "On the graphics card".
4. Tick **"Send OBS's picture by WHIP"**.
5. Read the line at the top. After a moment it says something like "Sending 1080p30, 10 Mbps, encoder NVENC. No pictures lost on this PC."
6. Tick **"Start sending when OBS starts"** if you want it on every time, and close the window with OK.

Only the picture is sent. Take the sound from the mixing desk or another way.

If you also stream, start the stream first and then this, at least the first time: then you see that the graphics card has room for both. See [Known limits](#known-limits).

### Show the words of a song over a camera

For a program on another PC that sends a picture with transparency in the form of [docs/network-picture.md](docs/network-picture.md). The form is open: any program may send it.

1. In the sending program, switch this output on and copy its address, for example `ws://192.168.1.20:8088/...`. Copy all of it: the long part at the end is the key.
2. In OBS, add a source: **"NTJ Network Picture (transparent)"**, above the camera in the list of sources.
3. Paste the address in **"Address"**.
4. Read the text below it. After a moment it says "Receiving 1920x1080", and what changes. Then close the window with OK.

The source gets the size of the picture that is sent. If that is not the size of your canvas, right-click the source, Transform, "Fit to screen". No chroma key and no filter is needed.

When the sender clears its words, they are gone in OBS too. When nothing at all comes for 3 seconds (the cable is out, the other PC is off), the source becomes transparent, and it comes back by itself. So old words cannot stay over your cameras.

### Move from DistroAV

1. Install the NDI 6 Runtime if the PC does not have it.
2. Close OBS and remove DistroAV. **Do not use both plugins.**
3. [Install this plugin](#3-install-the-plugin).
4. Open OBS. Your old "NDI Source" cameras show again by themselves. The plugin finds each camera by the name saved in the scene. In OBS the type of these sources is now called "NDI® Source (taken over by NTJ Camera)". It is only for old scenes. For a new camera, add an "NTJ Camera (NDI®)".
5. Look at every camera once: picture and sound. If one is not there, open its properties, press "Refresh list" and choose it again.
6. If you sent OBS over NDI before, set it up again: Tools, "NTJ NDI output". Type the name you used in DistroAV (for example `OBS PGM`), press "Use this name", tick "Send OBS's picture and sound over NDI" and "Start sending when OBS starts". Receivers that looked for `COMPUTER (OBS PGM)` find it again by that name.

What is kept: the camera, and "sound off" for a camera whose sound was switched off. A hidden camera keeps its connection ready (see "Keep ready while hidden" below).

What does not come over:

- DistroAV's NDI output setting (see step 6) and its other own settings.
- DistroAV's filters. A scene with such a filter shows no error, but the filter does nothing.
- The preview output, the output of a single source or scene, and output groups. This plugin does not have them.

Going back is possible: if you remove this plugin, the scenes keep the settings, so DistroAV finds its sources again.

If DistroAV is installed as well, this plugin leaves the old "NDI Source" type to DistroAV, and the source "NTJ Camera (NDI®)" still works on its own. Two NDI outputs with the same name cannot both send, so only one plugin may send as `OBS`.

## All settings

### Source "Bildfunk Phone"

| Setting | Default | What it does and when to change it |
|---|---|---|
| Phone | Type the address by hand | The phone to show, from the list of phones on this network. Two phones with the same name differ by the address behind it. The list renews itself for about a minute after the window was opened or "Search again" was pressed, but not after you have started to type an address. "(not found now)" behind the chosen phone means that it does not answer and is not in the network now; the choice stays. |
| Search again | button | Looks for phones again, and shows those that came while you typed an address. |
| Phone address (port 8080) | empty | Only there with "Type the address by hand". The address that the app shows at the top left. An IP address or a name, with `:port` if the port is not 8080. A name is turned into an IPv4 address. An IPv6 address must be in square brackets. The hint on this field says where the app shows the address. |
| SRT port on this PC (for SRT only) | 9999 | The port where this PC waits for SRT. WebRTC and NDI do not use it. The plugin tells it to the phone. Change it if another program uses 9999, or when a second phone also sends SRT: every source needs its own port. Then allow the new port in the firewall as well (UDP). |
| (status line) | | What happens now, with the name of the phone in front and the [codec](#the-codec-h265-or-h264) behind it. It is read when the window opens, and again when the codec changes. Every change of this text is also written to OBS's log. |
| Refresh status | button | Reads the status line again. |
| Name this source after the phone | button | Gives the source in OBS the name of the phone. |

The protocol, picture size, frame rate, microphone and SRT delay are set on the phone, not in OBS.

### Source "NTJ Camera (NDI®)"

| Setting | Default | What it does and when to change it |
|---|---|---|
| Camera | empty | The camera to show. Pick it from the list or type its name. |
| Refresh list | button | Looks for cameras again and reads the status text again. |
| Keep ready while hidden (...) | on | Keeps the camera connected and decoded while it is not shown, so a cut to it has a picture at once. This costs network and processor for every camera. **Untick it on a slow PC or with many cameras.** An unticked camera disconnects about 10 seconds after it was last shown and needs a moment to connect again. |
| Play the sound of this camera | on | Untick it when you do not want this camera's sound, for example because the sound comes from the mixing desk. |
| Picture format | Automatic | How the picture is handed to OBS. Automatic takes "UYVY (fast)" with a graphics card and "BGRX (for OBS without a graphics card)" when OBS draws in software. Leave it. |
| Colour | Automatic | Automatic is BT.709 at every size, as NDI's own library does it. Choose BT.601 or BT.2020 by hand only when the colours of a camera are wrong and you know that it uses that one. |
| Smooth instead of lowest delay (...) | off | Smoother motion, but more delay. The sound can then come before the picture (48 to 108 ms measured with the real NDI library). **Leave it off when lip sync matters.** |
| Sound gain | 0 dB | From -30 to +30 dB, in steps of 0.5. For a camera that is much too quiet or too loud. |
| Ask for hardware decoding | off | Asks NDI to decode on the graphics chip. It was not tested with a graphics card. Leave it off unless you want to try it before a show. |

### Window "NTJ NDI output" (Tools menu)

| Setting | Default | What it does and when to change it |
|---|---|---|
| Send OBS's picture and sound over NDI | off | Turns the output on or off at once. It is always off after a start of OBS, unless the next box is ticked. |
| Start sending when OBS starts | off | Turn it on for a PC that must always send. |
| NDI name | `OBS` | What receivers see, after the name of the PC: `COMPUTER (OBS)`. Change it when two programs on this PC send, or when a receiver looks for another name. At most 40 characters. The characters `/ \ : * ? " < > \| ( )` are taken out. |
| Use this name | button | Applies a new name. Closing the window with OK does it too. Cancel puts all the old settings back. Receivers lose the picture for a moment, so do not do it during a show. |
| Pictures per second | 30 (recommended) | 60 gives smoother motion and costs more network and processor. The plugin sends every picture of OBS or, for example, every second one. So it never sends more pictures than OBS makes, and an OBS that is not set to 30 or 60 can give another number: at 50, the choice 30 sends 25. |
| Picture size | Full size, as in OBS | "1280x720 (less network, not less processor)" makes the picture 720 lines high and keeps its shape. Use it when the network is too slow. A picture that is already 720 lines or less is not changed. |
| Sound level | As in OBS | "+20 dB (NDI's recommendation)" makes the sound ten times stronger. Try it, before the show, when a receiver plays the sound far too quietly. |

Also:

- **Hotkey**: OBS Settings, Hotkeys, "NTJ NDI output on/off". No key is set at first.
- The settings are kept per PC in OBS's configuration folder for this plugin. A portable OBS uses its own folder. The hotkey is kept in the scene collection.
- While somebody receives the output, OBS locks its video settings (size, frame rate, colour format). They unlock about 10 seconds after the last receiver has gone.

### Window "Send program by WHIP" (Tools menu)

| Setting | Default | What it does and when to change it |
|---|---|---|
| (first line) | | What happens now, see [the messages](#send-program-by-whip). |
| Send OBS's picture by WHIP | off | Turns it on or off at once, with the address and the other settings as they stand in the window. It is always off after a start of OBS, unless the next box is ticked. |
| Start sending when OBS starts | off | For a PC that must always send. |
| Server address | empty | The address that the server shows, with `http://` or `https://`. Without either, `http://` is taken. |
| Token | empty | The token that the server shows. "Bearer " in front of it is taken off. Leave it empty when the server wants none. |
| Bit rate | 10 Mbps | From 1 to 50 Mbps, constant. 10 is good for 1080p at 30 to 60 pictures per second. Take less for Wi-Fi, more for a very lively picture. |
| Encoder | On the graphics card (recommended) | It takes the first that works: NVENC, AMD or Quick Sync, on a Mac Apple's VideoToolbox, on Linux also VAAPI. "x264, on the processor" is only taken when you choose it here. It costs a lot of processor time, so look at the NTJ Doctor first. |
| Use these settings | button | Uses address, token, bit rate and encoder now. Switching sending on, or closing the window with OK, does it too. While it is sending, the picture stops for a moment. Cancel drops only what is not used yet: it does not take back a switch or settings that are in use. |

Also:

- **Hotkey**: OBS Settings, Hotkeys, "Send program by WHIP on/off". No key is set at first.
- The size and the number of pictures per second are those of OBS's output (Settings, Video).
- The settings are kept per PC in OBS's configuration folder for this plugin (`whip_output.json`). **The token is in that file as plain text**, as OBS does it with a stream key. On Linux and macOS only your own user can read the file, and no copy with an older token is kept. The token is not written to OBS's log and not to the doctor's report.
- While it sends, OBS locks its video settings, as during a stream. When you change, make, copy or rename a profile, it stops for a moment and goes on with the video settings of the profile.

### Source "NTJ Network Picture (transparent)"

| Setting | Default | What it does and when to change it |
|---|---|---|
| Address | empty | The address that the sending program shows. It starts with `ws://`. A new address is used a moment after the last letter. |
| (status line) | | What happens now, see [the messages](#network-picture). While the window is new it follows by itself, for a minute. Every state that lasts is also written to OBS's log. |
| Refresh status | button | Reads the status line again. |

Also:

- The size follows the sender. The last size is kept with the scene, so the source has its place before the sender is there.
- **The address is in the scene collection as plain text**, as OBS does it with all settings of a source. Whoever has the file and is in your network can see the picture. The key in it is not written to OBS's log, to the status line or to the doctor's report.
- One source for each picture is enough. To use it in several scenes, add the existing source again: OBS receives it once.

## Example setups

### One phone as an extra camera

- Phone: SRT or WebRTC, 1280x720 at 30 pictures per second.
- OBS: one "Bildfunk Phone", SRT port 9999.
- No NDI 6 Runtime is needed.

### Three phones over SRT

| Source in OBS | SRT port |
|---|---|
| Cam 1 | 9999 |
| Cam 2 | 10000 |
| Cam 3 | 10001 |

- Allow all three ports in the firewall of the PC (UDP, incoming, private network).
- Count about 6 Mbps for each phone at 720p and 10 Mbps at 1080p (rough figures, not measured). The NTJ Doctor warns above 25 Mbps for all SRT and WebRTC phones together, because Wi-Fi at home may not carry that.

### The presentation PC shows OBS's program

- Both PCs on the same switch, with cables. No NDI 6 Runtime is needed.
- Presentation PC: WHIP input on.
- OBS PC: Tools, "Send program by WHIP", address and token of the presentation PC, 10 Mbps, encoder on the graphics card, both boxes ticked.

### NDI cameras on a slow PC

- One "NTJ Camera (NDI®)" for each camera.
- Untick "Keep ready while hidden" for every camera that you do not cut to quickly.
- Untick "Play the sound of this camera" for all of them when the sound comes from the mixing desk.

### A second PC gets the program

For example a PC for a screen in another room, or a second OBS that streams.

- First PC: Tools, "NTJ NDI output", tick the first two boxes, 30 pictures per second, full size.
- Second PC: "Studio Monitor" from NDI Tools, or OBS with an "NTJ Camera (NDI®)" source and the camera `COMPUTER (OBS)`.
- Both PCs on a gigabit switch, with cables.

## Together with the other NTJ plugins

Each plugin works alone. Install only what you need.

| Plugin | What it is for |
|---|---|
| **ntj-obs-mcam** (this one) | Phones and NDI cameras into OBS, OBS out over NDI or WHIP |
| [ntj-obs-vertical](https://github.com/ntjapps/ntj-obs-vertical) | A vertical picture from the program, streamed to YouTube, Instagram and others |
| [ntj-obs-capture](https://github.com/ntjapps/ntj-obs-capture) | Records chosen cameras, sources and scenes each to a file of its own, for editing later (ISO recorder) |

- **With ntj-obs-vertical:** put the cameras in your normal scenes. The vertical picture is made from OBS's program, so they are in it. The NDI output sends the normal (horizontal) program, not the vertical picture.
- **With ntj-obs-capture:** you can record a phone or an NDI camera to its own file. Phones that send **SRT or NDI** are recorded the cheap way, straight from memory. A phone on **WebRTC** is a web page for OBS. OBS then has to draw it once more for the file, which costs much more on a PC without a graphics card. So use SRT or NDI on phones that you want to record.
- **All together** the load adds up: every camera is decoded, the stream is encoded, and every recorded camera is encoded again. Look at the NTJ Doctor before the show. It counts all three plugins and OBS's own stream together.

## NTJ Doctor

Tools, **"NTJ Doctor"** opens a window that says in plain English what this PC and this OBS can do, and what the settings of the NTJ plugins cost. There is one entry in the menu, also when several NTJ plugins are installed. While the window is closed, the doctor runs nothing.

It starts with a verdict and one piece of advice:

| Verdict | Meaning |
|---|---|
| Fine | It fits. |
| Fine as far as it is known | It seems to fit, but something could not be counted. The window says what. |
| Tight | It may just fit (for example the processor would be 70% busy or more, or the disk would be full in under 2 hours). A warning of a plugin gives this verdict too. Follow the advice. |
| Too much for this PC | It does not fit (for example the processor at 90% or more, or the disk full in under 30 minutes), or the stream would not start. Make something smaller before the show. |

Below that it shows:

- **The PC**: processor, memory, graphics adapter (and whether OBS draws in software) and free disk space.
- **OBS**: canvas, frame rate, encoder, and its lagged, skipped and dropped frames.
- **What is available**: the encoders (Quick Sync, NVENC, AMF, x264), NDI, SRT and the Browser Source.
- **For each NTJ plugin**: share of the processor, upload, download, disk use per hour and how long the free space lasts, with cheaper choices and what they save.

For this plugin it shows each phone, the connected NDI cameras, the NDI output and the encoder of Send program by WHIP (NVENC, AMD, Quick Sync or x264; for another one, such as Apple's VideoToolbox or VAAPI on Linux, it says only that it is running) with their share of the processor, and the download of all phones together. Network pictures are counted only when they can load the PC or the network: with what they took while they moved without a pause for about 15 seconds, and only when that was more than about 5 Mbps or a twentieth of the picture data of a 1080p30 camera. Words that change now and then, also with a fade, are not counted. A phone that is off now is counted with its last known picture, or with 1280x720 at 30 when nothing is known. After you type another address, the figures of the old phone are not used any more: until the new phone answers, it counts as 1280x720 at 30. The doctor also warns when NDI is used and the NDI 6 Runtime is missing, too old or does not run. A phone on NDI that names its [codec](#the-codec-h265-or-h264) is counted as compressed NDI, about 10 Mbps for 1080p at 30 pictures per second. A phone on NDI that names none is counted as full NDI, because that is what the app sends unless you turn "Full NDI" off in it. Only an older version of the app names no codec with "Full NDI" off: that phone needs about a tenth of the network that the doctor shows. The doctor notes that full NDI needs a gigabit cable and is too much for most Wi-Fi. It warns when all phones together send more than about 700 Mbps, the most to plan with on a gigabit port.

The buttons:

- **"Check again"** reads everything again. Press it once more after about 10 seconds: late frames can only be judged after some time.
- **"Measure this PC"** tries the real video encoders with moving test pictures, for at most about 20 seconds. After that, rough estimates for encoders are replaced with measured numbers. It runs at low priority, and you can cancel it. It does not start while OBS streams or records or while an NTJ plugin is working, and it stops when one of them starts. Receiving cameras does not count as working (for this plugin, a live phone or a connected NDI camera), so you can measure while cameras are kept ready. The doctor then says that the figures are less sure, and stops if a camera comes or goes during the measurement. (A change in the last few seconds is not noticed.) Such a run replaces earlier figures for the same settings, so for the best figures measure once without cameras. An NDI output with a receiver does count. Results are kept for each processor and OBS version. **Do not press it during a show.**
- **"Save report"** writes a text file. Choose its place in "Report file". When that is empty, the file is `ntj-doctor-report.txt` in `%APPDATA%\obs-studio\plugin_config\ntj-doctor` (a portable OBS: in `config\obs-studio\plugin_config\ntj-doctor` in its own folder). On Linux and macOS it is the same folder below `~/.config/obs-studio` or `~/Library/Application Support/obs-studio`. It has no keys, addresses or user names in it, and it shows a disk only as a drive letter, or as `/`. It does show the names that you gave to cameras, phones and stream destinations, so look through it before you send it.

Figures without a measurement are marked "a rough estimate". For developers: how it works, and how a plugin adds its section, is in [docs/doctor.md](docs/doctor.md).

## Resource use and delay

<!-- MEASURED -->

The figures below come from tests during development. They are a guide, not a promise for your PC.

### Processor

| What | Cost | Measured on |
|---|---|---|
| Sending full NDI, 1080p at 30 | 0.29 of one processor thread | Intel Core i3-6100T (2 cores, 4 threads) |
| Sending full NDI, 1080p at 60 | 0.53 of one processor thread | the same PC |
| NDI output on, nobody watching | OBS makes no pictures for it | by design |
| NTJ Doctor, window closed | nothing runs | by design |
| Send program by WHIP, on the graphics card | one more encoder on the card, little processor time | not measured |
| Send program by WHIP, x264 | about as much as an x264 stream of the same size with the preset veryfast | not measured; the doctor gives an estimate |
| Send program by WHIP, off | nothing runs | by design |
| Network picture, nothing changes | next to nothing: a few small messages a second | under 1% of one processor thread, together with the test's sender, on a server PC |
| Network picture, a new whole picture of 1920x1080 | 15 ms of one processor thread for words, 50 ms for a photo | the same server PC. It is not done on OBS's own threads. |

There is no measured figure for receiving a camera yet. The doctor uses a rough estimate for it.

### Network

Sending full NDI, for **each** receiver (measured with one receiver; other sizes in proportion):

| Picture | At 30 per second | At 60 per second |
|---|---|---|
| 1280x720 | 75 Mbps | 103 Mbps |
| 1920x1080 | 113 Mbps | 137 Mbps |

This stays in your local network and does not use your internet upload.

Send program by WHIP takes the bit rate that you set, 10 Mbps unless you change it, and a little more for packing. When the server is in the same network, this does not use your internet upload either.

Receiving a phone over NDI: the app sends full NDI. The doctor counts an NDI phone that names no codec with the figures of the table above (measured when sending from OBS, not with a phone), for example 113 Mbps at 1080p and 30 pictures per second. Versions of the app before 0.1.5 could also send compressed NDI ("Full NDI" off). A phone that names its codec does that and is counted like WebRTC and SRT below: about 10 Mbps at 1080p and 30 pictures per second. The oldest versions do not name their codec, so with "Full NDI" off they need only about a tenth of what the doctor shows. Full NDI needs a gigabit cable and is too much for most Wi-Fi. Plan with at most about 700 Mbps on a gigabit port for all phones together.

Receiving a phone over WebRTC or SRT, as rough figures that the doctor uses (not measured): about 3 Mbps below 720p, 6 Mbps at 720p and 10 Mbps at 1080p, 1.5 times that above 35 pictures per second, and at most 20 Mbps.

Network picture: nothing while nothing changes, about 0.3 MB for a new full HD page of words, and much less for a changed line (made-up words, measured once). Moving pictures can take 40 Mbps and more.

Receiving other NDI cameras: about 10 Mbps each with NDI HX, 100 Mbps and more with full NDI (rough figures).

### Delay

| What | Time | Where it comes from |
|---|---|---|
| SRT, from the start to the first picture | about 2 s in OBS (1 s in FFmpeg) | tried on one PC, no phone, no Wi-Fi. The delay did not grow in 12 s. |
| SRT, while it runs | at least the delay that is set on the phone, shown in the status line, for example "120 ms" | set in the app |
| Network picture | the picture is there with the next picture of OBS after it arrived and was unpacked | by design, not measured from screen to screen |
| NDI camera, first connection after OBS starts | under 100 ms when the camera is already in the list, about 4 s by name alone | measured with the real NDI library |
| Cut to a hidden NDI camera | at once with "Keep ready while hidden" | by design |
| "Smooth instead of lowest delay" | the sound comes 48 to 108 ms before the picture | measured with the real NDI library |
| WebRTC, switch-over | at least 1.5 s until the new picture is shown | OBS gives no sign that a web page plays, so the plugin waits |
| Send program by WHIP | not measured | the encoder is set to its low-delay mode; the network and the receiver add their part |
| Send program by WHIP, after a loss in the network | up to 1 s until the picture is whole again | OBS does not make a key frame when the receiver asks for one, so one is sent every second |

The full delay from the lens to the OBS picture has not been measured with a real phone or camera.

## Problems and solutions

First look at the text in the source's properties (press "Refresh status" for a phone, "Refresh list" for an NDI camera). For more, open OBS's log: Help, Log Files. The lines of this plugin start with `[ntj-obs-mcam]`, those of the NDI output with `[ntj-ndi-output]`, those of Send program by WHIP with `[ntj-whip]`, those of the network picture with `[ntj-net-picture]` and those of the doctor with `[ntj-doctor]`.

### The phone source

| Message | What to do |
|---|---|
| "Choose the phone in the list, or type its address (the Bildfunk app shows it at the top left)" | No phone is chosen and no address is typed yet. The same text is in OBS's log, with the name of the source. |
| "Phone address is not valid" | Type only the address, for example `192.168.1.24` or `192.168.1.24:8080`: no `http://`, no spaces inside, no phone name. |
| "SRT port is not valid" | Use a number from 1 to 65535. |
| "Cannot find the phone address" | You typed a name and the network does not know it. Type the IP address. |
| "Phone not reachable" | Open the app on the phone. Check that both are on the same network and that the address is still the same. A guest Wi-Fi often keeps devices apart. |
| "Phone not reachable (allow OBS in System Settings, Privacy & Security, Local Network)" | Only on macOS. There is no way to the phone. Check the permission [as described above](#4-let-obs-use-the-network). If it is on, do the same as for "Phone not reachable": macOS gives the same error for both. |
| "Looking for Cam 1" or "..., looking for Cam 1" | The chosen phone is not at its last address. The plugin goes on by itself once it has found it. Open the app on the phone and check that both are on the same network. If the network blocks the search, [type the address](#type-the-address-by-hand). |
| "... Allow OBS in System Settings under Privacy & Security, Local Network." | Only on macOS. macOS lets no search for phones out of OBS. Give the permission [as described above](#4-let-obs-use-the-network). |
| "Another phone has this address now, looking for Cam 1" | The router gave the address to another phone. Its picture is not shown. If your phone is not found, open its app. After the app was removed and installed again it counts as a new phone: choose it again in the list. |
| "Phone refused the request" | The phone answered with an error; the log shows its number. Check the address and the port, then restart the app. |
| "Not a Bildfunk phone" | Something else answers at this address. Check the address and the port. |
| "Phone uses another API version" | The app and the plugin do not fit together. Update both. |
| "Phone sent invalid data" | Something else may answer at this address, so check the address and the port first. If they are right, update the app and the plugin. |
| "Phone is not live" | Press "Go live" on the phone. |
| "SRT is sent to another PC" | The phone sends SRT to one receiver only. Remove the source on the other PC, or close OBS there. The phone lets go after 5 seconds. If an address is typed in the app under "Address of the PC (optional)", the phone sends to that PC only: clear it, or type the address of this PC. |
| "Browser Source is not available" | This OBS has no Browser Source, for example the OBS from Ubuntu's own packages. Choose SRT or NDI on the phone, or install the OBS of the OBS project. |
| "Media Source is not available" | This OBS has no Media Source. Choose WebRTC or NDI on the phone. |
| "NDI is not available" or "NDI needs the free NDI 6 Runtime. ..." | Install the [NDI 6 Runtime](#2-install-the-ndi-6-runtime-only-for-ndi) and restart OBS, or choose WebRTC or SRT on the phone. |
| "... No picture comes. Allow OBS in ... and use the same network for the phone and this computer, or choose WebRTC or SRT on the phone." | Do what it says; the text names the place for your system. The phone answers, but its NDI picture is blocked. |
| "... The picture has stopped: ... Look at the phone and its network cable. ..." | Check that the app is open on the screen, and that the cable, switch and ports are gigabit all the way; then press "Stop" and "Go live". In versions of the app before 0.1.5 compressed NDI stops after 5 minutes, and "Go live" does not help: update the app, or close it completely and open it again. SRT and WebRTC have no such limit. |
| "OBS already has something called ... Give the phone another name in the Bildfunk app." | Two things in OBS cannot have the same name. Rename one of them. |

| What you see | What to do |
|---|---|
| The phone is not in the list | Is the app open and on the screen? Same network, no guest Wi-Fi? Press "Search again". [Let OBS use the network](#4-let-obs-use-the-network), and on Windows set this network to "Private". Turn off a VPN. An older app cannot be found. Otherwise [type the address](#type-the-address-by-hand). |
| The status says "SRT, ..." but there is no picture | Allow incoming UDP on the SRT port in the firewall, on Windows for private networks. Check that no other source or program uses the same port. |
| The SRT picture breaks up | Raise the SRT latency on the phone. |
| No sound from the phone | Turn on the microphone in the app. It is off at first. |
| The phone source is missing in the audio mixer | This is normal. See [Known limits](#known-limits). |

### NDI cameras

| Message | What to do |
|---|---|
| "Looking for the NDI Runtime..." or "Starting..." | Wait a moment. |
| "NDI needs the free NDI 6 Runtime. ... Download: ..., then restart OBS." | [Install the runtime](#2-install-the-ndi-6-runtime-only-for-ndi) and restart OBS. |
| "The NDI Runtime on this computer is too old. ..." | Install the NDI 6 Runtime and restart OBS. |
| "The NDI Runtime is installed but OBS could not start it. ..." | Install it again and restart OBS. On Linux install the packages `libavahi-client3` and `avahi-daemon` first. |
| "NDI cannot run on this computer: the NDI Runtime does not support its processor." | This PC cannot use NDI. Use WebRTC or SRT for phones. |
| "Choose a camera." | Open the source's properties and pick a camera under "Camera". OBS's log names each source without a camera: `NDI camera #1 ('name of the source'): no NDI sender is chosen. Choose one in the source's properties, under "Camera"`. It says so once, not at every change of another setting. |
| "Connecting to the camera..." | Wait a few seconds. |
| "The camera is not there. Waiting for it to come back." | Check the camera, its power and its cable. PC and camera must be on the same network. The source connects again by itself. |
| "Connected, but the camera sends no pictures." | Look at the camera or the program that sends. |
| "Not shown: disconnected to save work. It connects at once when shown." | This is normal when "Keep ready while hidden" is off. |
| "The camera sends a picture format that cannot be shown (...)." or "The camera sends single fields; they are not shown." | Choose another video format on the camera. |
| "Could not start receiving." | Restart OBS. If it stays, install the NDI 6 Runtime again. |

| What you see | What to do |
|---|---|
| The camera is not in the list | Press "Refresh list". [Let OBS use the network](#4-let-obs-use-the-network). Put camera and PC on the same network. NDI groups are not supported. |
| The picture freezes for up to 4 seconds and then disappears | The connection broke. The last picture stays for up to 4 seconds. Check the network. |
| Sound and picture do not match | Untick "Smooth instead of lowest delay". If the sender itself hands over the picture later than the sound, the difference stays (about 60 ms with a test sender). |
| The PC is too slow with many cameras | Untick "Keep ready while hidden" where you can, and look at the NTJ Doctor. |
| In the log: "another plugin provides 'ndi_source'; NTJ Camera leaves it alone" | DistroAV is still installed. Remove it if you want this plugin to take over the old sources. |

### The NDI output

| Message | What to do |
|---|---|
| "Off. Nothing is sent and OBS is not slowed down." | Tick "Send OBS's picture and sound over NDI". |
| "NDI needs the free NDI 6 Runtime. ..." or another text about the NDI Runtime | Do the same as for [NDI cameras](#ndi-cameras). The button "Download the NDI runtime" opens the download. |
| "Ready, nobody is watching" | All is well. Open `COMPUTER (name)` on the other PC. |
| "Sending 1080p30, about 113 Mbps for each receiver" | All is well. The number of receivers is not shown, because NDI counts a Windows receiver as two connections. |
| "Each receiver takes about 113 Mbps at 1080p30." | Only information: how much network a receiver will need. |
| "Starting, one moment" | Wait a few seconds. |
| "The NDI source could not be started. Trying again." | The plugin tries again every few seconds. Check that no other program on this PC sends under the same name, or use another name. |
| "Set Color Format to NV12 in OBS under Settings, Advanced. The current format (...) cannot be sent." | Do what it says. NV12, I420 and BGRA can be sent. |
| "OBS uses the full colour range, but NDI receivers expect the limited one, so colours may look off. ..." | Set Color Range to Limited in OBS, under Settings, Advanced. |
| "This PC was too busy for ... pictures. ..." | They are missing in the NDI picture only. The stream and the recording are not affected. Send 30 instead of 60, or close other programs. |
| "In the NDI picture the sound is about ... ms behind the picture, ... Restarting OBS clears it." | It appears from 60 ms. The stream and the recording are in step. Restart OBS when the show allows it. |
| "The NDI runtime is older than 6.4. Please update it: with older ones, closing a sender can hang." | Install the newest NDI 6 Runtime. |

| What you see | What to do |
|---|---|
| The other PC does not see `COMPUTER (OBS)` | Same network? OBS [allowed to use the network](#4-let-obs-use-the-network)? Output ticked? |
| The picture stutters on the other PC | Use a cable, not Wi-Fi. Then try "1280x720" to save network. |
| Moving pictures jerk a little at 30 pictures per second | Choose 60. See [Known limits](#known-limits). |
| The device wants NDI HX | It cannot show this output. The plugin sends full NDI only. |
| The video settings of OBS are grey | Somebody receives the NDI output. Turn the output off, or wait about 10 seconds after the last receiver has gone. |
| Changes in the window are gone | The window was closed with Cancel. Use OK. |

### Send program by WHIP

After a failure it tries again by itself, first after 2 seconds, then less and less often, at most every 30 seconds. The line says so. It stops until you change a setting, or turn it off and on, in three cases: the token is wrong, the server does not allow this PC, or with `https://` the server refused three times in a row and has not accepted these settings since you switched it on.

| Message | What to do |
|---|---|
| "Sending 1080p30, 10 Mbps, encoder NVENC. No pictures lost on this PC." | All is well. |
| "... pictures lost, because this PC could not encode fast enough." | The graphics card or the processor is too busy. OBS counts this for all its encoders together, so the stream and the recording may miss pictures too. Make something smaller. Losses in the network are not in this number: OBS does not know them. |
| "The server does not answer. ..." | Start the program on the other PC and switch its input on. Compare the address, with the number after the colon. Allow that program in the firewall of the other PC. |
| "The server cannot be reached. Allow OBS in System Settings ..." | Only on macOS. Check the permission [as described above](#4-let-obs-use-the-network). If it is on, do the same as for "The server does not answer": macOS gives the same error for both. |
| "Refused: the token is wrong. ..." | Copy the token again. Then press "Use these settings". |
| "Refused: the server does not allow this PC or this token. ..." | Allow this PC, or a token for sending, in the receiving program. Then turn it off and on. |
| "Refused: the server has no room for another sender now. ..." | Stop another sender, or wait: it tries again by itself. |
| "The server gave no usable answer. ..." | Something answers at this address, but too slowly or not as a WHIP server. Compare the address and the port, and look at the receiving program. |
| "Refused: somebody else is already sending to this address. ..." | Stop the other sender. This one then connects by itself. After a broken connection it can take the server some seconds to notice that your own old connection is gone. |
| "Refused: the server does not know this address. ..." | Copy the whole address again. |
| "Refused by the server. ..." | OBS's log has the number of the answer, in a line with "Connect failed". The server may not take H.264. With `https://` it can also be a wrong token: the plugin cannot ask for the reason there. So it stops after three refusals in a row, unless the server had accepted these settings before. |
| "The server accepted, but the pictures do not get through. ..." | The address answers, but the picture goes another way (UDP). Allow OBS and the receiving program in the firewalls of both PCs, for private networks. |
| "The connection was lost. ..." | Look at the cable and the other PC. |
| "No encoder: no H.264 encoder on the graphics card is free. ..." | Something else uses all places on the card, or OBS uses a 10-bit colour format (P010 or I010), which these encoders do not take for H.264 (take NV12 in OBS under Settings, Advanced). Close other programs that record or stream, or choose x264. |
| "This OBS cannot send by WHIP: its WHIP output is missing. ..." | Take OBS Studio from obsproject.com. The packages for Ubuntu do not have this part. |

| What you see | What to do |
|---|---|
| There is no sound at the receiver | This is normal, only the picture is sent. |
| The video settings of OBS are grey | It is sending. Turn it off to change them. |
| OBS takes some seconds to close | The server does not answer. OBS says goodbye to it and waits, normally 8 seconds at most, and up to 16 when the connection was lost just before. |

### Network picture

After every failure it tries again by itself, first after half a second, then less and less often, at most every 10 seconds.

| Message | What to do |
|---|---|
| "Receiving 1920x1080. Nothing changes now." or "..., 2.5 pictures a second, 800 kbit/s." | All is well. |
| "... Too slow: the pictures take long to arrive. ..." | Use a cable. Let less move in the sending program: no film behind the words. |
| "... Too slow: this PC takes long to unpack the pictures. ..." | Take a smaller picture in the sending program, or let less move. |
| "Connected to .... It has sent no picture yet." | Show something in the sending program. |
| "Paste the address ...", "This is not a complete address. ..." or "Addresses with wss:// or https:// are not supported. ..." | Copy the whole address again. |
| "The address is wrong, or it was withdrawn: ..." | Switch the output on in the sending program and copy its address again. Somebody may have made a new one. |
| "The other computer (...) does not answer. ..." | Switch it on, use the same network, and allow the sending program in its firewall for private networks. A guest Wi-Fi often keeps devices apart. |
| "The other computer (...) cannot be reached. Allow OBS in System Settings ..." | Only on macOS. Check the permission [as described above](#4-let-obs-use-the-network). If it is on, do the same as for "does not answer". |
| "The other computer is there, but nothing answers at ..." | Start the sending program and its output. Compare the number after the colon. |
| "The network does not know the name in the address. ..." | Type the numbers of the other PC in place of its name. |
| "The sending program has no room for another receiver. ..." | Remove the source, or close OBS, on a PC that does not need it. |
| "The sending program refused (answer ...). ..." | Copy the address again as it is shown. Some senders only take addresses with numbers, or only PCs in the same network. |
| "Something answers at ..., but it does not send pictures in the way this source reads. ..." | It is another program. Compare the address and the port. |
| "The sending program ended the connection. ...", "The connection to ... was lost. ..." or "Nothing has come from ... for 3 seconds, ..." | Look at the other PC, its output and the cable. |
| "The sending program sent something that cannot be read. ..." | If it stays, update both programs. |
| "The sending program is newer than this plugin. ..." | Update the plugin. |

| What you see | What to do |
|---|---|
| Shadows are lighter, or edges darker, than in the sending program | It happens when the source is cropped or has a filter, a scale filter, another blending mode or a show or hide transition, or when the whole scene is in another scene. Right-click the source (or that scene), "Blending Method", "SRGB Off". With a 10-bit or HDR canvas OBS cannot do it another way. |

### Installing (Windows)

| Message | What to do |
|---|---|
| "OBS Studio was not found on this PC. The plugin needs OBS Studio 33.0 or later. Install the plugin anyway?" | Install OBS first. For a portable OBS, press Cancel and use the zip. |
| "This PC has OBS Studio ... The plugin needs 33.0 or later. ..." | Update OBS, then run the installer again. |
| "OBS Studio is still using the plugin. Close OBS Studio, then press Retry." | Close OBS and press Retry. |
| "This PC does not have the free NDI 6 Runtime yet. ..." | Use the link on that page if you need NDI. |

### The doctor's messages

| Message | What to do |
|---|---|
| "Late frames are not checked yet. Press Check again in 10 seconds." | Do what it says. |
| "OBS is streaming. Stop the stream first.", "OBS is recording. Stop the recording first." or "... is working. Stop it first." | "Measure this PC" does not run next to them. Measure when nothing is live. For "NTJ MCam is working. Stop it first." untick the NDI output, or close what receives it, and turn "Send program by WHIP" off. |
| "Stopped because OBS started streaming or recording. Nothing was kept." or "Stopped because ... started working. Nothing was kept." | Measure again when nothing is live. |
| "Stopped because a camera started or stopped being received. Nothing was kept." | Measure again when the cameras stay as they are. |
| "... was receiving cameras meanwhile. ... less sure than with no camera running." | The figures can be used. For surer ones, switch the cameras off and measure again. |
| "... did not answer in a way the doctor understands, so its load is not counted. Update it to the newest version." | Install the newest version of that plugin. |
| "The report could not be saved. Choose another file." | Choose another folder in "Report file". |

## Known limits

**Phones**

- The connection to the phone is plain, without a password. Use it on a network that you trust.
- The phone sends SRT to one receiver only. Two sources with the same SRT port cannot both receive.
- The source keeps asking the phone also when it is not shown. For SRT this keeps your PC as the receiver. To free the place, remove the source or close OBS; the phone lets go after 5 seconds without a request.
- The phone allows 6 connections at once for each PC. Each source uses one for a moment every second, so keep the number of phone sources small.
- The phone source has no fader and no mute button of its own in the audio mixer, because OBS does not allow it for this kind of source. The phone's sound still reaches the mix. To silence it, turn off the microphone in the app or hide the source.
- The list finds phones in the same network only, over IPv4, and only with private addresses (such as 192.168.x.x or 10.x.x.x). It shows at most 64 phones; the phone that a source has chosen and looks for is found also beyond that.
- A phone that vanishes without a word leaves the list after about 35 seconds.
- Everybody on the network can announce a phone with any name. The plugin uses a phone only when it answers with the right id, but that is no password: use a network that you trust.
- A name typed as the address is turned into an IPv4 address only.
- One missed answer does not blank the picture. The phone counts as gone after 5 seconds without a good answer.
- **OBS can end with an error after a phone on SRT that was not sending.** On Linux, OBS itself breaks off at its very end when one of its Media Sources has waited for an SRT sender and got none. It happens without this plugin too (seen with OBS 32.1.0 and 33.0.3), and only after OBS has saved everything and written the last line of its log. In the same trial on Windows OBS ended well, and on macOS there was no crash report.
- In versions of the phone app before 0.1.5, compressed NDI stops 5 minutes after the app first sent NDI, until the app is closed completely and opened again. The phone still tells OBS that it is live, but the status line says that the picture has stopped.

**NDI cameras**

- NDI finds cameras only when PC and camera are on the same network. NDI groups are not supported.
- Cameras that connect in the first moments after OBS started wait together for their address for up to about 0.7 seconds. After that NDI looks for them itself. Later connections do not wait.
- A sender that hands over the picture later than the sound (for example a phone that encodes first) can be out of step by that difference, about 60 ms with a test sender. The plugin does not correct this: normally it plays picture and sound as they arrive, and with "Smooth instead of lowest delay" it follows the sender's own time stamps. It does not read time codes. Look at a phone's lip sync once before the show.

**NDI output**

- Full NDI only. Devices and programs that take only NDI HX cannot show it.
- Full NDI needs a cable and gigabit ports all the way. "1280x720" saves network, not processor.
- With OBS at 60 pictures per second, the output at 30 and a camera of 30, about 1 picture in 9 was a repeat in a test. The two rhythms can meet at an unlucky moment. Choose 60 for moving pictures.
- The sound follows OBS's own sound handling and is not held back to match the picture. A receiver that plays at once can hear it a little late. The window says so from 60 ms. The stream and the recording are not affected.
- In OBS's colour format BGRA, empty parts of the program show black at the receiver (transparency is ignored).

**Send program by WHIP**

- One server, one picture: OBS's program, without sound, as H.264, in the size of OBS's output.
- It needs an encoder of its own. A graphics card has only so many places for encoders, and the driver decides how many. When this has the last one, a stream or recording that you start afterwards on the card cannot start. So try the stream, the recording and this together before a service.
- The stream, the recording and this share the graphics card and the processor. It does not touch the others, but a PC that is too slow is too slow for all of them.
- On a Mac with an Intel processor OBS keeps the bit rate only on average, not constant.
- Losses in the network are mended by the next key frame, up to a second later. Use a cable.
- With `http://` the token goes over the network as plain text. Use it only in a network that you trust. The picture itself is encrypted, as always with WebRTC.
- Not every server follows WHIP in the same way. The server must take H.264 and answer within 8 seconds.

**Network picture**

- Only a picture, no sound. It is made for words and still pictures. Send films over NDI.
- The connection is not encrypted, and the address is the only key. Use it only in a network that you trust.
- IPv4 for names. An IPv6 address must be typed as numbers in square brackets, and the sender must allow it.
- When the sender disappears without a goodbye, the last words stay for up to 3 seconds. The same is so when somebody switches the output off without clearing the words first.
- While no scene shows it, the source stays connected and takes a place at the sender. To free it, remove the source or clear the address.
- With a 10-bit or HDR canvas, soft shadows look a little lighter than in the sending program.

**Systems**

- Nothing is signed with a certificate, so Windows and macOS warn about it.
- Ubuntu's own OBS has no Browser Source and no WHIP output, so it cannot show a phone on WebRTC, and Send program by WHIP does not work there.
- On Linux the sending thread of the NDI output runs at normal priority, on Windows and macOS below it: Linux does not let a normal program raise a thread again.
- Of other programs on the shared port 5353 (mDNS), such as macOS's own service or Avahi, the plugin takes nothing away. It asks for phones from a port of its own.

---

The rest of this page is for developers.

## How it works

- One thread per phone source sends `POST /api/receiver` to the phone once a second, with `{"srtPort": N, "tally": "off"}` (or `"preview"`, `"program"`), and at once when the tally changes. For a phone chosen in the list it also sends `"phone": "<id>"`; another phone that gets this only answers and does not count this PC as a receiver. It uses a small HTTP client on plain sockets (timeouts of 1 s, 3 s in total per request, answers of at most 64 KB). This HTTP interface belongs to the app and its description is not public.
- A new address or SRT port is asked at once, or as soon as a request that is still running has ended. What the old phone said is forgotten, for the picture and for the doctor.
- The answer is untrusted. The plugin checks `app`, `api` and every field it uses (protocol, sizes 1 to 7680, latency 0 to 10000, NDI name). `codec` is optional: `h265`, `h264`, `vp8`, `vp9` or `av1`; anything else counts as if it was not there. The typed address is checked too (letters, digits, dots and dashes, or an IPv6 address in brackets).
- **Finding phones.** The app announces itself with DNS-SD over mDNS as `_ntj-mcam._tcp`, with its port and, in the TXT record, `id` (32 lower-case hexadecimal digits, made at random at its first start) and `api=1`. One thread for all sources (`src/discovery.cpp`) asks for that on every adapter with an IPv4 address: at once, after 1 and 3 seconds, then every 10 seconds. It asks from a port of its own and wants the answer sent there, and also listens on the shared port 5353 where it can. On Linux and macOS that socket is bound to the address of the group (224.0.0.251), so it gets no answers that were meant for the system's own mDNS service (Avahi, mDNSResponder). It runs for 60 seconds after a settings window was opened, and as long as a chosen phone does not answer plus 15 seconds. Then it ends by itself: nothing is sent any more and no socket is open.
- What an announcement says is untrusted (`src/mdns.cpp`): a packet with anything wrong in it is dropped, only private, link-local and loopback addresses are used, and names are cleaned before they are shown. It only fills the list and gives an address to try.
- A source with a chosen phone keeps its id, last address and last name in the scene (`phone_id`, `phone_known_*`). An answer with another id, or with none, counts as "another phone": the picture goes at once and the phone is not told that it is on air. When the phone has not answered for 2.5 seconds, the source tries the addresses where the search has heard the id, and the one where it answered last, in turn and for 3 seconds each. Only an address where the phone has answered is saved. A typed address is in `host`, as before.
- The phone only accepts an IP address in the `Host` header. A typed name is turned into an IPv4 address, and that address is used everywhere, also in the Browser Source URL.
- Depending on the answer, the source holds one private child source:

| Phone sends | Child | Main settings |
|---|---|---|
| WebRTC | Browser Source | `http://<phone ip>:<port>/` (port 8080 by default), size of the video |
| SRT | Media Source (`ffmpeg_source`) | `srt://0.0.0.0:<SRT port>?mode=listener&latency=<ms * 1000>`, format `mpegts`, `fflags=nobuffer`, 0.5 s probing, 1 MB buffer, no restart on activate, reconnect after 1 s, stays open when hidden |
| NDI | This plugin's own source "NTJ Camera (NDI®)" (`ntj_ndi_source`) | The NDI name from the phone, lowest delay, BT.709, stays connected when hidden |

- The old child stays on screen until the new one has a picture, at most 5 seconds. Two SRT children never overlap (they would fight for the port), so for SRT the old one is closed first.
- On macOS OBS's browser must be started in OBS's main thread, and it starts in the thread that makes the first Browser Source. The plugin makes its children in the video thread, so it has OBS start the browser first.
- A Browser Source gives no sign that the video plays. WebRTC counts as having a picture 1.5 seconds after the child is created.
- When the phone says `live: false`, nothing is shown.
- The child is only made again when something it uses has changed: protocol, size (WebRTC), latency, SRT port, NDI name or phone address.
- libobs does not allow a composite source to have the audio flag. That is why the phone source has no fader. The audio of the child reaches the mix through `audio_render`.
- Name lookups cannot be interrupted. If one hangs, the polling thread is let go 2 seconds after the source is removed. It touches no OBS state.
- Decision logic (status in, clock in, child and status text out) is in `src/decision.cpp`. It has no libobs calls and is unit tested.
- macOS does not tell a program that it may not use the local network: it only gives the error "no route to host". The plugin turns that error into its own text.
- The NDI Runtime is loaded at run time from the user's installation, on Windows from the folder in `NDI_RUNTIME_DIR_V6` (environment, then registry). On Linux and macOS that variable comes first too; without it, Linux asks the system for `libndi.so.6` and then looks in `/usr/local/lib`, and macOS looks for `/usr/local/lib/libndi.dylib`, always by its full path. It is never linked and never shipped. While nobody watches the NDI output, its callbacks are not attached to OBS. A receiver that has gone is waited for 10 seconds before they are taken off.
- In OBS's colour format BGRA the NDI output sends BGRX.
- Send program by WHIP uses OBS's own parts: the service `whip_custom`, the output `whip_output_video` and an H.264 encoder of its own on OBS's main video. No encoder or service of the stream is shared. Checked in the source of OBS 33.0.3:
  - The service only asks for no B-frames and repeated headers, and only OBS's own window makes it do so. So the plugin sets everything: constant bit rate, a key frame every second, no B-frames, repeated headers, and the low-delay setting of each encoder.
  - The WHIP output waits for the server in start, stop and release, up to 8 seconds each, and cannot be interrupted. So all of these happen on the thread `ntj-whip`, never on OBS's user interface thread. It is not started before the server's port accepts a connection.
  - After any answer except 201 OBS stops for good and only its log has the number. The plugin then asks the server once more, with the token and without an offer, to learn 401, 403, 404, 409 or 503. (With `https://` it cannot.) It has its own pauses between the tries, and OBS's own reconnect is switched off.
  - After a lost connection the WHIP output says goodbye to the server twice when nobody answers, up to 16 seconds in all. The window says at once that the connection was lost; the next try comes after that.
  - With the colour formats I444 and RGB OBS's own window asks the stream's encoder for NV12, because an encoder would otherwise make H.264 4:4:4. The plugin does the same.
  - OBS sends no "profile changing" event when a profile is made, copied or renamed. The plugin then lets go of the video at "profile changed" and asks OBS to set its video again.
  - The encoder is made before the server is asked, and OBS would free the video under it when somebody changes the video settings in that moment. An empty raw video callback keeps OBS's video in place until the output runs.
  - OBS counts a connection as started when the server has said yes. The plugin says "Sending" only when bytes go out.

- The network picture speaks [its own small protocol](docs/network-picture.md), which also says how it is drawn and why. One thread for each source does the network and the unpacking; the graphics thread only looks whether a finished part is there, and copies it.

### Files

```
LICENSE              GPL version 2 (the plugin is GPL-2.0-or-later)
THIRD_PARTY_NOTICES.md
.github/workflows/release.yml  manual build of all files (see "Build on GitHub")
.circleci/config.yml           the second option: Windows, and the test on macOS
codemagic.yaml                 the second option: the macOS package
CMakeLists.txt
src/decision.*       decision logic, no libobs
src/http.*           HTTP client and response parser, no libobs
src/net.hpp          the socket calls that differ between Windows, Linux and macOS
src/platform/        threads and facts about the PC, where Windows, Linux and macOS differ
src/poller.*         the polling thread, no libobs
src/mdns.*           writes and reads the mDNS packets, no libobs and no sockets
src/discovery.*      the search for phones, no libobs
src/phone_client.*   the real request to the phone
src/status_json.cpp  JSON to checked status (libobs obs_data)
src/mcam-source.cpp  the OBS source for the phone
src/plugin-main.cpp  module entry
src/exports.def, src/version.hpp.in  exported functions (Windows) and the version from CMakeLists.txt
src/doctor_section.* the section of this plugin for the NTJ Doctor, no libobs
src/ndi/runtime.*    finds and loads the NDI Runtime at run time, no libobs
src/ndi/camera.*     the source "NTJ Camera (NDI®)" and the take-over of DistroAV's NDI source
src/ndi/output.*     the NDI output and its window in the Tools menu
src/ndi/output_logic.*, clock.*  decisions, texts and time handling of the above, no libobs
src/whip/output.*    "Send program by WHIP" and its window in the Tools menu
src/whip/logic.*     address, encoder settings, pauses and texts of the above, no libobs
src/netpicture/source.*  the source "NTJ Network Picture (transparent)"
src/netpicture/client.*, connection.*, protocol.*, png.*  its thread, socket, messages and picture reader, no libobs
third_party/ndi-headers/  NDI's own headers (MIT licence), nothing else of the NDI SDK
src/doctor/          the NTJ Doctor module, copied unchanged into every NTJ plugin (docs/doctor.md)
data/locale/en-US.ini
tests/unit_tests.cpp, tests/discovery_tests.cpp, tests/headless_test.cpp, tests/srt_test.cpp, tests/fake_phone.py
tests/doctor_unit_tests.cpp, tests/doctor_headless_test.cpp, tests/fake_frontend.cpp, tests/check.hpp
tests/ndi_*_test.cpp, tests/fake_ndi.*  tests of the NDI parts, on a stand-in for NDI's library
tests/whip_*_test.cpp, tests/fake_whip.py  tests of "Send program by WHIP", against a fake WHIP server
tests/net_picture_*_test.cpp, tests/fake_sender.hpp, tests/make_png_cases.py  tests of the network picture
docs/network-picture.md  the protocol of the network picture, for any program that wants to send one
docs/doctor.md       contract of the doctor sections
tests/platform_test.cpp  what each system does in its own way
tools/ntj_debug_mcp.py  read-only MCP server for debugging (developers; not in the packages)
tests/test_debug_mcp.py  its tests
.mcp.json            registers it for an MCP client
tests/obs-try/       plays the phones while the real OBS runs with the plugin
installer/windows.nsi  Windows installer (NSIS)
packaging/           packages for Linux and macOS, and the trial of all files in the real OBS
docker/              scripts that run inside the build containers
build.sh             tests and builds, in Docker
```

## Building and testing

Full builds for this project are made on GitHub, see [Build on GitHub](#build-on-github). The same script also works on your own PC.

The builds and tests run in Docker, and nothing is installed on the host. The script needs Linux with Docker and Python 3 (it packs the zip), network access and about 2.5 GB of free memory.

```
./build.sh            # Linux tests and packages, and the Windows build
./build.sh linux      # only the Linux part
./build.sh windows    # only the Windows DLL and installer
```

Every container is limited to 1500 MB of memory and 2 CPUs. `build.sh` refuses to start when less than 2.5 GB is free or when a `flutter-cli` container is running.

The version number is in `CMakeLists.txt` (`project(... VERSION ...)`). The installer gets its name and version from it.

### What `build.sh linux` does

In an Ubuntu 26.04 container (OBS 32.1.0 packages):

1. Builds with `-Wall -Wextra -Werror`.
2. Runs the unit tests (address checks, answer validation, decisions, switching, HTTP parser, HTTP client against a local test server, poller thread, mDNS packets including broken and random ones, the search for phones over the loopback) and the NDI unit tests (loading the runtime, also one that is too old, time handling, texts, network figures, name cleaning).
3. Runs `tests/ndi_camera_test.cpp` and `tests/ndi_output_test.cpp` in a real libobs, on a stand-in for NDI's library (`tests/fake_ndi.cpp`): receiving, picture and sound, losing and finding the camera, taking over DistroAV's source (also when DistroAV loads first), sending, receivers coming and going, the window. Then `tests/headless_test.cpp`: the built `.so` is loaded into a real libobs under Xvfb (video and audio threads running) and driven against `tests/fake_phone.py`, which plays three phones and answers mDNS questions. The environment variable `NTJ_MCAM_DISCOVERY=<IPv4>:<port>` makes the plugin ask that address over the loopback instead of the network; it is meant for this test only. Instead of the Browser, Media and NDI sources of OBS, the test registers stand-ins with the same ids. They record the settings they are created with and report a picture after a delay.
4. Runs `tests/srt_test.cpp`: the plugin with OBS's real Media Source and a real SRT stream from ffmpeg. The picture and the sound (a sine as AAC mono 48 kHz, checked in OBS's mix) must arrive, follow a new size, a switch to WebRTC and back, and come back after 3 seconds without the phone.
5. Runs `tests/doctor_unit_tests.cpp` (JSON and section checks, privacy, estimate, verdict, measuring plan) and `tests/doctor_headless_test.cpp`, twice (the menu owner is this plugin, or a newer copy of the doctor): real libobs and OBS's x264 encoder, a stand-in for the OBS user interface, two other plugins with good and broken sections, a real small measurement (with OBS's settings folder as in portable mode), cancelling, a measurement next to received cameras, a plugin that starts working or OBS that starts streaming during a measurement, closing the window or OBS during a measurement, and the stream settings of OBS's Advanced output (the preset and bitrate in `streamEncoder.json`).
6. After the NDI tests it runs `tests/whip_output_test.cpp`: Send program by WHIP in a real libobs with x264, against `tests/fake_whip.py`, which takes the picture, refuses it (401, 409, 422, 503), answers slowly or never. OBS records all the time, and afterwards every picture of the recording must be there. Ubuntu's OBS has no WHIP output, so a stand-in with the same behaviour takes its place. The test can also run with OBS's real one, see the top of the file. `tests/whip_logic_test.cpp` checks the address, the token, the encoder settings, the pauses and the texts.
7. Runs `tests/net_picture_test.cpp`: address, handshake, frames, messages, limits, texts, the picture reader (73 good pictures packed by zlib in every way it has, about 2,200 damaged ones) and the client against a sender in the test. Then `tests/net_picture_headless_test.cpp`: the built plugin in a real libobs against the same sender. It reads back what was drawn, on an ordinary, a 10-bit and an HDR canvas, and goes through parts, clearing, silence, broken connections, wrong addresses, damaged data, removal while connecting and closing OBS.
8. Makes the `.deb` and the `.tar.gz` (see [The packages for Linux and macOS](#the-packages-for-linux-and-macos)).

### What `build.sh windows` does

In a mingw-w64 container (the last step in a Wine container without network):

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
dist/ntj-obs-mcam-<version>-linux-x86_64.deb
dist/ntj-obs-mcam-<version>-linux-x86_64.tar.gz
dist/ntj-obs-mcam-<version>-windows-x64-installer.exe
dist/ntj-obs-mcam-windows-x64.zip
dist/windows/ntj-obs-mcam/ntj-obs-mcam.dll
dist/windows/ntj-obs-mcam/data/locale/en-US.ini
```

All packages also have `LICENSE` (in the `.deb` as `copyright`) and `THIRD_PARTY_NOTICES.md`.

### The packages for Linux and macOS

`packaging/` holds what makes and tries them. The scripts are the same in all NTJ plugins; `packaging/plugin.env` has the texts of this one.

- **Linux.** The last step of `./build.sh linux` makes the `.deb` and the `.tar.gz` (`packaging/linux/package.sh`). They are built on Ubuntu 26.04 with its OBS 32.1, so that they load in that OBS and in OBS 33. The `.deb` puts the files where Ubuntu's OBS looks, and links to them under `/usr/local`, where the OBS project's own `.deb` looks. `./packaging/linux/try-in-obs.sh` installs both packages in a container with each of the two OBS versions and starts OBS.
- **macOS.** `./packaging/macos/build.sh` needs a Mac with Xcode's command line tools, CMake and Ninja. It builds against the headers of the OBS 33.0.3 source release and the libraries of its two macOS apps, checked against pinned SHA-256 numbers, and runs the unit tests for both kinds of processor. The plugin is universal and signed ad hoc, which is a signature without a name. `./packaging/macos/try-in-obs.sh` installs the `.pkg` and starts OBS; it is for a machine that is thrown away, because it writes OBS settings.
- **The trial in the real OBS** is the same on all systems (`packaging/try_in_obs.py`, for Windows started by `packaging/windows/try-in-obs.ps1`). OBS starts twice, with a scene that has two phone sources, and `tests/obs-try/` plays the phones. Checked are: the plugin is loaded and says what this OBS has, the phone is asked and told ON AIR, a page with a WebRTC connection inside it runs in the Browser Source and decodes pictures, a second phone is found with mDNS on the real port 5353 (on macOS next to the system's own service, after "Allow" was chosen in the question about the local network), the source says that the NDI Runtime is missing, the Media Source waits on the SRT port and lets it go, and OBS ends by itself.

### Build on GitHub

Actions, "release", "Run workflow" (command line: `gh workflow run release.yml --ref <branch or tag>`). The workflow is manual only and has no automatic trigger. It runs the tests and builds the files for Windows, Linux and macOS. When all of them are built, it keeps them with the SHA-256 file as an artifact named `<plugin>-<version>-<commit>`. Then it starts the real OBS 33.0.3 with these files on Windows and on macOS (Apple Silicon and Intel); on Linux that is part of the build job. OBS's logs are in the artifacts `obs-proof-*`. GitHub deletes the artifacts after 1 day. This is the main run: the repository is public, and GitHub's own runners are free for it. CircleCI and Codemagic (below) are the second option.

Started on a tag `vX.Y.Z` that equals the version in `CMakeLists.txt`, it also creates a draft release with the same files. A draft stays invisible until a maintainer publishes it.

### CircleCI: Windows, and the test on macOS

`.circleci/config.yml` tests and builds for Windows and tests on macOS. It is manual only, because CircleCI minutes cost money: a push runs no job. To start it, open the project in the CircleCI web app, choose "Trigger Pipeline", pick the branch and set the parameter `target` to `windows`, `macos` or `all`. A tag `vX.Y.Z` that equals the version in `CMakeLists.txt` is started through the CircleCI API only.

- `windows`: the installer and zip on Linux (`./build.sh windows`, tried in Wine), then the zip in the real OBS on Windows (`packaging/windows/try-in-obs.ps1`).
- `macos`: a test only: `packaging/macos/build.sh` (build, unit tests, checks of the files), then the plugin in the real OBS on the same machine. The `.pkg` that this trial installs is not kept. Apple Silicon only: CircleCI has no Intel Mac, so there is no trial on one.

The Windows files with their SHA-256 file, and OBS's logs of both systems, are artifacts of the jobs; treat them and the job logs as public. No release is made and the Linux packages are not built there. Cost in credits, estimated and not measured: `windows` about 300, `macos` about 2,500, `all` both together. The Free plan has 30,000 credits a month.

### Codemagic: the macOS package

`codemagic.yaml` builds the macOS package: `packaging/macos/build.sh` (build, unit tests, checks of the files) on an Apple Silicon Mac with Xcode 27.2. It keeps the unsigned `.pkg` and its SHA-256 file as artifacts. To start it, open the project in the Codemagic web app, choose "Start new build", pick the branch or tag and the workflow "macOS package". It is manual only, because build minutes cost money. It publishes nothing and uses no secrets. This `.pkg` is not tried in the real OBS: the CircleCI `macos` target tries a separate build of the same commit. It has not been run yet.

### Debugging with an MCP client

`tools/ntj_debug_mcp.py` is a read-only MCP server for a developer who looks into a problem with an assistant. It is not part of any package, needs Python 3 and nothing else, opens no port, starts no program and writes no file. It reads OBS's logs, the report saved with **Tools, NTJ Doctor, Save report** and the names of crash files; it cannot run the Doctor or ask a running OBS.

| Tool | What it returns |
|---|---|
| `obs_list_files` | logs, saved reports or crash files (name, size, time), newest first, in pages |
| `obs_log_summary` | OBS version and PC, which NTJ plugins loaded, counts of suspicious lines and lost frames of one log |
| `obs_log_lines` | the lines of the NTJ plugins in one log, in pages; other lines only on request |
| `doctor_report` | the saved NTJ Doctor report and how old it is |

Registration: `.mcp.json` in this repository starts it for Claude Code on the PC that runs OBS. On Windows, where `python3` may not be Python, use `claude mcp add --scope local ntj-obs-debug -- py -3 -I -B <repository>\tools\ntj_debug_mcp.py`. It looks in OBS's usual configuration folder; `--obs-config <folder>` (or `NTJ_OBS_CONFIG`) names another one, for a portable OBS, and `--allow <folder>` adds a folder with logs or reports that somebody sent.

What is hidden: stream keys, tokens and server addresses that are in the settings files are replaced by their exact value, and addresses, e-mail addresses, paths and words that look like keys are removed as in a saved report. When a settings file cannot be read, every tool refuses, because it could not know what to hide. For a file under an `--allow` folder the settings files are also looked for in the folders above it. When none of them holds stream keys (a log that was sent alone), the sender's keys are not known and only the patterns hide them: the result says `secrets_known: false` and the other lines of the log are not given. **The names of sources, cameras, phones and destinations are kept**, and text from a log or a report is untrusted data. The server does not stop an assistant that has ordinary file tools from opening the settings files itself: deny it the files `ntj-vertical.json*`, `whip_output.json*` and `service.json*`.

Its tests: `python3 -I -B tests/test_debug_mcp.py` (invented keys only, no OBS and no container needed).

## What was tested

The machines of GitHub have no graphics card, no camera, no NDI and no phone. "Tried in OBS" is the trial described [above](#the-packages-for-linux-and-macos).

| System | Tested | Not tested |
|---|---|---|
| Windows | Tried in OBS: 33.0.3 with the zip as a portable OBS, on Windows Server 2022. The installer in Wine. | A real streaming PC, the installer on real Windows, the firewall |
| Ubuntu 26.04 | Unit tests and all tests in a real libobs 32.1. Tried in OBS: 33.0.3 (`.deb` of the OBS project) and 32.1.0 (Ubuntu; no WebRTC), each with the `.deb` and with the `.tar.gz`. | A desktop with Wayland or a graphics card, a firewall, Avahi next to the plugin, other distributions, other versions of Ubuntu, Flatpak |
| macOS | Unit tests for both kinds of processor (Intel in Rosetta). Tried in OBS: 33.0.3 with the `.pkg` on macOS 15, on Apple Silicon and on Intel. macOS asked for the local network there; before "Allow" the plugin found no phone and said why, after it the phone was found. | A Mac with a screen and a user: the steps in System Settings, the firewall of macOS, macOS 13, 14 and 26, the NDI Runtime for macOS, a real SRT stream |

And by part:

| Part | Tested | Not tested |
|---|---|---|
| Windows DLL | Compiled and checked. The plugin was tried in the real `obs.dll` in Wine: camera to OBS to NDI output to receiver, with the OpenGL renderer. | NDI in OBS on real Windows, NDI HX on Windows, the D3D11 renderer, a graphics card |
| Installer | In Wine only | Real Windows |
| Phone source | On Linux with a stand-in for the phone, and with OBS's real Media Source (OBS 32.1.0) and a real SRT stream. The real Browser Source with a WebRTC connection inside the page. The label of the codec in the properties window of OBS 32.1.0 on Linux, in the dark and the light theme. | A real phone, WebRTC from another device, Wi-Fi |
| Finding phones | On Linux over the loopback, with a stand-in for the phone: the list, two phones with one name, a phone that moves, another phone at the old address, wrong addresses announced for a phone, a phone that vanishes. In the real OBS, on the real port 5353, with a phone announced by the same computer. | A real phone, real Wi-Fi and routers, OBS's own settings window |
| SRT settings (`fflags=nobuffer`, 0.5 s probing) | On one PC: first picture after about 1 second in FFmpeg and 2 seconds in OBS, no growing delay in 12 seconds | A phone on Wi-Fi |
| NDI receiving, sending, take-over, window | In a real libobs against a stand-in for NDI's library. The real NDI 6 library (6.4.0.2) by loading it, sending and receiving by name and by address, between processes and between Windows and Linux. | A real network or Wi-Fi, a real phone or NDI camera, OBS's own window (menu, dialogs, hotkey) |
| Send program by WHIP | On Linux, in a real libobs while it records: against a fake server with a stand-in for OBS's WHIP output (OBS 32.1.0), and once with the real WHIP output, built from the source of OBS 33.0.3, in OBS 33.0.3 against a real WebRTC receiver (aiortc) on the same PC. Sending, 401, 409, 422, 503, a slow and a silent server, a broken connection, profile change, the colour formats I444 and BGRA, closing OBS. Cancel and X of the settings window were played by the test, after OBS's source. The Windows code was compiled. | macOS, OBS on Windows, OBS's own window, every encoder on a graphics card and how many places a card has, next to a real stream, a real network, `https://`, the delay, a whole service long, other receivers |
| Network picture | On Linux, in a real libobs (OBS 32.1.0 and 33.0.3, OpenGL in software) against a sender written for the test: pixels on an ordinary, a 10-bit and an HDR canvas, parts, clearing, silence, broken connections, a picture that comes back, wrong and withdrawn addresses, damaged data, hidden, two sources with one address, a copied scene, a filter, a crop, a scene in a scene, a show transition, removal while connecting, closing OBS. Without OBS, once against the sender of another program on the same PC: 91 changing pictures, every pixel right. The Windows code was compiled and linked, and its imports checked. | macOS, OBS on Windows and its Direct3D 11 renderer, a graphics card and the loss of one, a real HDR screen, OBS's own window, next to a stream or recording, two PCs with a real network or Wi-Fi, a whole service long |
| NTJ Doctor | On Linux with real libobs and x264, and a stand-in for OBS's menu and window | Its window in the real OBS on any system (also the name of the graphics adapter); Quick Sync, AMF and NVENC on real hardware |

The doctor never tries NVENC: its soft encoder asks OBS for the mix of its video, and OBS crashes when it gets a video of our own.

## Licence

GPL-2.0-or-later. The full text of version 2 is in [LICENSE](LICENSE). You may use, change and share the plugin under version 2 of the licence, or (at your option) any later version.

The plugin links against libobs, which is GPL-2.0-or-later, so the plugin has the same licence. The Windows installer carries the same licence in its file information. Other parts and their licences: [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

NDI® is a registered trademark of Vizrt NDI AB, <https://ndi.video/>. This plugin is not made, approved or supported by Vizrt NDI AB. The NDI runtime is not part of this repository or of any of the packages.
