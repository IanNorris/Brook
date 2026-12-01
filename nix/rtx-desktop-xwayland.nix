# Opt-in Xwayland with glamor on Zink. Build with the desktop's usual
# selected profile (with or without the games overlay) as base.
{ pkgs ? import ./nixpkgs.nix { config.allowUnfree = false; }
, base
, driver ? "nvk"
, nvkIcd ? null
, featureGated ? false
, waylandd ? pkgs.callPackage ../tools/waylandd-pkg {}
}:
let
  nvk = import ./rtx-desktop-nvk.nix { inherit pkgs base nvkIcd; };
  inherit (nvk) mesa;
  gpu = {
    nvk = { node = "/dev/dri/renderD130"; icd = nvk.nouveauIcd; };
    virtio = {
      node = "/dev/dri/renderD128";
      icd = "${mesa}/share/vulkan/icd.d/virtio_icd.x86_64.json";
    };
  }.${driver};
  icd = pkgs.lib.escapeShellArg gpu.icd;
  server = "${pkgs.xwayland}/bin/Xwayland";
  xdpyinfo = "${pkgs.xdpyinfo}/bin/xdpyinfo";
  dri3Probe = pkgs.stdenv.mkDerivation {
    pname = "brook-xwayland-dri3-probe";
    version = "1";
    src = ../tools/xwayland-dri3-probe;
    buildInputs = [ pkgs.libxcb ];
    buildPhase = ''
      runHook preBuild
      $CC -O2 -Wall -Wextra -Werror main.c -lxcb-dri3 -lxcb-present -lxcb -o brook-xwayland-dri3-probe
      runHook postBuild
    '';
    installPhase = ''
      runHook preInstall
      install -Dm755 brook-xwayland-dri3-probe "$out/bin/brook-xwayland-dri3-probe"
      runHook postInstall
    '';
  };
  # Preserve the forced software WSI until the local server can open the
  # matching render node using DRI3. Explicit alternate modes remain usable.
  x11Presentation = pkgs.writeShellScript "brook-xwayland-vulkan-presentation" ''
    if [ "''${BROOK_XWAYLAND_DRI3:-0}" = 1 ] &&
       [ "''${MESA_VK_WSI_DEBUG:-}" = sw,noshm ] &&
       [ "''${DISPLAY:-}" = :0 ] &&
       ${pkgs.coreutils}/bin/timeout 2 ${dri3Probe}/bin/brook-xwayland-dri3-probe; then
      unset MESA_VK_WSI_DEBUG
    fi
    exec "$@"
  '';
  xwayland = pkgs.writeShellScript "brook-xwayland-zink" ''
    ${pkgs.lib.optionalString featureGated ''
      if [ "''${BROOK_XWAYLAND_DRI3:-0}" != 1 ]; then
        exec ${base}/bin/Xwayland "$@"
      fi
    ''}
    use_software() {
      local args=()
      while [ "$#" -gt 0 ]; do
        case "$1" in
          -glamor) shift 2 ;;
          -shm) shift ;;
          *) args+=("$1"); shift ;;
        esac
      done
      export LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe
      unset MESA_LOADER_DRIVER_OVERRIDE
      exec ${server} "''${args[@]}" -shm +extension GLX +iglx
    }

    export LIBGL_DRIVERS_PATH=${mesa}/lib/dri GBM_BACKENDS_PATH=${mesa}/lib/gbm
    export __EGL_VENDOR_LIBRARY_FILENAMES=${mesa}/share/glvnd/egl_vendor.d/50_mesa.json
    export LD_LIBRARY_PATH=${mesa}/lib:${nvk.loader}/lib:${pkgs.libglvnd}/lib''${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}
    if [ "''${BROOK_XWAYLAND_SOFTWARE_GLX:-0}" = 1 ]; then
      use_software "$@"
    fi

    # The RTX render node becomes available when GSP-RM finishes starting.
    # Wait in this child so native Wayland can service clients meanwhile.
    for ((attempt = 0; attempt < 50; ++attempt)); do
      if [ -c ${gpu.node} ]; then break; fi
      ${pkgs.coreutils}/bin/sleep 0.1
    done
    if [ ! -c ${gpu.node} ]; then
      printf '%s\n' 'brook-xwayland-zink: ${gpu.node} unavailable, using software GLX' >&2
      use_software "$@"
    fi

    unset XWAYLAND_NO_GLAMOR LIBGL_ALWAYS_SOFTWARE GBM_ALWAYS_SOFTWARE GALLIUM_DRIVER MESA_VK_WSI_DEBUG
    export MESA_LOADER_DRIVER_OVERRIDE=zink GBM_BACKEND=dri
    export VK_DRIVER_FILES=${icd} VK_ICD_FILENAMES=${icd}
    printf '%s\n' 'brook-xwayland-zink: glamor on ${driver} (${gpu.node})' >&2
    exec ${server} "$@"
  '';
in
assert !featureGated || driver == "nvk";
pkgs.runCommand "brook-rtx-desktop-xwayland-${driver}" {} ''
  mkdir -p "$out"
  cp -a ${nvk}/. "$out/"
  chmod u+w "$out" "$out/bin" "$out/share" "$out/share/brook"
  rm "$out/bin/Xwayland" "$out/bin/waylandd"
  ln -s ${waylandd}/bin/waylandd "$out/bin/waylandd"
  ln -s ${xwayland} "$out/bin/Xwayland"
  ln -sfn ${xdpyinfo} "$out/bin/xdpyinfo"
  ${pkgs.lib.optionalString featureGated ''
    # The tested opt-in applies to Steam's whole process tree and to the
    # standalone Vulkan wrapper. A profile with no Steam is also supported.
    for bin in brook-vulkan-run brook-steam brook-steam-soft; do
      if [ ! -e "$out/bin/$bin" ]; then continue; fi
      original="$(readlink -f "$out/bin/$bin")"
      if [[ "$original" = "$out/"* ]]; then
        mv "$out/bin/$bin" "$out/bin/$bin.brook-base"
        original="$out/bin/$bin.brook-base"
      else
        rm "$out/bin/$bin"
      fi
      printf '#!%s\nexec %s "%s" "$@"\n' \
        ${pkgs.runtimeShell} ${x11Presentation} "$original" > "$out/bin/$bin"
      chmod +x "$out/bin/$bin"
    done
    ln -s ${dri3Probe}/bin/brook-xwayland-dri3-probe "$out/bin/brook-xwayland-dri3-probe"
    printf '1\n' > "$out/share/brook/xwayland-dri3"
  ''}
  ${pkgs.lib.optionalString (driver == "nvk" && !featureGated) ''
    ln -sfn ${pkgs.writeText "brook-xwayland-nvk" "1
"} "$out/share/brook/xwayland-nvk"
  ''}
''
