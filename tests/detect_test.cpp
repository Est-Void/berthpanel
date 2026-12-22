// Detection reads fixture trees only; it never executes anything. Quick-accept
// must be honest, so each test asserts validate_recipe agrees with it.

#include "berth/detect.h"

#include <filesystem>
#include <string>

#include "berth/recipes.h"
#include "core/atomic.h"
#include "runner.h"
#include "test_env.h"
#include "util/fs.h"

using berth::DetectRequest;
using berth::Recipe;
using berth::Result;

namespace {

const char* kGoMod = "module example.com/someone/myapp\n\ngo 1.22\n";

DetectRequest request_for(const std::filesystem::path& dir) {
  return DetectRequest{.dir = dir,
                       .owner = "someone",
                       .name = "myapp",
                       .commit = "2b2192d4e153bd04f1d325b60fd880cf00d68b01"};
}

}
TEST(detect_go_module_produces_a_valid_draft) {
  const TempDir tmp;
  CHECK(berth::atomic_write(tmp.path() / "go.mod", kGoMod).is_ok());

  const auto draft = berth::detect_recipe(request_for(tmp.path()));
  CHECK(draft.is_ok());
  CHECK(draft.value().recipe.language == "go");
  CHECK(draft.value().recipe.tools == std::vector<std::string>{"go"});
  CHECK(draft.value().recipe.binary_name == "myapp");  // module path basename
  CHECK(draft.value().recipe.build_steps.size() == 1);
  CHECK(
      (draft.value().recipe.build_steps.front() ==
       std::vector<std::string>{"go", "build", "-o", "{project}/myapp", "."}));
  CHECK(draft.value().recipe.start_cmd.find("127.0.0.1") != std::string::npos);
  CHECK(draft.value().recipe.start_cmd.find("{port}") != std::string::npos);
  CHECK(berth::validate_recipe(draft.value().recipe).is_ok());
}

TEST(detect_go_module_without_a_module_line_falls_back_to_the_name) {
  const TempDir tmp;
  CHECK(berth::atomic_write(tmp.path() / "go.mod", "go 1.22\n").is_ok());
  const auto draft = berth::detect_recipe(request_for(tmp.path()));
  CHECK(draft.is_ok());
  CHECK(draft.value().recipe.binary_name == "myapp");
}

TEST(detect_go_draft_leaves_bind_undeclared_and_still_validates) {
  // start_cmd already spells loopback, so `bind` stays ""; guard for the
  // anti-wildcard invariant.
  const TempDir tmp;
  CHECK(berth::atomic_write(tmp.path() / "go.mod", kGoMod).is_ok());
  const auto draft = berth::detect_recipe(request_for(tmp.path()));
  CHECK(draft.is_ok());
  CHECK(draft.value().recipe.bind.empty());
  CHECK(berth::validate_recipe(draft.value().recipe).is_ok());
}

TEST(detect_bun_lockfile_picks_bun) {
  const TempDir tmp;
  CHECK(berth::atomic_write(
            tmp.path() / "package.json",
            R"({"name":"myapp","version":"0.0.0","scripts":{"start":"node ."}})")
            .is_ok());
  CHECK(berth::atomic_write(tmp.path() / "bun.lockb", "binary-lock").is_ok());

  const auto draft = berth::detect_recipe(request_for(tmp.path()));
  CHECK(draft.is_ok());
  CHECK(draft.value().recipe.language == "node");
  CHECK(draft.value().recipe.tools == std::vector<std::string>{"bun"});
  CHECK(draft.value().recipe.build_steps.size() ==
        1);  // install only, no build script
  CHECK(draft.value().recipe.binary_name ==
        "index.js");  // package.json default
  CHECK(draft.value().recipe.start_cmd.find("run start") != std::string::npos);
  CHECK(berth::validate_recipe(draft.value().recipe).is_ok());
}

TEST(detect_pnpm_lockfile_picks_pnpm) {
  const TempDir tmp;
  CHECK(berth::atomic_write(
            tmp.path() / "package.json",
            R"({"name":"myapp","version":"0.0.0","scripts":{"start":"node ."}})")
            .is_ok());
  CHECK(berth::atomic_write(tmp.path() / "pnpm-lock.yaml", "lock: v9").is_ok());
  const auto draft = berth::detect_recipe(request_for(tmp.path()));
  CHECK(draft.is_ok());
  CHECK(draft.value().recipe.tools == std::vector<std::string>{"pnpm"});
}

