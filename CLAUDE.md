# ntj-obs-mcam — Agent Instructions

OBS Studio plugin (C++17, libobs) that shows the phone of the app `ntj-mcam` as one source and follows the protocol chosen on the phone. It also receives any NDI camera and sends OBS's program over NDI, without DistroAV, and by WHIP. Behaviour, build, install and limits: `README.md`.

## Rules

- The contract with the phone is `docs/control-api.md` in the project `ntj-mcam`, a separate app that is not public (its repository stays private; this repository is public). Change the app, this plugin and that file together. Public text here (README, comments, this file) must not link to that file or to a path on a developer PC; describe the behaviour instead.
- The phone's answers are untrusted: check every field before use (`validate_status`).
- `src/decision.*`, `src/http.*` and `src/poller.*` stay free of libobs, so that the unit tests run without OBS.
- Never commit OBS binaries or the NDI SDK (libraries, samples, manuals, headers of the Advanced SDK). The only exception is `third_party/ndi-headers/`: the headers that carry the MIT licence text. Downloads go to `.cache/`, results to `dist/`; both are git-ignored.
- NDI (`src/ndi/`): the user's free NDI 6 Runtime is loaded at run time, never linked and never shipped. Only table entries up to version 5. No NDI call on OBS's video or UI thread. Nothing runs while nobody watches the output. A camera that nobody shows stays connected and decoding while its "Keep ready while hidden" is on (the default, for cuts without a gap); unticked, it disconnects after the grace time. DistroAV is GPL: never read or copy its source.
- WHIP (`src/whip/`): OBS's own output does the work; `logic.*` stays free of libobs. Never start, stop or release it on OBS's UI thread (it waits for the server), and never touch an output, encoder or service of OBS's stream or recording. x264 only when the operator chose it. The token goes into no log line, message or doctor section.
- Network picture (`src/netpicture/`): only `source.*` uses libobs. Everything that comes in is untrusted: check sizes before memory is taken. Network and unpacking stay off OBS's threads. The path of the address is a secret and goes into no log line, message or doctor section. Its protocol is open (`docs/network-picture.md`): change that file and the code together, and keep old senders working.
- Never work around the time limit of an NDI trial. "NDI®" is used with its trademark notice and a link to <https://ndi.video/>.
- The version stays `0.1.0` (it is in `CMakeLists.txt` only). Raise it, or make a git tag, only when the owner asks. Tell installers apart by their SHA-256.
- Full builds run on a GitHub runner, not on the developer PC (owner rule): push a work branch, start `release.yml` on it by hand (it runs `./build.sh linux` and `./build.sh windows`) and merge into `dev` only when it is green. Locally only short, scoped tests in capped containers.

## Git

- `main` is the default branch; work goes on branches off `dev` and is merged into `dev`. Promote to `main` only when the owner asks.
- Every GitHub Actions workflow is `workflow_dispatch` (or `workflow_call`) only, because CI minutes cost money. `.github/workflows/release.yml` runs `./build.sh linux` and `./build.sh windows` on GitHub-hosted `ubuntu-24.04` (the repository is public, so the minutes are free) and keeps the installer, zip and SHA-256 file as an artifact named `<plugin>-<version>-<short commit>`. Started on a tag `vX.Y.Z` that equals the version in `CMakeLists.txt`, it also makes a DRAFT release. Third-party actions are pinned to full commit SHAs with the version in a comment; no caches, no secrets except `GITHUB_TOKEN`.
- Every promotion to `main` is followed by a build of the installer: start the release workflow by hand on `main` (`gh workflow run release.yml --ref main`). The workflow itself stays manual-only; no automatic trigger.
- Tags go on `main` only, after a promotion, and only when the owner asks.

## Public repository

This repository is public and the code is GPL-2.0-or-later (`LICENSE`; libobs is linked). Keep out of every tracked file and of the history: private names and e-mail addresses, paths of a developer PC, internal host names, keys, and text from the confidential NDI SDK manuals (numbers measured here are fine). The NDI headers in `third_party/ndi-headers/` are the only NDI files; their MIT notice is in `THIRD_PARTY_NOTICES.md`. Show "NDI® is a registered trademark of Vizrt NDI AB" with a link to <https://ndi.video/> wherever NDI is named to users.
