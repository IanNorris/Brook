{ pkgs ? import ./nixpkgs.nix { config.allowUnfree = false; }
, base
, nvkIcd ? null
}:
let
  inherit (pkgs) lib;
  baseProfile = builtins.storePath base;
  mesa = (import ./runtime-graphics.nix { inherit pkgs; }).mesaRuntime;
  loader = pkgs.vulkan-loader;
  icds = "${mesa}/share/vulkan/icd.d";
  nouveauIcd = if nvkIcd == null then "${icds}/nouveau_icd.x86_64.json"
               else builtins.storePath nvkIcd;
  launcher = pkgs.writeShellScript "brook-vulkan-run" ''
    case "''${BROOK_VULKAN_DRIVER:-nvk}" in
      nvk) icd=${lib.escapeShellArg nouveauIcd} ;;
      virtio) icd=${icds}/virtio_icd.x86_64.json ;;
      lavapipe) icd=${icds}/lvp_icd.x86_64.json ;;
      *) printf '%s\n' 'BROOK_VULKAN_DRIVER must be nvk, virtio or lavapipe' >&2; exit 64 ;;
    esac

    export VK_DRIVER_FILES="$icd" VK_ICD_FILENAMES="$icd"
    export LIBGL_DRIVERS_PATH=${mesa}/lib/dri GBM_BACKENDS_PATH=${mesa}/lib/gbm
    export __EGL_VENDOR_LIBRARY_FILENAMES=${mesa}/share/glvnd/egl_vendor.d/50_mesa.json
    export __GLX_VENDOR_LIBRARY_NAME=mesa
    export LD_LIBRARY_PATH=${mesa}/lib:${loader}/lib:${pkgs.libglvnd}/lib''${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}

    case "''${1:-}" in
      vulkaninfo|vkcube) tool=${pkgs.vulkan-tools}/bin/"$1"; shift ;;
      eglinfo|glxinfo|glxgears) tool=${pkgs.mesa-demos}/bin/"$1"; shift ;;
      "") printf '%s\n' 'usage: brook-vulkan-run TOOL [ARG...]' >&2; exit 64 ;;
      *) tool=$1; shift ;;
    esac
    exec "$tool" "$@"
  '';
in
pkgs.runCommand "brook-rtx-desktop-nvk" {
  passthru = { inherit mesa loader nouveauIcd; inherit (pkgs) vulkan-tools mesa-demos; };
} ''
  mkdir -p "$out"
  cp -a ${baseProfile}/. "$out/"
  chmod u+w "$out" "$out/bin"
  test -e ${mesa}/lib/dri/zink_dri.so
  test -f ${lib.escapeShellArg nouveauIcd}
  test -f ${icds}/lvp_icd.x86_64.json
  ln -sfn ${launcher} "$out/bin/brook-vulkan-run"
  for package in ${lib.escapeShellArgs [ pkgs.vulkan-tools pkgs.mesa-demos ]}; do
    for binary in "$package"/bin/*; do
      name=''${binary##*/}
      if [ ! -e "$out/bin/$name" ] && [ ! -L "$out/bin/$name" ]; then
        ln -s "$binary" "$out/bin/$name"
      fi
    done
  done
''
