{ pkgs ? import ../../nix/nixpkgs.nix {} }:
pkgs.stdenv.mkDerivation {
  pname = "brook-glass-stress";
  version = "0.1";
  src = ./.;
  buildPhase = ''
    runHook preBuild
    cp ${../../src/shared/brook_sched_run_probe.h} brook_sched_run_probe.h
    $CC -std=c11 -O2 -Wall -Wextra -Werror -pthread main.c stress.c stress_metrics.c -o brook-glass-stress
    runHook postBuild
  '';
  doCheck = pkgs.stdenv.buildPlatform.canExecute pkgs.stdenv.hostPlatform
    && pkgs.stdenv.hostPlatform.isLinux;
  checkPhase = ''
    runHook preCheck
    $CC -std=c11 -O2 -Wall -Wextra -Werror -pthread test_config.c stress.c stress_metrics.c -o test-config
    ./test-config
    runHook postCheck
  '';
  installPhase = ''
    runHook preInstall
    install -Dm755 brook-glass-stress "$out/bin/brook-glass-stress"
    runHook postInstall
  '';
}
