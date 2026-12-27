{
  description = "Build environment of smp_groovebox";

  inputs.nixpkgs.url = "github:nixos/nixpkgs/nixos-26.11";

  outputs = {nixpkgs, ...}: let
    systems = ["x86_64-linux" "aarch64-linux"];
    forEachSystem = f:
      nixpkgs.lib.genAttrs systems (system: f nixpkgs.legacyPackages.${system});
  in {
    devShells = forEachSystem (pkgs: {
      default = pkgs.mkShell {
        buildInputs = [
          pkgs.clap
          pkgs.jack2
          pkgs.libsndfile
          pkgs.libx11
          pkgs.lilv
          pkgs.lv2
        ];

        # bear writes compile_commands.json for clangd
        packages = [
          pkgs.bear
          pkgs.clang-tools
          pkgs.gdb
          pkgs.valgrind
        ];

        # It only works with -O, which the debug build doesn't have
        hardeningDisable = ["fortify"];
      };
    });
  };
}
