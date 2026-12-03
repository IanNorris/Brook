{ pkgs, ... }:
let photos = import ../../tools/brook-photos-pkg { inherit pkgs; };
in {
  name = "Photos";
  packages = [ photos ];
  version = photos.version;
  executable = "hardware-brook-photos";
  wrap = "brook-photos";
  # The package's own entry: Exec=brook-photos %f, MimeType=image/*, which
  # Files opens through mimeapps.list (nix/desktop-files.nix).
  desktop = { id = "org.brook.Photos"; };
  # Beyond the GTK 3 runtime the session already carries.
  sizeMiB = 2;
}
