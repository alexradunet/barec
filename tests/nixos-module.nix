{ pkgs, lib, module }:
let
  evaluate = display: memoryDir: agentsFile: skillsDir:
    (lib.evalModules {
      modules = [
        { _module.args = { inherit pkgs lib; }; }
        module
        {
          options.environment.systemPackages = lib.mkOption {
            type = lib.types.listOf lib.types.package;
            default = [ ];
          };
          config.programs.barec = {
            enable = true;
            package = pkgs.hello;
            inherit display memoryDir agentsFile skillsDir;
          };
        }
      ];
    }).config;
  plain = evaluate null null null null;
  displayOnly = evaluate { theme = "dark"; colors = { reply = "35"; }; } null null null;
  memoryOnly = evaluate null "/tmp/barec-memory" null null;
  skillsOnly = evaluate null null null "/tmp/barec-skills";
  combined = evaluate { colors = { tool = "38;5;200"; }; }
    "/tmp/barec-memory" "/tmp/barec-agents/AGENTS.md" "/tmp/barec-skills";
  onlyPackage = config: builtins.head config.environment.systemPackages;
  displayPackage = onlyPackage displayOnly;
  combinedPackage = onlyPackage combined;
in
assert (onlyPackage plain).name == pkgs.hello.name;
assert displayPackage.name == "barec-wrapper";
assert (onlyPackage memoryOnly).name == "barec-wrapper";
assert (onlyPackage skillsOnly).name == "barec-wrapper";
pkgs.runCommand "barec-nixos-module-test" { } ''
  display_wrapper=${displayPackage}/bin/barec
  combined_wrapper=${combinedPackage}/bin/barec
  grep -q '^export BAREC_MEMORY_DIR=' "$combined_wrapper"
  grep -q '^export BAREC_DISPLAY_DEFAULTS=' "$combined_wrapper"
  grep -q "^export BAREC_AGENTS_FILE='/tmp/barec-agents/AGENTS.md'$" "$combined_wrapper"
  grep -q "^export BAREC_SKILLS_DIR='/tmp/barec-skills'$" "$combined_wrapper"
  display_json=$(awk -F"'" '/^export BAREC_DISPLAY_DEFAULTS=/{print $2}' "$display_wrapper")
  combined_json=$(awk -F"'" '/^export BAREC_DISPLAY_DEFAULTS=/{print $2}' "$combined_wrapper")
  test -n "$display_json"
  test -n "$combined_json"
  grep -q '"theme":"dark"' "$display_json"
  grep -q '"reply":"35"' "$display_json"
  grep -q '"theme":"auto"' "$combined_json"
  grep -q '"tool":"38;5;200"' "$combined_json"
  if grep -q BAREC_HOME "$combined_wrapper" || grep -q XDG_CONFIG_HOME "$combined_wrapper"; then
    echo "the display wrapper must not replace the user's config home" >&2
    exit 1
  fi
  touch "$out"
''
