{ pkgs ? import ../../nix/nixpkgs.nix {} }:
# brook-gpu-clock-probe: the GPU's shader clock, or with --bandwidth its VRAM copy bandwidth, measured on the GPU (README.md). Links only
# libraries from the repository's nixpkgs pin, so it runs from /data/home on a Brook machine.
pkgs.stdenv.mkDerivation {
  pname = "brook-gpu-clock-probe";
  version = "0.1";
  src = ./.;
  nativeBuildInputs = [ pkgs.glslang pkgs.python3 ];
  buildInputs = [ pkgs.vulkan-headers pkgs.vulkan-loader ];
  buildPhase = ''
    runHook preBuild
    for shader in clock bandwidth; do
      glslangValidator -V --target-env vulkan1.1 $shader.comp -o $shader.spv
      python3 -c 'import struct, sys; n = sys.argv[1]; d = open(n + ".spv", "rb").read(); print("static const uint32_t " + n + "_spv[] = {" + ",".join(hex(v) for (v,) in struct.iter_unpack("<I", d)) + "};")' $shader > ''${shader}_spv.h
    done
    $CC -std=gnu11 -O2 -g -Wall -Wextra -Werror -I. main.c -lvulkan -lm -o brook-gpu-clock-probe
    $CC -std=gnu11 -O2 -Wall -Wextra -Werror stats_test.c -lm -o stats-test
    ./stats-test
    runHook postBuild
  '';
  installPhase = ''
    runHook preInstall
    install -Dm755 brook-gpu-clock-probe $out/bin/brook-gpu-clock-probe
    runHook postInstall
  '';
}
