{
  description = "foot — fast, lightweight Wayland terminal emulator (local dev build)";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";

  outputs = { self, nixpkgs }:
    let
      systems = [ "x86_64-linux" "aarch64-linux" ];
      forAllSystems = nixpkgs.lib.genAttrs systems;
      pkgsFor = system: nixpkgs.legacyPackages.${system};

      # nixpkgs' foot with the source replaced by this checkout. foot needs
      # fcft >= 3.4.0; drop the fcft override once nixpkgs has it.
      footFor = system:
        let
          pkgs = pkgsFor system;
          fcft = pkgs.fcft.overrideAttrs (old: {
            version = "3.4.1";
            src = pkgs.fetchgit {
              url = "https://codeberg.org/dnkl/fcft.git";
              rev = "3.4.1";
              hash = "sha256-KrOZISuXB10Rh2+PMxqErgR8k3zyJpXv6UoSFv8eHAc=";
            };
            mesonFlags = old.mesonFlags ++ [ "-Dsvg-backend=nanosvg" ];
          });
        in
        (pkgs.foot.override { inherit fcft; }).overrideAttrs (old: {
          version = "1.29.0-dev";
          src = self;
          buildInputs = old.buildInputs ++ [ pkgs.systemdLibs ];
        });
    in
    {
      packages = forAllSystems (system: rec {
        foot = footFor system;
        default = foot;
      });

      # `nix develop` drops you into a shell with meson/ninja/pkg-config/
      # wayland-scanner/scdoc and every build/runtime dependency on PATH, so
      # you can run `meson setup build && ninja -C build` against the working
      # tree directly.
      devShells = forAllSystems (system:
        let pkgs = pkgsFor system; in {
          default = pkgs.mkShell {
            inputsFrom = [ (footFor system) ];
            packages = with pkgs; [ meson ninja pkg-config wayland-scanner scdoc ];
          };
        });
    };
}
