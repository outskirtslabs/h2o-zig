{
  description = "dev env for h2o zig";
  inputs = {
    nixpkgs.url = "github:ramblurr/nixpkgs/channel/personal-unstable";
    devshell.url = "github:numtide/devshell";
    devenv.url = "github:ramblurr/nix-devenv";
    devenv.inputs.nixpkgs.follows = "nixpkgs";
    zig2nix.url = "github:Cloudef/zig2nix";
    zig2nix.inputs.nixpkgs.follows = "nixpkgs";
  };
  outputs =
    inputs@{
      self,
      devenv,
      devshell,
      zig2nix,
      ...
    }:
    devenv.lib.mkFlake ./. {
      inherit inputs;
      systems = [
        "x86_64-linux"
      ];
      nixpkgs.config.allowUnsupportedSystem = true;
      legacyPackages = pkgs: pkgs;
      withOverlays = [
        devshell.overlays.default
        devenv.overlays.default
      ];
      packages = rec {
        apple-sdk =
          pkgs:
          pkgs.stdenv.mkDerivation {
            name = "apple-sdk_15.2";
            src = pkgs.fetchzip {
              url = "https://github.com/joseluisq/macosx-sdks/releases/download/15.2/MacOSX15.2.sdk.tar.xz";
              hash = "sha256:0fgj0pvjclq2pfsq3f3wjj39906xyj6bsgx1da933wyc918p4zi3";
            };
            phases = [ "installPhase" ];
            installPhase = ''
              mkdir -p "$out"
              cp -r "$src"/* "$out"
              ls "$out"
            '';
          };
        libaegis =
          pkgs:
          pkgs.stdenv.mkDerivation {
            pname = "libaegis";
            version = "0.10.7";
            src = pkgs.fetchFromGitHub {
              owner = "aegis-aead";
              repo = "libaegis";
              rev = "0.10.7";
              hash = "sha256-eWLgYnYFgSzy8o55X88e4OEDfWh6JD0ECrexMdRclHE=";
            };
            nativeBuildInputs = [ pkgs.cmake ];
            cmakeFlags = [ "-DCMAKE_INSTALL_PREFIX=${placeholder "out"}" ];
          };
        h2o-zig = pkgs: pkgs.callPackage ./pkgs/h2o-zig.nix { inherit zig2nix; };
        default = h2o-zig;
      };
      devShell =
        pkgs:
        let
          zig = zig2nix.packages.${pkgs.system}.zig-0_17_1;
          zig2nixEnv = zig2nix.outputs.zig-env.${pkgs.system} { inherit zig; };
          apple-sdk = (self.packages.${pkgs.system}.apple-sdk);
          libaegis = (self.packages.${pkgs.system}.libaegis);
          # Libraries needed for h2o cmake build
          libs = [
            pkgs.zlib
            pkgs.openssl
            pkgs.brotli
            pkgs.liburing
            pkgs.zstd
            pkgs.libcap
            pkgs.libuv
            pkgs.wslay
            pkgs.bison
            pkgs.ruby
            libaegis
          ];
          # Get .dev output if available, otherwise main output (for pkgconfig)
          getDev = lib: if lib ? dev then lib.dev else lib;
        in
        pkgs.devshell.mkShell {
          imports = [
            devenv.capsules.base
            devenv.capsules.clojure
          ];
          # https://numtide.github.io/devshell
          commands = [
          ];
          packages = [
            # This is all we need for the zig build
            zig
            # zon2lock expects `zig fetch --save` to unpack into the zig-pkg
            # directory of its temporary directory (zig2nix
            # src/zig2nix/src/zon2lock.zig), so it must not see ZIG_LOCAL_PKG_DIR.
            (pkgs.writeShellScriptBin "zig2nix" ''
              unset ZIG_LOCAL_PKG_DIR
              exec ${zig2nixEnv.zig2nix}/bin/zig2nix "$@"
            '')
            pkgs.git

            # H2O build dependencies (cmake build system)
            pkgs.pkg-config
            pkgs.curl
            pkgs.cmake
            pkgs.ninja
            pkgs.makeWrapper
            (pkgs.perl5.withPackages (ps: [
              ps.IOSocketSSL
              ps.IOAsyncSSL
              ps.ListAllUtils
              ps.ListMoreUtils
              ps.TestTCP
              ps.NetDNS
              ps.PathTiny
              ps.ProtocolHTTP2
              ps.ScopeGuard
              ps.Plack
              ps.Starlet
              ps.JSON
              ps.TestException
              ps.TestRequires
            ]))
          ]
          # Add both main (libraries) and .dev (headers) outputs for CMake
          ++ libs
          ++ (map getDev libs);

          env = [
            {
              name = "APPLE_SDK_PATH";
              value = "${apple-sdk}";
            }
            # Zig keeps its build cache and unpacked dependencies in the project
            # by default, so every checkout would compile H2O and BoringSSL again.
            {
              name = "ZIG_LOCAL_CACHE_DIR";
              eval = "\${ZIG_LOCAL_CACHE_DIR:-\${XDG_CACHE_HOME:-$HOME/.cache}/zig}";
            }
            {
              name = "ZIG_LOCAL_PKG_DIR";
              eval = "\${ZIG_LOCAL_PKG_DIR:-\${XDG_CACHE_HOME:-$HOME/.cache}/zig/pkg}";
            }
            {
              name = "PKG_CONFIG_PATH";
              value = pkgs.lib.makeSearchPath "lib/pkgconfig" (map getDev libs);
            }
            {
              name = "CMAKE_PREFIX_PATH";
              value = "${libaegis}";
            }
            {
              name = "AEGIS_INCLUDE_DIR";
              value = "${libaegis}/include";
            }
          ];
        };
    };
}
