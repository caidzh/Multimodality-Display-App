# Monado, runtime selection, and optional ILLIXR

These instructions prepare paths that could not be exercised in the initial
CPU-only WSL2 environment. They are not a runtime validation report.

## Loader versus runtime

An application links the Khronos OpenXR loader. The loader discovers one active
runtime, such as Monado, from a JSON manifest. Building against headers/loader
does not require Monado; running an OpenXR session does.

Official references:

- [Khronos OpenXR SDK](https://github.com/KhronosGroup/OpenXR-SDK)
- [Khronos registry and loader docs](https://registry.khronos.org/OpenXR/)
- [Monado documentation](https://monado.pages.freedesktop.org/monado/index.html)
- [Monado repository](https://gitlab.freedesktop.org/monado/monado)

The project calls standard OpenXR entry points and no Monado-private API.

## Machine boundary and dependencies

Use native Linux with a compatible Vulkan driver. Monado's compositor requires
graphics capabilities not guaranteed by WSL2 or software Vulkan. A qwerty
simulated HMD removes physical tracking hardware, not the need for a working
graphics stack, compositor, and usually a graphical session.

Inspect Debian/Ubuntu package commands without changing the host:

```bash
./scripts/setup_system_dependencies.sh --with-openxr --with-monado-build
```

Add `--install` only after reviewing output. Distribution packages may provide
the OpenXR loader, development headers, and Monado; names and versions vary.

## Source checkout and build

This repository does not clone Monado. If later added as a submodule, use the
official repository at an exact reviewed commit and avoid recursive download
unless that revision requires it.

```bash
./scripts/init_submodules.sh          # inspect only
./scripts/init_submodules.sh --update # initialize declared pinned revisions
git -C third_party/monado rev-parse HEAD
```

Build an existing checkout into ignored local paths:

```bash
./scripts/build_monado.sh \
  --source third_party/monado \
  --build-dir build-deps/monado \
  --prefix local/monado \
  --install
```

The helper never clones source. It rejects `/`, `/usr`, repository-root/ancestor
outputs, and overlapping source/build/prefix trees before configuring; its
defaults install only below the ignored `local/` tree. Monado options evolve;
inspect the chosen revision and cached options:

```bash
cmake -LAH -N build-deps/monado
```

Confirm qwerty driver and debug GUI support if using a keyboard-controlled
device. Runtime environment variables cannot enable code omitted at build time.

## Select a runtime for one shell

Find the installed manifest and source the session-scoped helper:

```bash
find local/monado -type f -name '*monado*.json' -print
source ./scripts/configure_openxr_runtime.sh \
  local/monado/share/openxr/1/openxr_monado.json
```

It validates the file and exports an absolute `XR_RUNTIME_JSON`. It does not
alter `/etc`, `~/.config`, or an active-runtime symlink. Run
`unset XR_RUNTIME_JSON` to restore normal loader discovery. A manifest whose
library is missing can still fail later during loader startup.

## Build and run the application

```bash
cmake -S . -B build-openxr \
  -DENABLE_OPENXR=ON \
  -DENABLE_VULKAN=OFF
cmake --build build-openxr --parallel
ctest --test-dir build-openxr --output-on-failure
```

Keep the ordinary CPU build configured with both options off. For a
service-enabled Monado build with qwerty and debug GUI, use a graphical terminal:

```bash
QWERTY_ENABLE=1 XRT_DEBUG_GUI=1 local/monado/bin/monado-service
```

Then in another shell, select the same runtime and run:

```bash
./build-openxr/app/multimodality_display_app \
  --backend openxr \
  --episode /absolute/path/to/episode
```

If Monado was built without its service, it is loaded in-process; do not start a
service. Follow the selected checkout's documentation. Diagnostic tools can
include `monado-cli probe` and `XR_LOADER_DEBUG=all`; sanitize verbose logs before
sharing because they contain local paths.

The current OpenXR command is an `XR_MND_headless` lifecycle probe. It validates
the episode and can submit one zero-layer frame, but it does not replay media,
render pixels, or write the mock JSONL trace. `ENABLE_VULKAN` is reserved and
there is no completed GPU video-background renderer, so these steps exercise
optional lifecycle/error handling only, not visual composition.

The current revision rejects `-DENABLE_VULKAN=ON` during configuration. After a
Vulkan composition backend is actually implemented, that guard and this guide
will be updated together.

Decoder selection applies to `--backend mock`: Y4M uses the real CPU decoder;
H.264 uses a clearly labeled stage model unless `--require-decoded-pixels` is
passed, in which case the run rejects it.

## What constitutes a runtime test

A defensible report records OS/native-vs-WSL context, GPU/driver, exact commits
and options, manifest and service mode, simulated versus physical HMD, lifecycle
outcomes, and trace/log locations. Compilation is not a Monado run; instance
creation is not rendering; a simulated HMD is not headset/Android validation;
software rendering is not meaningful XR performance evidence.

## Optional ILLIXR boundary

ILLIXR comes only after the direct Monado path is stable:

- [ILLIXR documentation](https://illixr.github.io/ILLIXR/latest/)
- [ILLIXR repository](https://github.com/ILLIXR/ILLIXR)

```text
this application -> Khronos OpenXR loader -> Monado/ILLIXR experiment
```

No ILLIXR type enters the episode, scheduler, source interface, or render model.
It is not a mandatory application dependency and must not displace the stable
direct-Monado path.

```bash
./scripts/build_illixr.sh \
  --source third_party/ILLIXR \
  --profile /absolute/path/to/reviewed-profile.yaml
```

The chosen profile controls plugins, dependencies, data, and integration.
Upstream configuration may fetch external projects, so inspect the exact source
and profile before running. The helper applies the same protected-output and
overlap checks as the Monado helper. This repository claims no ILLIXR,
Monado-ILLIXR, GPU, or headset execution.
