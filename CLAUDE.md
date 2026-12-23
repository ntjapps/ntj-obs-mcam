# ntj-obs-mcam — Agent Instructions

OBS Studio plugin (C++17, libobs) that shows the phone of the app `ntj-mcam` as one source and follows the protocol chosen on the phone. Behaviour, build, install and limits: `README.md`.

## Rules

- The contract with the phone is `docs/control-api.md` in the project `ntj-mcam`. Change the app, this plugin and that file together.
- The phone's answers are untrusted: check every field before use (`validate_status`).
- `src/decision.*`, `src/http.*` and `src/poller.*` stay free of libobs, so that the unit tests run without OBS.
- Never commit OBS binaries or the NDI SDK. Downloads go to `.cache/`, results to `dist/`; both are git-ignored.
- Build and test only with `./build.sh` (capped containers). It must pass before every commit.

## Git

- `main` is the default branch; work goes on branches off `dev` and is merged into `dev`. Promote to `main` only when the owner asks.
- Every GitHub Actions workflow is `workflow_dispatch` (or `workflow_call`) only, because CI minutes cost money.
