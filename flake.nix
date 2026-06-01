{
  description = "DuckDB Substrait extension";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";

  outputs = { self, nixpkgs }:
    let
      systems = [ "x86_64-linux" "aarch64-linux" "x86_64-darwin" "aarch64-darwin" ];
      forAll = f: nixpkgs.lib.genAttrs systems (s: f nixpkgs.legacyPackages.${s});
    in {
      # Build the extension from source, submodules pinned by the repo.
      packages = forAll (pkgs: {
        default = pkgs.stdenv.mkDerivation {
          pname = "duckdb-substrait-extension";
          version = "1.2.2";

          src = pkgs.fetchFromGitHub {
            owner = "substrait-io";
            repo = "duckdb-substrait-extension";
            rev = "v1.2.2";
            fetchSubmodules = true;
            # First build prints the correct value; paste it here.
            hash = pkgs.lib.fakeHash;
          };

          nativeBuildInputs = with pkgs; [ cmake ninja python3 git ];

          # The Makefile drives CMake; Nix must not configure on its own.
          dontUseCmakeConfigure = true;

          # Use Ninja; keep vcpkg disabled by leaving VCPKG_TOOLCHAIN_PATH unset.
          makeFlags = [ "release" "GEN=ninja" ];

          installPhase = ''
            runHook preInstall
            mkdir -p $out/lib/duckdb $out/bin
            cp build/release/extension/substrait/substrait.duckdb_extension \
               $out/lib/duckdb/
            cp build/release/duckdb $out/bin/
            runHook postInstall
          '';

          meta = with pkgs.lib; {
            description = "Substrait producer/consumer extension for DuckDB";
            homepage = "https://github.com/substrait-io/duckdb-substrait-extension";
            license = licenses.mit;
            platforms = systems;
          };
        };
      });

      # Toolchain only; clone the repo, init submodules, run `make`.
      devShells = forAll (pkgs: {
        default = pkgs.mkShell {
          packages = with pkgs; [ cmake ninja gnumake gcc python3 git openssl ];
        };
      });
    };
}

