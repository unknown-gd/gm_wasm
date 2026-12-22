{
  description = "Native WebAssembly modules for Garry's Mod servers and clients";
  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";

  outputs =
    { nixpkgs, ... }:
    let
      system = "x86_64-linux";
      pkgs = nixpkgs.legacyPackages.${system};
      module =
        toolchain: target: suffix:
        toolchain.stdenv.mkDerivation {
          pname = "gmsv_wasm-${target}";
          version = "0.1.0";

          src = pkgs.lib.fileset.toSource {
            root = ./.;
            fileset = pkgs.lib.fileset.unions [
              ./CMakeLists.txt
              ./src
            ];
          };

          nativeBuildInputs = [
            pkgs.cmake
            pkgs.ninja
          ];
          cmakeFlags = [ "-DGM_WASM_TARGET=${target}" ];

          wamrSource = pkgs.fetchurl {
            name = "wamr-0fa421193212b3fb45c7f59ec53662cc2851fcc7.tar.gz";
            url = "https://codeload.github.com/bytecodealliance/wasm-micro-runtime/tar.gz/0fa421193212b3fb45c7f59ec53662cc2851fcc7";
            sha256 = "b88e781ec4b27fc568de0f758a87dd1be13e8b275efaa32bcf9d5046493dc9e7";
          };

          simdeSource = pkgs.fetchurl {
            name = "simde-0.8.2.tar.gz";
            url = "https://codeload.github.com/simd-everywhere/simde/tar.gz/refs/tags/v0.8.2";
            sha256 = "ed2a3268658f2f2a9b5367628a85ccd4cf9516460ed8604eed369653d49b25fb";
          };

          jsonSource = pkgs.fetchurl {
            name = "nlohmann-json-3.12.0.tar.gz";
            url = "https://codeload.github.com/nlohmann/json/tar.gz/refs/tags/v3.12.0";
            sha256 = "4b92eb0c06d10683f7447ce9406cb97cd4b453be18d7279320f7b2f025c10187";
          };

          preConfigure = ''
            mkdir wamr json simde

            tar xzf "$wamrSource" -C wamr --strip-components=1
            tar xzf "$simdeSource" -C simde --strip-components=1
            tar xzf "$jsonSource" -C json --strip-components=1

            cmakeFlagsArray+=(
              "-DFETCHCONTENT_SOURCE_DIR_WAMR=$PWD/wamr"
              "-DFETCHCONTENT_SOURCE_DIR_JSON=$PWD/json"
              "-DFETCHCONTENT_SOURCE_DIR_SIMDE=$PWD/simde"
            )
          '';

          installPhase = ''
            runHook preInstall
            install -Dm755 -t "$out/lib" gmsv_wasm_${suffix}.dll gmcl_wasm_${suffix}.dll
            runHook postInstall
          '';
        };

      # AOT compiler for trusted `.aot` modules, built from the runtime's pinned WAMR (the AOT
      # code hard-codes exec_env offsets and the format version) with patches/wamrc-host.patch:
      # terminate checks without shared memory, and exported memory may grow from the host.
      wamrc = pkgs.wamrc.overrideAttrs (old: {
        version = "2.4.6-gm_wasm";
        src = pkgs.fetchzip {
          name = "wamr-0fa421193212b3fb45c7f59ec53662cc2851fcc7";
          url = "https://codeload.github.com/bytecodealliance/wasm-micro-runtime/tar.gz/0fa421193212b3fb45c7f59ec53662cc2851fcc7";
          extension = "tar.gz";
          hash = "sha256-Lsa7P8QQVWB08UFIidPIsmaXZOtnDxE3C2MzW73Rwtg=";
        };
        patches = (old.patches or [ ]) ++ [ ./patches/wamrc-host.patch ];
      });

      linux64 = module pkgs "linux64" "linux64";
      linux32 = module pkgs.pkgsi686Linux "linux32" "linux";
    in
    {
      packages.${system} = {
        inherit linux64 linux32 wamrc;
        default = pkgs.symlinkJoin {
          name = "gmsv_wasm";
          paths = [
            linux32
            linux64
          ];
        };
      };

      devShells.${system}.default = pkgs.mkShell {
        packages = with pkgs; [
          cmake
          ninja
          clang-tools
        ];
      };
    };
}
