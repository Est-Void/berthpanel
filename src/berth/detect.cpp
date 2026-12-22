#include "detect.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <system_error>

#include "../core/names.h"
#include "../util/ascii.h"
#include "../util/fs.h"
#include "../util/strutil.h"
#include "units.h"
#include "validate.h"

namespace berth {

namespace {

bool present(const std::filesystem::path& path) {
  std::error_code ec;
  const bool there = std::filesystem::exists(path, ec);
  return !ec && there;
}

Result<std::string> read_small(const std::filesystem::path& path) {
  if (!present(path))
    return std::string();
  Result<std::string> body = read_file(path);
  if (body.is_err())
    return std::move(body).error();
  // A marker file over 1 MiB is not a config: refuse rather than read it.
  if (body.value().size() > std::size_t{1024} * 1024) {
    return Error("detect: " + path.string() + " is larger than 1 MiB");
  }
  return body;
}

std::string binary_name_from_module(const std::string& module_path,
                                    const std::string& fallback) {
  std::string base = module_path;
  const std::size_t slash = base.rfind('/');
  if (slash != std::string::npos)
    base = base.substr(slash + 1);
  if (base.empty())
    return fallback;
  std::string clean;
  for (const char c : base) {
    if (is_unit_stem_char(c))
      clean += c;
  }
  return clean.empty() ? fallback : clean;
}

Result<std::string> go_module_name(const std::filesystem::path& dir) {
  Result<std::string> body = read_small(dir / "go.mod");
  if (body.is_err())
    return std::move(body).error();
  for (const std::string& line : split(body.value(), "\n")) {
    if (line.rfind("module ", 0) == 0) {
      return std::string(trim(std::string_view(line).substr(7)));
    }
  }
  return std::string();
}

// npm is not in the v1 toolchain, and a bun guess builds the wrong tree.
enum class NodeTool { kBun, kPnpm };

Result<NodeTool> node_tool_of(const std::filesystem::path& dir) {
  if (present(dir / "pnpm-lock.yaml"))
    return NodeTool::kPnpm;
  if (present(dir / "bun.lockb"))
    return NodeTool::kBun;
  if (present(dir / "package-lock.json")) {
    return Error(
        "detect: package-lock.json means npm, but npm is not in the v1 "
        "toolchain (bun/pnpm only); publish a pnpm or bun lockfile, or "
        "hand-write the recipe");
  }
  return NodeTool::kBun;  // untracked package.json defaults to bun
}

struct PackageJson {
  std::string main = "index.js";
  bool has_build_script = false;
  bool has_start_script = false;
};

Result<PackageJson> read_package_json(const std::filesystem::path& dir) {
  PackageJson pkg;
  Result<std::string> body = read_small(dir / "package.json");
  if (body.is_err())
    return std::move(body).error();
  if (body.value().empty())
    return pkg;  // absent
  nlohmann::json doc;
  try {
    doc = nlohmann::json::parse(body.value());
  } catch (const nlohmann::json::exception& e) {
    return Error("detect: package.json: " + std::string(e.what()));
  }
  if (!doc.is_object())
    return Error("detect: package.json is not an object");
  if (doc.contains("main") && doc["main"].is_string() &&
      !doc["main"].get<std::string>().empty()) {
    pkg.main = doc["main"].get<std::string>();
    // No "..": the entry must stay inside the work dir.
    if (pkg.main.find("..") != std::string::npos || pkg.main.front() == '/') {
      return Error(
          "detect: package.json main must be a relative path "
          "inside the project: " +
          pkg.main);
    }
  }
  if (doc.contains("scripts") && doc["scripts"].is_object()) {
    pkg.has_build_script = doc["scripts"].contains("build");
    pkg.has_start_script = doc["scripts"].contains("start");
  }
  return pkg;
}

bool node_has_start_script(const std::filesystem::path& dir) {
  const Result<PackageJson> pkg = read_package_json(dir);
  return pkg.is_ok() && pkg.value().has_start_script;
}

// EXPOSE is a hint only: the first well-formed port >= 1024 wins.
std::uint16_t dockerfile_port_hint(const std::filesystem::path& dir,
                                   std::vector<std::string>* warnings) {
  Result<std::string> body = read_small(dir / "Dockerfile");
  if (body.is_err() || body.value().empty())
    return 0;
  for (const std::string& raw : split(body.value(), "\n")) {
    std::string line(trim(raw));
    if (line.rfind("EXPOSE", 0) != 0)
      continue;
    for (const std::string& token : split(line, " ")) {
      if (token.empty() || token == "EXPOSE")
        continue;
      if (token.find_first_not_of("0123456789") != std::string::npos)
        continue;
      const long parsed = std::strtol(token.c_str(), nullptr, 10);
      if (parsed >= 1024 && parsed <= 65535) {
        warnings->push_back("Dockerfile EXPOSE " + std::to_string(parsed) +
                            " — the draft deploys on this port unless "
                            "another one is forced");
        return static_cast<std::uint16_t>(parsed);
      }
      break;  // first numeric token decided; ignore the rest of the line
    }
  }
  return 0;
}

// A shell-metacharacter token is not a safe argv word: refuse, never re-quote.
bool has_shell_metachar(const std::string& token) {
  return token.find_first_of(";|&><$`\"'\\\t\n\r") != std::string::npos ||
         token.find(' ') != std::string::npos;
}

// Exec form first, then shell form when it parses into plain argv words.
Result<std::vector<std::string>> dockerfile_cmd_hint(
    const std::filesystem::path& dir) {
  Result<std::string> body = read_small(dir / "Dockerfile");
  if (body.is_err() || body.value().empty())
    return std::vector<std::string>();
  for (const std::string& raw : split(body.value(), "\n")) {
    std::string line(trim(raw));
    if (line.rfind("CMD", 0) != 0)
      continue;
    std::string rest(trim(std::string_view(line).substr(3)));
    if (rest.empty())
      continue;
    if (rest.front() == '[') {
      nlohmann::json doc;
      try {
        doc = nlohmann::json::parse(rest);
      } catch (const nlohmann::json::exception&) {
        return Error("detect: Dockerfile CMD is a malformed JSON array");
      }
      if (!doc.is_array() || doc.empty() ||
          !std::all_of(doc.begin(), doc.end(), [](const nlohmann::json& item) {
            return item.is_string();
          })) {
        return Error(
            "detect: Dockerfile CMD exec form must be a non-empty array of "
            "strings");
      }
      std::vector<std::string> argv;
      for (const auto& item : doc) {
        argv.push_back(item.get<std::string>());
      }
      return argv;
    }
    if (rest.find_first_of(";|&><$`\"'\\") != std::string::npos) {
      return Error(
          "detect: Dockerfile CMD uses shell syntax; write the "
          "start command into the recipe by hand");
    }
    std::vector<std::string> argv;
    for (const std::string& token : split(rest, " ")) {
      if (!token.empty())
        argv.push_back(token);
    }
    if (argv.empty())
      continue;
    return argv;
  }
  return std::vector<std::string>();
}

// A hint may only supply flags while the draft still binds loopback.
bool binds_loopback(const std::string& start_cmd) {
  if (start_cmd.find("0.0.0.0") != std::string::npos ||
      start_cmd.find("::") != std::string::npos ||
      start_cmd.find(" :") != std::string::npos) {
    return false;
  }
  return start_cmd.find("127.0.0.1") != std::string::npos ||
         start_cmd.find("localhost") != std::string::npos;
}

std::string python_entry_script(const std::filesystem::path& dir) {
  if (present(dir / "main.py"))
    return "main.py";
  if (present(dir / "app.py"))
    return "app.py";
  if (present(dir / "wsgi.py"))
    return "wsgi.py";
  return "main.py";  // the default the wizard tells the user to check
}

bool go_has_root_source(const std::filesystem::path& dir) {
  std::error_code ec;
  std::filesystem::directory_iterator it(dir, ec);
  const std::filesystem::directory_iterator end;
  for (; !ec && it != end; it.increment(ec)) {
    std::error_code file_ec;
    if (it->is_regular_file(file_ec) && !file_ec &&
        it->path().extension() == ".go") {
      return true;
    }
  }
  return false;
}

std::string quoted_value_after(const std::string& line,
                               const std::size_t equal) {
  if (equal == std::string::npos || equal + 1 >= line.size()) {
    return {};
  }
  std::string value(trim(std::string_view(line).substr(equal + 1)));
  if (!value.empty() && (value.front() == '\'' || value.front() == '"')) {
    const char quote = value.front();
    value.erase(0, 1);
    const std::size_t close = value.find(quote);
    if (close != std::string::npos) {
      value.resize(close);
    }
    return value;
  }
  const std::size_t cut = value.find_first_of(",)]");
  if (cut != std::string::npos) {
    value.resize(cut);
  }
  // An unquoted `#` preceded by whitespace starts a trailing comment;
  // inside a token ("C#") it does not.
  const std::size_t hash = value.find(" #");
  if (hash != std::string::npos) {
    value.resize(hash);
  } else if (!value.empty() && value.front() == '#') {
    value.clear();
  }
  return std::string(trim(value));
}

std::string python_project_name(const std::filesystem::path& dir) {
  const Result<std::string> setup = read_small(dir / "setup.py");
  if (setup.is_ok() && !setup.value().empty()) {
    for (const std::string& raw : split(setup.value(), "\n")) {
      const std::string line(trim(raw));
      if (line.rfind("name", 0) != 0) {
        continue;
      }
      const std::size_t equal = line.find('=');
      if (equal == std::string::npos) {
        continue;
      }
      const std::string value = quoted_value_after(line, equal);
      if (!value.empty()) {
        return value;
      }
    }
  }
  const Result<std::string> pyproject = read_small(dir / "pyproject.toml");
  if (pyproject.is_ok() && !pyproject.value().empty()) {
    bool in_project = false;
    for (const std::string& raw : split(pyproject.value(), "\n")) {
      const std::string line(trim(raw));
      if (line == "[project]") {
        in_project = true;
        continue;
      }
      if (in_project && !line.empty() && line.front() == '[') {
        break;
      }
      if (!in_project || line.rfind("name", 0) != 0) {
        continue;
      }
      const std::size_t equal = line.find('=');
      const std::string value = quoted_value_after(line, equal);
      if (!value.empty()) {
        return value;
      }
    }
  }
  return {};
}

std::string python_module_entry(const std::filesystem::path& dir) {
  const Result<std::string> setup = read_small(dir / "setup.py");
  if (setup.is_ok() && !setup.value().empty()) {
    const std::size_t scripts = setup.value().find("console_scripts");
    if (scripts != std::string::npos) {
      const std::size_t equal = setup.value().find('=', scripts);
      if (equal != std::string::npos) {
        const std::size_t colon = setup.value().find(':', equal);
        if (colon != std::string::npos) {
          const std::string raw =
              setup.value().substr(equal, colon - equal);
          std::string module = quoted_value_after(raw, 0);
          module = std::string(trim(std::string_view(module)));
          if (!module.empty() &&
              all_chars(module, [](const char c) {
                return is_alnum(c) || c == '_' || c == '.';
              })) {
            return module;
          }
        }
      }
    }
  }
  const Result<std::string> pyproject = read_small(dir / "pyproject.toml");
  if (pyproject.is_ok() && !pyproject.value().empty()) {
    bool in_scripts = false;
    for (const std::string& raw : split(pyproject.value(), "\n")) {
      const std::string line(trim(raw));
      if (line == "[project.scripts]" || line == "[tool.poetry.scripts]") {
        in_scripts = true;
        continue;
      }
      if (in_scripts && !line.empty() && line.front() == '[') {
        break;
      }
      if (!in_scripts) {
        continue;
      }
      const std::size_t equal = line.find('=');
      if (equal == std::string::npos) {
        continue;
      }
      const std::string value = quoted_value_after(line, equal);
      const std::size_t colon = value.find(':');
      if (colon == std::string::npos) {
        continue;
      }
      std::string module(trim(std::string_view(value).substr(0, colon)));
      if (!module.empty() && all_chars(module, [](const char c) {
            return is_alnum(c) || c == '_' || c == '.';
          })) {
        return module;
      }
    }
  }
  std::error_code ec;
  std::filesystem::directory_iterator it(dir, ec);
  const std::filesystem::directory_iterator end;
  for (; !ec && it != end; it.increment(ec)) {
    std::error_code dir_ec;
    if (!it->is_directory(dir_ec) || dir_ec) {
      continue;
    }
    if (present(it->path() / "__main__.py")) {
      const std::string name = it->path().filename().string();
      if (all_chars(name, [](const char c) {
            return is_alnum(c) || c == '_';
          })) {
        return name;
      }
    }
  }
  return {};
}

bool python_has_runnable_entry(const std::filesystem::path& dir) {
  if (present(dir / "main.py") || present(dir / "app.py") ||
      present(dir / "wsgi.py")) {
    return true;
  }
  return !python_module_entry(dir).empty();
}

std::string env_prefix_from_project(const std::string& project) {
  std::string prefix;
  for (const char c : project) {
    if (is_alnum(c)) {
      prefix += is_lower_alpha(c) ? static_cast<char>(c - 'a' + 'A') : c;
    } else {
      prefix += '_';
    }
  }
  if (prefix.empty() || !is_env_key_first(prefix.front())) {
    return {};
  }
  return prefix;
}

std::string detected_from(const DetectRequest& request) {
  return request.owner + "/" + request.name;
}

Result<void> detect_go_stack(const DetectRequest& request,
                             const std::filesystem::path& dir, Recipe& r,
                             std::vector<std::string>& warnings) {
  Result<std::string> module = go_module_name(dir);
  if (module.is_err())
    return std::move(module).error();
  const std::string binary = binary_name_from_module(module.value(), request.name);
  r.language = "go";
  r.tools = {"go"};
  r.build_steps = {{"go", "build", "-o", "{project}/" + binary, "."}};
  // `go mod download` exits 1 without a go.sum: prefetch only with deps.
  if (present(dir / "go.sum")) {
    r.prefetch_steps = {{"go", "mod", "download"}};
  } else {
    warnings.push_back(
        "no go.sum: the module builds with the standard library only, so "
        "the draft adds no prefetch step");
  }
  r.binary_name = binary;
  const Result<std::vector<std::string>> cmd = dockerfile_cmd_hint(dir);
  if (cmd.is_err())
    warnings.push_back(cmd.error().ctx());
  std::string start = "{self} --addr 127.0.0.1 --port {port}";
  if (cmd.is_ok() && cmd.value().size() >= 2) {
    std::string hinted = "{self}";
    bool usable = true;
    for (std::size_t i = 1; i < cmd.value().size(); ++i) {
      if (has_shell_metachar(cmd.value()[i])) {
        usable = false;
        break;
      }
      hinted += " " + cmd.value()[i];
    }
    if (usable && binds_loopback(hinted)) {
      if (hinted.find("{port}") == std::string::npos)
        hinted += " --port {port}";
      start = hinted;
      warnings.push_back(
          "start_cmd flags taken from Dockerfile CMD — verify they match the "
          "app");
    } else if (usable) {
      warnings.push_back(
          "Dockerfile CMD does not bind loopback; using the default template "
          "— the app may need its bind flag edited");
    }
  }
  r.start_cmd = start;
  r.description = "Detected Go app from " + detected_from(request);
  return {};
}

Result<void> detect_node_stack(const DetectRequest& request,
                               const std::filesystem::path& dir, Recipe& r) {
  Result<NodeTool> tool = node_tool_of(dir);
  if (tool.is_err())
    return std::move(tool).error();
  Result<PackageJson> pkg = read_package_json(dir);
  if (pkg.is_err())
    return std::move(pkg).error();
  // No start script means a library or plugin: `runner {main}` is a guess at a
  // server entry point and would produce a deployable but broken recipe.
  if (!pkg.value().has_start_script) {
    return Error("detect: " + detected_from(request) +
                 ": package.json has no start script; a library or plugin is "
                 "not a runnable server. Write a manifest (see __check-manifest) "
                 "or add a start script upstream.");
  }
  const std::string runner = tool.value() == NodeTool::kPnpm ? "pnpm" : "bun";
  r.language = "node";
  r.tools = {runner};
  std::vector<std::vector<std::string>> build = {{runner, "install"}};
  if (pkg.value().has_build_script)
    build.push_back({runner, "run", "build"});
  r.build_steps = std::move(build);
  // §6.5 on the host: prefetch downloads, never executes.
  r.prefetch_steps = {{runner, "install", "--ignore-scripts"}};
  r.binary_name = pkg.value().main;
  r.start_cmd = runner + " run start --addr 127.0.0.1 --port {port}";
  r.description = "Detected Node app from " + detected_from(request);
  return {};
}

Result<void> detect_python_stack(const DetectRequest& request,
                                 const std::filesystem::path& dir, Recipe& r,
                                 std::vector<std::string>& warnings) {
  r.language = "python";
  r.tools = {"python3"};
  r.binary_name = "venv/bin/python";
  std::vector<std::vector<std::string>> build = {
      {"python3", "-m", "venv", "{project}/venv"}};
  if (present(dir / "requirements.txt")) {
    build.push_back({"{project}/venv/bin/python", "-m", "pip", "install", "-r",
                     "{project}/requirements.txt"});
  } else {
    build.push_back(
        {"{project}/venv/bin/python", "-m", "pip", "install", "{project}"});
  }
  r.build_steps = std::move(build);
  const std::string module = python_module_entry(dir);
  if (!module.empty()) {
    std::string start = "env PORT={port} HOST=127.0.0.1";
    const std::string project = python_project_name(dir);
    const std::string prefix = env_prefix_from_project(project);
    if (!prefix.empty()) {
      start += " " + prefix + "_PORT={port} " + prefix +
               "_BIND_ADDRESS=127.0.0.1 " + prefix + "_HOST=127.0.0.1";
    }
    start += " {self} -m " + module;
    r.start_cmd = std::move(start);
    const std::string package = module.substr(0, module.find('.'));
    if (!prefix.empty() && !package.empty()) {
      const Result<std::string> settings =
          read_small(dir / package / "settings.yml");
      const Result<std::string> defaults =
          read_small(dir / package / "settings_defaults.py");
      const bool known_default =
          (settings.is_ok() &&
           settings.value().find("ultrasecretkey") != std::string::npos) ||
          (defaults.is_ok() &&
           defaults.value().find("ultrasecretkey") != std::string::npos);
      if (known_default) {
        r.secret_env.push_back(prefix + "_SECRET");
        warnings.push_back(prefix +
                           "_SECRET is generated at deploy time because the "
                           "app rejects its built-in default");
      }
    }
    warnings.push_back(
        "python entry point from setup/pyproject: start_cmd runs -m " + module +
        " with PORT/HOST env; verify the app reads them");
  } else {
    r.start_cmd = "{self} {project}/" + python_entry_script(dir) +
                  " --addr 127.0.0.1 --port {port}";
    warnings.push_back(
        "no python entry point found; start_cmd assumes " +
        python_entry_script(dir) + " — verify it");
  }
  warnings.push_back(
      "python dependencies install inside the sandbox; offline builds need a "
      "prefetch step, which this draft does not add yet");
  r.description = "Detected Python app from " + detected_from(request);
  return {};
}

// A monorepo root often has no marker; naming its nested projects is the
// difference between "no supported stack" and "look over there, by hand".
std::vector<std::string> nested_markers(const std::filesystem::path& dir) {
  const std::vector<std::string> markers = {"go.mod", "package.json",
                                            "pyproject.toml",
                                            "requirements.txt"};
  const std::vector<std::string> skip = {
      ".git", "node_modules", "vendor", "target",
      "dist", "build",        ".venv",  "venv"};
  std::vector<std::string> found;
  std::error_code ec;
  std::filesystem::directory_iterator it(dir, ec);
  if (ec)
    return found;
  for (const std::filesystem::directory_entry& entry : it) {
    std::error_code entry_ec;
    if (!entry.is_directory(entry_ec) || entry_ec)
      continue;
    const std::string name = entry.path().filename().string();
    if (std::find(skip.begin(), skip.end(), name) != skip.end())
      continue;
    for (const std::string& marker : markers) {
      if (present(entry.path() / marker)) {
        std::string nested = name;
        nested += '/';
        nested += marker;
        found.push_back(std::move(nested));
      }
    }
  }
  std::sort(found.begin(), found.end());
  return found;
}

// Heal tools coverage first: a failure after this is a bug here.
void heal_tools(Recipe& r) {
  for (const std::vector<std::vector<std::string>>* steps :
       {&r.build_steps, &r.prefetch_steps}) {
    for (const std::vector<std::string>& step : *steps) {
      for (const std::string& needed : tools_required_by(step)) {
        if (std::find(r.tools.begin(), r.tools.end(), needed) == r.tools.end())
          r.tools.push_back(needed);
      }
    }
  }
}

}
Result<RecipeDraft> detect_recipe(const DetectRequest& request) {
  const Result<void> coords =
      validate_owner_repo(request.owner + "/" + request.name);
  if (coords.is_err())
    return std::move(coords).error();
  const Result<void> sha = validate_commit_sha(request.commit);
  if (sha.is_err())
    return std::move(sha).error();

  std::error_code ec;
  if (!std::filesystem::is_directory(request.dir, ec) || ec) {
    return Error("detect: not a directory: " + request.dir.string());
  }
  const std::filesystem::path dir = request.dir;

  // One stack family per draft: two would mean the heuristic silently picks.
  bool go_stack = present(dir / "go.mod");
  bool node_stack = present(dir / "package.json");
  bool python_stack =
      present(dir / "pyproject.toml") || present(dir / "requirements.txt");
  int families =
      (go_stack ? 1 : 0) + (node_stack ? 1 : 0) + (python_stack ? 1 : 0);
  if (families == 0) {
    const std::vector<std::string> nested = nested_markers(dir);
    if (!nested.empty()) {
      std::string listed;
      const std::size_t shown = std::min<std::size_t>(nested.size(), 8);
      for (std::size_t i = 0; i < shown; ++i) {
        if (i != 0)
          listed += ", ";
        listed += nested[i];
      }
      if (nested.size() > shown)
        listed += ", …";
      return Error(
          "detect: no stack marker at the repository root; found " + listed +
          ". Nested projects are not auto-deployed — write a manifest (see "
          "__check-manifest) and add it with __recipe-add.");
    }
    return Error("detect: no supported stack in " + dir.string() +
                 " (looked for go.mod, package.json, pyproject.toml, "
                 "requirements.txt)");
  }
  std::string ambiguity_note;
  if (families > 1) {
    const bool go_runnable = go_stack && go_has_root_source(dir);
    const bool node_runnable = node_stack && node_has_start_script(dir);
    const bool python_runnable = python_stack && python_has_runnable_entry(dir);
    const int runnable =
        (go_runnable ? 1 : 0) + (node_runnable ? 1 : 0) +
        (python_runnable ? 1 : 0);
    if (runnable == 1) {
      std::vector<std::string> ignored;
      if (go_stack && !go_runnable) {
        go_stack = false;
        ignored.push_back("go.mod");
      }
      if (node_stack && !node_runnable) {
        node_stack = false;
        ignored.push_back("package.json");
      }
      if (python_stack && !python_runnable) {
        ignored.push_back("pyproject.toml/requirements.txt");
      }
      const char* chosen = go_stack ? "go" : (node_stack ? "node" : "python");
      ambiguity_note = "root also has " + join(ignored, ", ") +
                       ", but only " + chosen +
                       " has a runnable entry point; the draft uses " + chosen;
    } else {
      std::vector<std::string> markers;
      if (go_stack)
        markers.push_back("go.mod");
      if (node_stack)
        markers.push_back("package.json");
      if (python_stack)
        markers.push_back("pyproject.toml/requirements.txt");
      const std::string why =
          runnable == 0
              ? "none of them has a runnable entry point"
              : "more than one has a runnable entry point";
      return Error(
          "detect: ambiguous stack: " + join(markers, " + ") + " in " +
          dir.string() + "; " + why +
          ". berthpanel does not guess — write a manifest (see "
          "__check-manifest) and add it with __recipe-add.");
    }
  }

  RecipeDraft draft;
  Recipe& r = draft.recipe;
  std::vector<std::string>& warnings = draft.warnings;
  if (!ambiguity_note.empty()) {
    warnings.push_back(ambiguity_note);
  }
  r.owner = request.owner;
  r.name = request.name;
  r.service_name = force_unit_prefix(request.name);
  r.commit = request.commit;
  r.display_name = request.name;
  r.health_path = "/";
  r.port = dockerfile_port_hint(dir, &warnings);
  r.res = ResourceLimits{.memory_max = "512M", .tasks_max = 300};

  Result<void> stacked;
  if (go_stack)
    stacked = detect_go_stack(request, dir, r, warnings);
  else if (node_stack)
    stacked = detect_node_stack(request, dir, r);
  else
    stacked = detect_python_stack(request, dir, r, warnings);
  if (stacked.is_err())
    return std::move(stacked).error();
  warnings.push_back(
      "start_cmd is an assumption — verify the app's real flags before "
      "deploying");

  heal_tools(r);
  Result<void> valid = validate_recipe(r);
  if (valid.is_err()) {
    return Error("detect: internal error, the draft failed validation: " +
                 valid.error().ctx());
  }
  return draft;
}

}