TEST(detect_refuses_a_node_package_without_a_start_script) {
  const TempDir tmp;
  CHECK(berth::atomic_write(tmp.path() / "package.json",
                            R"({"name":"myapp","main":"lib/index.js"})")
            .is_ok());
  CHECK(berth::atomic_write(tmp.path() / "bun.lockb", "binary-lock").is_ok());
  const auto draft = berth::detect_recipe(request_for(tmp.path()));
  CHECK(draft.is_err());
  CHECK(draft.error().ctx().find("no start script") != std::string::npos);
  CHECK(draft.error().ctx().find("manifest") != std::string::npos);
}

TEST(detect_node_start_script_drafts_loopback) {
  const TempDir tmp;
  CHECK(berth::atomic_write(
            tmp.path() / "package.json",
            R"({"name":"myapp","scripts":{"start":"node server.js"}})")
            .is_ok());
  CHECK(berth::atomic_write(tmp.path() / "bun.lockb", "binary-lock").is_ok());
  const auto draft = berth::detect_recipe(request_for(tmp.path()));
  CHECK(draft.is_ok());
  CHECK(draft.value().recipe.start_cmd.find("run start") != std::string::npos);
  CHECK(draft.value().recipe.start_cmd.find("127.0.0.1") != std::string::npos);
  CHECK(draft.value().recipe.start_cmd.find("{port}") != std::string::npos);
  CHECK(berth::validate_recipe(draft.value().recipe).is_ok());
}

TEST(detect_names_nested_project_markers_instead_of_no_stack) {
  const TempDir tmp;
  CHECK(berth::ensure_dir(tmp.path() / "server").is_ok());
  CHECK(berth::ensure_dir(tmp.path() / "web").is_ok());
  CHECK(berth::atomic_write(tmp.path() / "server" / "go.mod", kGoMod).is_ok());
  CHECK(berth::atomic_write(tmp.path() / "web" / "package.json",
                            R"({"name":"web"})")
            .is_ok());

  const auto draft = berth::detect_recipe(request_for(tmp.path()));
  CHECK(draft.is_err());
  CHECK(draft.error().ctx().find("server/go.mod") != std::string::npos);
  CHECK(draft.error().ctx().find("web/package.json") != std::string::npos);
  CHECK(draft.error().ctx().find("manifest") != std::string::npos);
  CHECK(draft.error().ctx().find("no supported stack") == std::string::npos);
}

TEST(detect_uses_package_json_scripts_and_main) {
  const TempDir tmp;
  CHECK(berth::atomic_write(
            tmp.path() / "package.json",
            R"({"name":"myapp","version":"0.0.0","main":"dist/server.js",)"
            R"("scripts":{"build":"tsc","start":"node dist/server.js"}})")
            .is_ok());
  const auto draft = berth::detect_recipe(request_for(tmp.path()));
  CHECK(draft.is_ok());
  CHECK(draft.value().recipe.build_steps.size() == 2);  // install + run build
  CHECK((draft.value().recipe.build_steps.back() ==
         std::vector<std::string>{"bun", "run", "build"}));
  CHECK(draft.value().recipe.binary_name == "dist/server.js");
  CHECK(draft.value().recipe.start_cmd.find("run start") != std::string::npos);
  CHECK(berth::validate_recipe(draft.value().recipe).is_ok());
}

TEST(detect_refuses_an_entry_point_that_leaves_the_work_dir) {
  const TempDir tmp;
  CHECK(berth::atomic_write(tmp.path() / "package.json",
                            R"({"name":"myapp","main":"../escape.js"})")
            .is_ok());
  CHECK(berth::detect_recipe(request_for(tmp.path())).is_err());
}

TEST(detect_python_requirements_produce_a_valid_venv_draft) {
  const TempDir tmp;
  CHECK(
      berth::atomic_write(tmp.path() / "requirements.txt", "flask\n").is_ok());

  const auto draft = berth::detect_recipe(request_for(tmp.path()));
  CHECK(draft.is_ok());
  CHECK(draft.value().recipe.language == "python");
  CHECK(draft.value().recipe.tools == std::vector<std::string>{"python3"});
  CHECK(draft.value().recipe.binary_name == "venv/bin/python");
  CHECK(draft.value().recipe.build_steps.size() == 2);
  // The pip step runs through the venv interpreter; the python → python3 tool
  // alias is what makes it validate (§8).
  CHECK(berth::validate_recipe(draft.value().recipe).is_ok());
  CHECK(draft.value().recipe.start_cmd.find("{self} {project}/main.py") !=
        std::string::npos);
}

