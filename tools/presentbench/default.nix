{ pkgs ? import ../../nix/nixpkgs.nix {} }:
# brook-presentbench: present-path benchmark (README.md). Links only libraries from the repository's
# nixpkgs pin, so the binary runs against a Brook guest's store; the RTX bundle also carries them.
pkgs.stdenv.mkDerivation {
  pname = "brook-presentbench";
  version = "0.1";
  src = ./.;
  nativeBuildInputs = [ pkgs.glslang pkgs.python3 pkgs.wayland-scanner pkgs.pkg-config ];
  buildInputs = [ pkgs.vulkan-headers pkgs.vulkan-loader pkgs.wayland pkgs.libxcb pkgs.zlib ];
  buildPhase = ''
    runHook preBuild
    P=${pkgs.wayland-protocols}/share/wayland-protocols
    wayland-scanner client-header $P/stable/xdg-shell/xdg-shell.xml xdg-shell-client-protocol.h
    wayland-scanner private-code $P/stable/xdg-shell/xdg-shell.xml xdg-shell-protocol.c
    D=$P/unstable/linux-dmabuf/linux-dmabuf-unstable-v1.xml
    wayland-scanner client-header $D linux-dmabuf-v1-client-protocol.h
    wayland-scanner private-code $D linux-dmabuf-v1-protocol.c
    glslangValidator -V --target-env vulkan1.1 content.comp -o content.spv
    python3 -c 'import struct,sys; d=open("content.spv","rb").read(); print("static const uint32_t content_spv[] = {" + ",".join(hex(v) for (v,) in struct.iter_unpack("<I", d)) + "};")' > content_spv.h
    $CC -std=gnu11 -O2 -g -Wall -Wextra -Werror -I. \
      main.c marker.c vk.c x11.c wl.c xdg-shell-protocol.c linux-dmabuf-v1-protocol.c \
      $(pkg-config --cflags --libs wayland-client xcb zlib) -lvulkan -lpthread -lm -o brook-presentbench
    $CC -std=gnu11 -O2 -Wall -Wextra -Werror marker_test.c marker.c -o marker-test
    ./marker-test
    runHook postBuild
  '';
  installPhase = ''
    runHook preInstall
    mkdir -p $out/bin $out/share/presentbench
    install -m 755 brook-presentbench $out/bin/
    install -m 755 presentbench-matrix.sh $out/bin/presentbench-matrix
    install -m 644 README.md $out/share/presentbench/
    runHook postInstall
  '';
}
