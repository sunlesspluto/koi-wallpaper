{
  description = "Koi-wallpaper Devshell";
  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";

  outputs = { self, nixpkgs }:
  let
    system = "x86_64-linux";
    pkgs = nixpkgs.legacyPackages.${system};

    koi-wallpaper = pkgs.stdenv.mkDerivation {
      pname = "koi-wallpaper";
      version = "0.1.0";
      src = self;

      strictDeps = true;

      nativeBuildInputs = with pkgs; [
        pkg-config
        wayland-scanner
      ];

      buildInputs = with pkgs; [
        wayland
        wayland-protocols
        libGL
        libpng
      ];
  
      makeFlags = [ "PREFIX=$(out)" ];

      doInstallCheck = true;
      installCheckPhase = ''
        runHook preInstallCheck
        "$out/bin/koi" --check
        runHook postInstallCheck
      '';

      meta.mainProgram = "koi";
    };
  in {
    packages.${system}.default = koi-wallpaper;

    devShells.${system}.default = pkgs.mkShell {
      inputsFrom = [ koi-wallpaper ];
    };
  };
}