TEST(detect_python_pyproject_without_requirements_installs_the_project) {
  const TempDir tmp;
  CHECK(berth::atomic_write(tmp.path() / "pyproject.toml", "[project]\n")
            .is_ok());
  const auto draft = berth::detect_recipe(request_for(tmp.path()));
  CHECK(draft.is_ok());
  CHECK(draft.value().recipe.build_steps.back().size() >= 4);
  CHECK(draft.value().recipe.build_steps.back().back() == "{project}");
  CHECK(berth::validate_recipe(draft.value().recipe).is_ok());
}

TEST(detect_python_name_strips_an_unquoted_trailing_comment) {
  const TempDir tmp;
  CHECK(berth::atomic_write(tmp.path() / "requirements.txt", "flask\n").is_ok());
  CHECK(berth::atomic_write(tmp.path() / "setup.py",
                            "from setuptools import setup\n"
                            "setup(\n"
                            "    name = myapp  # the app name\n"
                            ")\n")
            .is_ok());
  CHECK(berth::ensure_dir(tmp.path() / "myapp").is_ok());
  CHECK(berth::atomic_write(tmp.path() / "myapp" / "__main__.py", "").is_ok());

  const auto draft = berth::detect_recipe(request_for(tmp.path()));
  CHECK(draft.is_ok());
  // The comment must not leak into the env prefix: "myapp  # the app name"
  // would mint MYAPP___COMMENT_* instead of MYAPP_*.
  CHECK(draft.value().recipe.start_cmd.find("MYAPP_PORT={port}") !=
        std::string::npos);
  CHECK(draft.value().recipe.start_cmd.find("COMMENT") == std::string::npos);
}

TEST(detect_refuses_an_ambiguous_stack) {
  const TempDir tmp;
  CHECK(berth::atomic_write(tmp.path() / "go.mod", kGoMod).is_ok());
  CHECK(berth::atomic_write(tmp.path() / "package.json", "{}").is_ok());
  CHECK(
      berth::atomic_write(tmp.path() / "requirements.txt", "flask\n").is_ok());
  const auto draft = berth::detect_recipe(request_for(tmp.path()));
  CHECK(draft.is_err());
  // No silent family choice: the message names the markers to disambiguate.
  CHECK(draft.error().ctx().find("ambiguous stack") != std::string::npos);
  CHECK(draft.error().ctx().find("go.mod + package.json") != std::string::npos);
}

TEST(detect_ambiguity_picks_the_only_runnable_family) {
  const TempDir tmp;
  // SearXNG-shaped root: go.mod/package.json are devtools, Python is the app.
  CHECK(berth::atomic_write(tmp.path() / "go.mod", kGoMod).is_ok());
  CHECK(berth::atomic_write(tmp.path() / "package.json",
                            R"({"name":"devtools","scripts":{"clean":"rm -rf x"}})")
            .is_ok());
  CHECK(berth::atomic_write(tmp.path() / "requirements.txt", "flask\n").is_ok());
  CHECK(berth::atomic_write(
            tmp.path() / "setup.py",
            "from setuptools import setup\n"
            "setup(\n"
            "    name='searxng',\n"
            "    entry_points={'console_scripts': "
            "['searxng-run = searx.webapp:run']})\n")
            .is_ok());
  CHECK(berth::ensure_dir(tmp.path() / "searx").is_ok());
  CHECK(berth::atomic_write(tmp.path() / "searx" / "settings.yml",
                            "server:\n  secret_key: ultrasecretkey\n")
            .is_ok());

  const auto draft = berth::detect_recipe(request_for(tmp.path()));
  CHECK(draft.is_ok());
  CHECK(draft.value().recipe.language == "python");
  CHECK(draft.value().recipe.start_cmd.find("-m searx.webapp") !=
        std::string::npos);
  CHECK(draft.value().recipe.start_cmd.find("SEARXNG_PORT={port}") !=
        std::string::npos);
  CHECK(draft.value().recipe.secret_env ==
        std::vector<std::string>{"SEARXNG_SECRET"});
  CHECK(berth::validate_recipe(draft.value().recipe).is_ok());
  bool warned = false;
  for (const std::string& warning : draft.value().warnings) {
    if (warning.find("only python has a runnable entry point") !=
        std::string::npos) {
      warned = true;
    }
  }
  CHECK(warned);
}

