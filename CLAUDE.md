# ntj-obs-mcam — Agent Instructions

OBS Studio plugin (C++17, libobs) that shows the phone of the app `ntj-mcam` as one source and follows the protocol chosen on the phone. It also receives any NDI camera and sends OBS's program over NDI, without DistroAV. Behaviour, build, install and limits: `README.md`.

## Rules

- The contract with the phone is `docs/control-api.md` in the project `ntj-mcam`. Change the app, this plugin and that file together.
- The phone's answers are untrusted: check every field before use (`validate_status`).
- `src/decision.*`, `src/http.*` and `src/poller.*` stay free of libobs, so that the unit tests run without OBS.
- Never commit OBS binaries or the NDI SDK (libraries, samples, manuals, headers of the Advanced SDK). The only exception is `third_party/ndi-headers/`: the headers that carry the MIT licence text. Downloads go to `.cache/`, results to `dist/`; both are git-ignored.
- NDI (`src/ndi/`): the user's free NDI 6 Runtime is loaded at run time, never linked and never shipped. Only table entries up to version 5. No NDI call on OBS's video or UI thread. Nothing runs while nobody watches the output. A camera that nobody shows stays connected and decoding while its "Keep ready while hidden" is on (the default, for cuts without a gap); unticked, it disconnects after the grace time. DistroAV is GPL: never read or copy its source.
- Never work around the time limit of an NDI trial. "NDI®" is used with its trademark notice and a link to <https://ndi.video/>.
- The version stays `0.1.0` (it is in `CMakeLists.txt` only). Raise it, or make a git tag, only when the owner asks. Tell installers apart by their SHA-256.
- Build and test only with `./build.sh` (capped containers). It must pass before every commit.

## Git

- `main` is the default branch; work goes on branches off `dev` and is merged into `dev`. Promote to `main` only when the owner asks.
- Every GitHub Actions workflow is `workflow_dispatch` (or `workflow_call`) only, because CI minutes cost money.
