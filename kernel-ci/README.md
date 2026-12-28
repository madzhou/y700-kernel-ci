# Y700 / ColorOS17 · GKI 5.10 kernel CI (stage 1: build environment probe)

This repository is used by GitHub Actions (public repo) to build the Android GKI
5.10.233 (android12-5.10-2025-02) aarch64 kernel and a minimal external module.
Stage 1 only validates that the cloud build environment produces a `.ko` that
matches the device kernel ABI (MODVERSIONS / KMI generation 9). No device
flashing happens here.

## How to run (manual)

1. Sign in to GitHub and create a new **public** repository, e.g. `y700-kernel-ci`.
2. Upload every file in this folder (keep the `.github/workflows/` folder structure).
   - Web UI: **Add file -> Upload files**, drag the whole folder content, commit to `main`.
   - Do not upload any private data or tokens.
3. Open **Actions** tab, select workflow **gki-5.10-hello**, click **Run workflow**.
4. Wait for the run (first run: repo sync + kernel build, may take 1-3 hours).
5. Download the artifact `gki-5.10.233-hello-<run_number>.zip` from the run page.
   It contains:
   - `build-gki.log` (kernel build log)
   - `build-hello.log` (external module build log)
   - `out-module/hello.ko`
6. Send back the artifact zip (or the key error lines from the logs).

## Workflow steps

- clean preinstalled runner SDKs to free disk space
- repo init/sync `kernel/manifest` branch `common-android12-5.10`
- pin `common` to branch `android12-5.10-2025-02` (Linux 5.10.233, KMI 9)
- build GKI aarch64 with `build/build.sh` (clang-r416183b, LTO/CFI as upstream)
- compile `modules/hello` against the build tree and upload `hello.ko`

## Files

- `.github/workflows/gki-hello.yml` - workflow definition
- `scripts/build_hello.sh` - builds the external module against the kernel out dir
- `modules/hello/hello.c`, `modules/hello/Makefile` - minimal probe module