TEST(detect_refuses_a_genuinely_runnable_ambiguity) {
  const TempDir tmp;
  CHECK(berth::atomic_write(tmp.path() / "go.mod", kGoMod).is_ok());
  CHECK(berth::atomic_write(tmp.path() / "main.go",
                            "package main\nfunc main() {}\n")
            .is_ok());
  CHECK(berth::atomic_write(
            tmp.path() / "package.json",
            R"({"name":"web","scripts":{"start":"node ."}})")
            .is_ok());
  const auto draft = berth::detect_recipe(request_for(tmp.path()));
  CHECK(draft.is_err());
  CHECK(draft.error().ctx().find("ambiguous stack") != std::string::npos);
  CHECK(draft.error().ctx().find("more than one has a runnable entry point") !=
        std::string::npos);
}

TEST(detect_refuses_an_npm_lockfile) {
  const TempDir tmp;
  CHECK(berth::atomic_write(tmp.path() / "package.json",
                            R"({"name":"myapp","version":"0.0.0"})")
            .is_ok());
  CHECK(berth::atomic_write(tmp.path() / "package-lock.json", "{}").is_ok());
  const auto draft = berth::detect_recipe(request_for(tmp.path()));
  CHECK(draft.is_err());
  // npm is not in the v1 toolchain; guessing a package manager is not ours.
  CHECK(draft.error().ctx().find("npm is not in the v1 toolchain") !=
        std::string::npos);
}

TEST(detect_prefetch_steps_download_without_executing) {
  const TempDir tmp;
  CHECK(berth::atomic_write(tmp.path() / "go.mod", kGoMod).is_ok());
  CHECK(berth::atomic_write(tmp.path() / "go.sum", "deps here\n").is_ok());
  const auto go = berth::detect_recipe(request_for(tmp.path()));
  CHECK(go.is_ok());
  CHECK((go.value().recipe.prefetch_steps.front() ==
         std::vector<std::string>{"go", "mod", "download"}));

  const TempDir tmp2;
  CHECK(berth::atomic_write(
            tmp2.path() / "package.json",
            R"({"name":"myapp","version":"0.0.0","scripts":{"start":"node ."}})")
            .is_ok());
  CHECK(berth::atomic_write(tmp2.path() / "bun.lockb", "binary-lock").is_ok());
  const auto bun = berth::detect_recipe(request_for(tmp2.path()));
  CHECK(bun.is_ok());
  // §6.5: the host downloads dependencies, it never runs their scripts.
  CHECK((bun.value().recipe.prefetch_steps.front() ==
         std::vector<std::string>{"bun", "install", "--ignore-scripts"}));
}

TEST(detect_a_dependency_free_go_module_gets_no_prefetch) {
  const TempDir tmp;
  CHECK(berth::atomic_write(tmp.path() / "go.mod", kGoMod).is_ok());
  // No go.sum: 'go mod download' would exit 1 with "no modules specified".
  const auto go = berth::detect_recipe(request_for(tmp.path()));
  CHECK(go.is_ok());
  CHECK(go.value().recipe.prefetch_steps.empty());
  CHECK(berth::validate_recipe(go.value().recipe).is_ok());
}

TEST(detect_cmd_exec_form_hints_loopback_flags) {
  const TempDir tmp;
  CHECK(berth::atomic_write(tmp.path() / "go.mod", kGoMod).is_ok());
  CHECK(berth::atomic_write(tmp.path() / "Dockerfile",
                            "FROM scratch\nCMD [\"/myapp\", \"-text\", \"hi\", "
                            "\"-addr\", \"127.0.0.1\"]\n")
            .is_ok());
  const auto draft = berth::detect_recipe(request_for(tmp.path()));
  CHECK(draft.is_ok());
  // argv[0] becomes {self}, {port} is appended for the deploy to substitute.
  CHECK(draft.value().recipe.start_cmd ==
        "{self} -text hi -addr 127.0.0.1 --port {port}");
  bool mentions_cmd = false;
  for (const std::string& warning : draft.value().warnings) {
    if (warning.find("Dockerfile CMD") != std::string::npos)
      mentions_cmd = true;
  }
  CHECK(mentions_cmd);
  CHECK(berth::validate_recipe(draft.value().recipe).is_ok());
}

