{ pkgs ? import ../../nix/nixpkgs.nix {} }:
pkgs.stdenvNoCC.mkDerivation {
  pname = "brook-coordinator-chat";
  version = "0.1";
  src = ./.;
  nativeBuildInputs = [ pkgs.makeWrapper pkgs.python3 ];
  dontBuild = true;
  doCheck = true;
  checkPhase = ''
    python3 -m unittest -v test_coordinator_chat
  '';
  installPhase = ''
    install -Dm644 coordinator_chat.py "$out/libexec/coordinator_chat.py"
    mkdir -p "$out/bin"
    makeWrapper ${pkgs.python3}/bin/python3 "$out/bin/brook-coordinator-chat" \
      --add-flags "$out/libexec/coordinator_chat.py"
  '';
}
