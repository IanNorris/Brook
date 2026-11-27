# brook-vktrace: diagnostic Vulkan layer

`VK_LAYER_BROOK_vktrace` is a small pass-through Vulkan layer for finding out
what a game does before (or instead of) rendering. It logs instance creation
(app name, engine, enabled extensions), every `vkGetInstanceProcAddr` name the
first time it is asked for, physical-device enumeration and properties,
Xlib/Wayland presentation-support queries, surface creation, surface
capabilities and present rectangles, and `vkCreateDevice` extensions.

It also carries SDL2 diagnostics, because games built on SDL2 (Baldur's Gate 3)
pick their displays through SDL before they touch Vulkan:

- at `vkCreateInstance` it probes the app's own SDL (inside its Steam Runtime
  container): `SDL_WasInit`, video driver, display count, desktop modes and
  bounds, plus `DISPLAY`/`WAYLAND_DISPLAY`/`XDG_RUNTIME_DIR`/`SDL_VIDEODRIVER`
  and whether libX11/Xrandr/Xcursor/Xi load;
- a 20 s watch thread logs every change of SDL's init mask, display count and
  error string;
- optional GOT hooks on the main executable's SDL imports (see below);
- an optional workaround that initialises SDL video for the app.

The layer is diagnostic tooling only, not part of any image.

## Build

It must load inside Steam's sniper container (glibc 2.31-era), so the source
pins `dlsym`, `dlopen`, `pthread_create`, `pthread_detach` and
`dl_iterate_phdr` to their `GLIBC_2.2.5` versions. On the build host:

```sh
nix-shell -p gcc vulkan-headers --run \
  'gcc -shared -fPIC -O2 -fvisibility=hidden -o libVkLayer_brook_vktrace.so brook_vktrace.c -ldl -lpthread'
objdump -T libVkLayer_brook_vktrace.so | grep -o 'GLIBC_[0-9.]*' | sort -u   # expect nothing newer than 2.4
```

## Install (explicit layer in Steam's HOME)

Copy the `.so` and `VkLayer_brook_vktrace.json` (same directory;
`library_path` is relative) into the Vulkan explicit layer directory of the HOME
that Steam and its games see. On the RTX desktop that is
`/data/home/.local/share/brook/steam-client/user/.local/share/vulkan/explicit_layer.d/`
(upload with `notes/m5/hw/xfer.py put`, owner uid 1000, mode 0755 for the
`.so`). An explicit layer is inactive until it is requested, so it can stay
installed.

Create the log directory (`brook-vktrace/` in the same HOME) and enable the
layer per launch, for example with the desktop kit's `appl.sh`:

```sh
bash /data/home/brook-kit/appl.sh 1086940 TAG \
  VK_INSTANCE_LAYERS=VK_LAYER_BROOK_vktrace \
  VK_LOADER_LAYERS_ENABLE=VK_LAYER_BROOK_vktrace \
  BROOK_VKTRACE_DIR=/data/home/.local/share/brook/steam-client/user/brook-vktrace \
  BROOK_VKTRACE_APP=Baldur BROOK_VKTRACE_SDLVIDEO=1
```

## Environment

| Variable | Effect |
|---|---|
| `BROOK_VKTRACE_DIR` | Directory for `vktrace-<pid>.log` (default `/tmp`, which is private to the container). |
| `BROOK_VKTRACE_APP` | Substring of `VkApplicationInfo::pApplicationName`; the hooks and the video workaround apply only to matching apps (BG3: `Baldur`). Unset means every app. Plain logging is always on. |
| `BROOK_VKTRACE_SDLHOOK` | Patch the executable's GOT/PLT slots for `SDL_Init`, `SDL_InitSubSystem`, `SDL_VideoInit`, `SDL_QuitSubSystem`, `SDL_SetHint`, `SDL_CreateWindow` and the display queries, logging arguments, results and the same-thread `SDL_GetError`. |
| `BROOK_VKTRACE_SDLVIDEO` | Workaround (test aid): if SDL video is not initialised at `vkCreateInstance`, call `SDL_InitSubSystem(SDL_INIT_VIDEO)` on the app's thread. Lets BG3 get past "no displays found" on Brook. |

## Findings it produced

- BG3 calls `SDL_GetNumVideoDisplays` without ever initialising SDL video
  (`SDL_WasInit` = 0x6200), so it reports "no displays found" and exits.
  With `BROOK_VKTRACE_SDLVIDEO=1` it opens a 3840x2160 window on NVK.
