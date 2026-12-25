# barec for Nix: pkgs.callPackage ./package.nix { }. Built from this folder, with every test run.
# It finds `bash` on the PATH of whoever starts it, like any other build.
{
  lib,
  stdenv,
  bash,
  curl,
  git,
  readline,
}:
let
  # The version lives in one place, src/barec.h.
  versionLine =
    lib.findFirst (lib.hasPrefix "#define BAREC_VERSION ") (throw "no BAREC_VERSION in src/barec.h")
      (lib.splitString "\n" (builtins.readFile ./src/barec.h));
in
stdenv.mkDerivation {
  pname = "barec";
  version = builtins.elemAt (lib.splitString "\"" versionLine) 1;

  src = lib.fileset.toSource {
    root = ./.;
    fileset = lib.fileset.unions [
      ./Makefile
      ./install.sh
      ./prompt.md
      ./src
      ./vendor
      ./skills
      ./tests
      ./fuzz
    ];
  };

  buildInputs = [
    curl
    readline
  ];

  enableParallelBuilding = true;
  makeFlags = [ "PREFIX=${placeholder "out"}" ];

  doCheck = true;
  nativeCheckInputs = [
    bash
    curl
    git
  ];
  checkTarget = "test";

  meta = {
    description = "An agent for any OpenAI-compatible model: one small C program that gives the model a shell";
    homepage = "https://github.com/alexradunet/barec";
    license = lib.licenses.mit;
    mainProgram = "barec";
    platforms = lib.platforms.unix;
  };
}
