# Nix packaging for barec.
#
#   nix build        # result/bin/barec, linked against the store's libcurl and readline
#   nix run          # run it without installing
#   nix develop      # a shell where the plain `make` build works: NixOS has no
#                    # /usr/include, so the compiler needs the include and library
#                    # paths this shell exports (nix shell alone does not set them)
#
# The flake's nixosModules.default is the NixOS-first integration: import it
# and set programs.barec.enable. The overlay also exposes pkgs.barec for
# configurations that prefer to place the package themselves. The version is
# read from src/barec.h, the one place it lives (AGENTS.md); it is not
# repeated here.
{
  description = "barec: an agent for local models, one small C program";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";

  outputs = { self, nixpkgs }:
    let
      lib = nixpkgs.lib;
      systems = [ "x86_64-linux" "aarch64-linux" "x86_64-darwin" "aarch64-darwin" ];
      forAllSystems = f: lib.genAttrs systems (system: f nixpkgs.legacyPackages.${system});

      version =
        let
          lines = lib.splitString "\n" (builtins.readFile ./src/barec.h);
          define = builtins.head (builtins.filter (l: lib.hasPrefix "#define BAREC_VERSION " l) lines);
        in
        builtins.head (builtins.match ''#define BAREC_VERSION "([^"]+)".*'' define);

      mkBarec = pkgs: pkgs.stdenv.mkDerivation {
        pname = "barec";
        inherit version;
        src = ./.;
        # libcurl and readline are the only non-vendored dependencies; their
        # headers and libraries reach the compiler through the stdenv wrapper.
        buildInputs = [ pkgs.curl pkgs.readline ];
        # The Makefile installs to $(DESTDIR)$(PREFIX)/bin with an atomic
        # cp-then-rename, which works unchanged with PREFIX=$out.
        makeFlags = [ "PREFIX=$(out)" ];
        # `make check`: the source rules the compiler does not check (banned
        # calls, function and line length). The C tests need a pseudo-terminal
        # and a fake model server, so they stay in `make test`, not here.
        doCheck = true;
        meta = {
          description = "An agent for local models: one small C program that gives the model a shell";
          homepage = "https://github.com/alexradunet/barec";
          license = lib.licenses.mit;
          mainProgram = "barec";
        };
      };
    in
    {
      packages = forAllSystems (pkgs: {
        barec = mkBarec pkgs;
        default = mkBarec pkgs;
      });

      devShells = forAllSystems (pkgs: {
        # What the README asks for (a C compiler, GNU make, the libcurl and
        # readline headers), provided from the store instead of /usr/include.
        default = pkgs.mkShell {
          packages = [ pkgs.gcc pkgs.gnumake pkgs.curl pkgs.readline ];
        };
      });

      overlays.default = final: prev: {
        barec = mkBarec final;
      };

      # The NixOS-first integration: a configuration takes this flake as an
      # input and writes only
      #   imports = [ inputs.barec.nixosModules.default ];
      #   programs.barec.enable = true;
      # The module installs this flake's own package, so no overlay is
      # needed on the consuming side.
      nixosModules.default = { pkgs, lib, config, ... }:
        let
          cfg = config.programs.barec;
          wrapperArgs =
            lib.optional (cfg.memoryDir != null)
              "--set BAREC_MEMORY_DIR ${lib.escapeShellArg cfg.memoryDir}"
            ++ lib.optional (cfg.agentsFile != null)
              "--set BAREC_AGENTS_FILE ${lib.escapeShellArg cfg.agentsFile}";
          installedPackage =
            if wrapperArgs == [] then cfg.package
            else pkgs.runCommand "barec-wrapper"
              { nativeBuildInputs = [ pkgs.makeWrapper ]; inherit (cfg.package) meta; }
              ''
                mkdir -p $out/bin
                makeWrapper ${lib.getExe cfg.package} $out/bin/barec \
                  ${lib.concatStringsSep " " wrapperArgs}
              '';
        in
        {
          options.programs.barec = {
            enable = lib.mkEnableOption "barec, the minimal local-model agent";
            package = lib.mkOption {
              type = lib.types.package;
              default = self.packages.${pkgs.stdenv.hostPlatform.system}.barec;
              defaultText = lib.literalExpression
                "inputs.barec.packages.<system>.barec";
              description = "The barec package to install system-wide.";
            };
            memoryDir = lib.mkOption {
              type = lib.types.nullOr lib.types.path;
              default = null;
              example = lib.literalExpression ''"/myno/memory"'';
              description = "Absolute runtime path for Barec memory. Null keeps config_dir()/memory.";
            };
            agentsFile = lib.mkOption {
              type = lib.types.nullOr lib.types.path;
              default = null;
              example = lib.literalExpression ''"/myno/agents/AGENTS.md"'';
              description = "Absolute runtime path for global instructions. Null keeps config_dir()/AGENTS.md.";
            };
          };
          config = lib.mkIf cfg.enable {
            environment.systemPackages = [ installedPackage ];
          };
        };
    };
}
