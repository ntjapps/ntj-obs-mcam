# ntj-obs-mcam — Agent Instructions

OBS Studio plugin (C++17, libobs) that shows the phone of the app Bildfunk (once NTJ MCam) as one source and follows the protocol chosen on the phone. It also receives any NDI camera and sends OBS's program over NDI, without DistroAV, sends it by WHIP next to the stream, and shows a picture with transparency from the network. Behaviour, build, install and limits: `README.md`.

## GitHub Actions costs money: never start a run on your own (owner rule, 2026-12-27)

This applies to every account, session, model and subagent, and it overrides anything else in this repository that says to start a workflow.

- **Never start a GitHub Actions run**, release builds included (`gh workflow run`, a re-run, the API, the website), unless the owner asks for that specific run after you have told them what it costs: the workflow, the runners, about how many minutes, and whether those minutes are billed.
- A request to promote, tag, release, deploy or finish something is not a request for a run. Say which run would be needed and what it costs, then wait for the answer.
- **Never suggest GitHub Actions as a fallback** when something else fails. Report what could not be built or checked.
- **Which CI does what (owner rule, 2026-12-30).** macOS and iOS builds: Codemagic (`codemagic.yaml`). macOS and iOS tests, and Windows tests and builds: CircleCI (`.circleci/config.yml`). Linux jobs: Blacksmith runners, never with sticky disks (billed storage). In a PUBLIC repository the main run stays on GitHub Actions with GitHub-hosted runners, Linux included, because those are free there; its Codemagic and CircleCI files are the second option. Everything is started by hand only: no push, pull request, tag or schedule trigger, and in CircleCI the `target` parameter defaults to `none`, which runs nothing.

## Rules

- The contract with the phone is `docs/control-api.md` in the project `ntj-mcam`, a separate app that is not public (its repository stays private; this repository is public). Change the app, this plugin and that file together. Public text here (README, comments, this file) must not link to that file or to a path on a developer PC; describe the behaviour instead.
- The source is called "Bildfunk Phone" for users. The plugin's own name stays NTJ MCam, and so do source ids, file and module names, settings keys, `_ntj-mcam._tcp` and the check `"app": "ntj-mcam"`: scenes, updates and older phones depend on them.
- The phone's answers are untrusted: check every field before use (`validate_status`).
- `src/decision.*`, `src/http.*`, `src/poller.*`, `src/mdns.*` and `src/discovery.*` stay free of libobs, so that the unit tests run without OBS.
- Never commit OBS binaries or the NDI SDK (libraries, samples, manuals, headers of the Advanced SDK). The only exception is `third_party/ndi-headers/`: the headers that carry the MIT licence text. Downloads go to `.cache/`, results to `dist/`; both are git-ignored.
- NDI (`src/ndi/`): the user's free NDI 6 Runtime is loaded at run time, never linked and never shipped. Only table entries up to version 5. No NDI call on OBS's video or UI thread. Nothing runs while nobody watches the output. A camera that nobody shows stays connected and decoding while its "Keep ready while hidden" is on (the default, for cuts without a gap); unticked, it disconnects after the grace time. DistroAV is GPL: never read or copy its source.
- WHIP (`src/whip/`): OBS's own output does the work; `logic.*` stays free of libobs. Never start, stop or release it on OBS's UI thread (it waits for the server), and never touch an output, encoder or service of OBS's stream or recording. x264 only when the operator chose it. The token goes into no log line, message or doctor section.
- Network picture (`src/netpicture/`): only `source.*` uses libobs. Everything that comes in is untrusted: check sizes before memory is taken. Network and unpacking stay off OBS's threads. The path of the address is a secret and goes into no log line, message or doctor section. Its protocol is open (`docs/network-picture.md`): change that file and the code together, and keep old senders working.
- Never work around the time limit of an NDI trial. "NDI®" is used with its trademark notice and a link to <https://ndi.video/>.
- The version stays `0.1.2` (it is in `CMakeLists.txt` only). Raise it, or make a git tag, only when the owner asks. Tell installers apart by their SHA-256.
- `packaging/` and `src/platform/` (Linux and macOS packages, what differs between the systems) are the same in all NTJ plugins, except `packaging/plugin.env`; change them together. Packages for Linux are built on Ubuntu 26.04, those for macOS on GitHub's `macos-15` (the main run) or on Codemagic (the second option). There is no Apple developer certificate: ad-hoc signing only, and the README says what users must do.
- `src/doctor/` and `docs/doctor.md` (the NTJ Doctor) are at home here and copied unchanged into ntj-obs-vertical and ntj-obs-capture: raise `kVersion` with every change and copy it there. This plugin's own section is `src/doctor_section.*`.
- `tests/obs-try/` plays the phones while `packaging/try_in_obs.py` has the real OBS running. It needs no NDI and no phone. An exit code of OBS is only forgiven where OBS fails without the plugin too, with the reason in the program.
- Never use GitHub Actions for tests or build checks (owner rule 2026-12-26, replaces "merge only when `release.yml` is green"). Before a merge into `dev`, run short, scoped tests locally in capped containers, and say in the pull request what was not checked (Windows, macOS, the real OBS). `release.yml` only makes release files. The macOS and Windows tests of the second option are on CircleCI (rule at the top).

## Git

- `main` is the default branch; work goes on branches off `dev` and is merged into `dev`. Promote to `main` only when the owner asks.
- Every GitHub Actions workflow is `workflow_dispatch` (or `workflow_call`) only, because CI minutes cost money. `.github/workflows/release.yml` (byte-identical in ntj-obs-vertical and ntj-obs-capture; change all together) builds, tests and tries in the real OBS what a plugin has: Linux and Windows on GitHub-hosted `ubuntu-24.04`, the side panel on `windows-2022`, macOS on `macos-15` and `macos-15-intel` (free for a public repository). It keeps all files, named `<plugin>-<version>-<platform>.<ext>`, with the SHA-256 file for 1 day as an artifact named `<plugin>-<version>-<short commit>`. Started on a tag `vX.Y.Z` that equals the version in `CMakeLists.txt`, it also makes a DRAFT release. Third-party actions are pinned to full commit SHAs with the version in a comment; no caches, no secrets except `GITHUB_TOKEN`.
- `release.yml` is the main run, because this repository is public. The second option, also started by hand only: `codemagic.yaml` builds the macOS package (unsigned, with its SHA-256 file), and `.circleci/config.yml` has the Windows tests and builds (`target` `windows`) and the macOS test (`target` `macos`, which keeps no package). Both files are the same in ntj-obs-mcam, ntj-obs-vertical and ntj-obs-capture: change all together.
- A promotion to `main` does not start a build. When new installers are needed, tell the owner what a run of `release.yml` on `main` costs and wait for the answer (rule at the top). The workflow stays manual-only; no automatic trigger.
- Tags go on `main` only, after a promotion, and only when the owner asks.

## Public repository

This repository is public and the code is GPL-2.0-or-later (`LICENSE`; libobs is linked). Keep out of every tracked file and of the history: private names and e-mail addresses, paths of a developer PC, internal host names, keys, and text from the confidential NDI SDK manuals (numbers measured here are fine). The NDI headers in `third_party/ndi-headers/` are the only NDI files; their MIT notice is in `THIRD_PARTY_NOTICES.md`. Show "NDI® is a registered trademark of Vizrt NDI AB" with a link to <https://ndi.video/> wherever NDI is named to users.