TEST(detect_cmd_without_a_loopback_bind_falls_back_to_the_template) {
  const TempDir tmp;
  CHECK(berth::atomic_write(tmp.path() / "go.mod", kGoMod).is_ok());
  CHECK(
      berth::atomic_write(tmp.path() / "Dockerfile",
                          "FROM scratch\nCMD [\"/myapp\", \"-text\", \"hi\"]\n")
          .is_ok());
  const auto draft = berth::detect_recipe(request_for(tmp.path()));
  CHECK(draft.is_ok());
  CHECK(draft.value().recipe.start_cmd.find("{port}") != std::string::npos);
  CHECK(draft.value().recipe.start_cmd.find("127.0.0.1") != std::string::npos);
}

TEST(detect_cmd_shell_syntax_is_a_warning_not_a_draft) {
  const TempDir tmp;
  CHECK(berth::atomic_write(tmp.path() / "go.mod", kGoMod).is_ok());
  CHECK(berth::atomic_write(tmp.path() / "Dockerfile",
                            "FROM scratch\nCMD server -p $(cat port)\n")
            .is_ok());
  const auto draft = berth::detect_recipe(request_for(tmp.path()));
  CHECK(draft.is_ok());  // the draft survives; the hint is refused loudly
  CHECK(draft.value().recipe.start_cmd.find("{port}") != std::string::npos);
  bool mentions_shell = false;
  for (const std::string& warning : draft.value().warnings) {
    if (warning.find("shell syntax") != std::string::npos)
      mentions_shell = true;
  }
  CHECK(mentions_shell);
  CHECK(berth::validate_recipe(draft.value().recipe).is_ok());
}

TEST(detect_every_draft_carries_the_start_cmd_assumption_warning) {
  const TempDir tmp;
  CHECK(berth::atomic_write(tmp.path() / "go.mod", kGoMod).is_ok());
  const auto draft = berth::detect_recipe(request_for(tmp.path()));
  CHECK(draft.is_ok());
  bool assumption = false;
  for (const std::string& warning : draft.value().warnings) {
    if (warning.find("start_cmd is an assumption") != std::string::npos)
      assumption = true;
  }
  CHECK(assumption);
}

TEST(detect_dockerfile_expose_is_a_port_hint_only) {
  const TempDir tmp;
  CHECK(berth::atomic_write(tmp.path() / "go.mod", kGoMod).is_ok());
  CHECK(berth::atomic_write(
            tmp.path() / "Dockerfile",
            "FROM scratch\nEXPOSE 8080 9090\nENTRYPOINT [\"/myapp\"]\n")
            .is_ok());
  const auto draft = berth::detect_recipe(request_for(tmp.path()));
  CHECK(draft.is_ok());
  CHECK(draft.value().recipe.port == 8080);
}

TEST(detect_ignores_a_privileged_expose) {
  const TempDir tmp;
  CHECK(berth::atomic_write(tmp.path() / "go.mod", kGoMod).is_ok());
  CHECK(berth::atomic_write(tmp.path() / "Dockerfile", "EXPOSE 80\n").is_ok());
  const auto draft = berth::detect_recipe(request_for(tmp.path()));
  CHECK(draft.is_ok());
  CHECK(draft.value().recipe.port == 0);  // privileged ports are unreachable
}

TEST(detect_refuses_a_tree_without_a_supported_stack) {
  const TempDir tmp;
  CHECK(
      berth::atomic_write(tmp.path() / "README.md", "nothing here\n").is_ok());
  const auto draft = berth::detect_recipe(request_for(tmp.path()));
  CHECK(draft.is_err());
  CHECK(draft.error().ctx().find("no supported stack") != std::string::npos);
}

TEST(detect_validates_the_coordinates_before_looking_at_files) {
  const TempDir tmp;
  CHECK(berth::atomic_write(tmp.path() / "go.mod", kGoMod).is_ok());

  DetectRequest bad_sha = request_for(tmp.path());
  bad_sha.commit = "main";
  CHECK(berth::detect_recipe(bad_sha).is_err());

  DetectRequest bad_repo = request_for(tmp.path());
  bad_repo.name = "../escape";
  CHECK(berth::detect_recipe(bad_repo).is_err());

  DetectRequest missing_dir = request_for(tmp.path() / "no-such-dir");
  CHECK(berth::detect_recipe(missing_dir).is_err());
}
