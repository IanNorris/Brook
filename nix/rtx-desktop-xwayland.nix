# Opt-in Xwayland with glamor on Zink. Build with the desktop's usual
# selected profile (with or without the games overlay) as base.
{ pkgs ? import ./nixpkgs.nix { config.allowUnfree = false; }
, base
, driver ? "nvk"
, nvkIcd ? null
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
  xwayland = pkgs.writeShellScript "brook-xwayland-zink" ''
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
      exec ${server} "$@"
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
pkgs.runCommand "brook-rtx-desktop-xwayland-${driver}" {} ''
  mkdir -p "$out"
  cp -a ${nvk}/. "$out/"
  chmod u+w "$out" "$out/bin" "$out/share" "$out/share/brook"
  rm "$out/bin/Xwayland" "$out/bin/waylandd"
  ln -s ${waylandd}/bin/waylandd "$out/bin/waylandd"
  ln -s ${xwayland} "$out/bin/Xwayland"
  ln -sfn ${pkgs.xdpyinfo}/bin/xdpyinfo "$out/bin/xdpyinfo"
  ${pkgs.lib.optionalString (driver == "nvk") ''
    ln -sfn ${pkgs.writeText "brook-xwayland-nvk" "1
"} "$out/share/brook/xwayland-nvk"
  ''}
''
