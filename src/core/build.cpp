module;
#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <expected>
#include <filesystem>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include <fcntl.h>
#include <unistd.h>

module truss;
import :api;
import :impl;

namespace truss {
namespace {

using detail::NinjaWriter;

constexpr std::array<std::string_view, 7> kPlatformExts {
    ".exe", ".a", ".lib", ".so", ".dll", ".dylib", ".obj",
};

bool ends_with_any(std::string_view s, const auto& exts) {
    return std::ranges::any_of(exts, [&](std::string_view e) { return s.ends_with(e); });
}

/* Flags, defines and dirs land in ninja edge variables (executed by samurai
 * through /bin/sh -c): a control character — above all a newline — would end
 * the binding and let the rest inject manifest statements. */
bool no_control_chars(std::string_view s) {
    return std::ranges::none_of(s, [](unsigned char c) { return c < 0x20 || c == 0x7f; });
}

bool path_is_safe(std::string_view s) {
    return detail::path_is_safe(s);
}

bool path_is_safe(const std::string& s) {
    return detail::path_is_safe(std::string_view(s));
}

bool path_is_safe(const std::filesystem::path& p) {
    return detail::path_is_safe(p);
}

std::string_view kind_name(TargetKind k) {
    switch (k) {
    case TargetKind::Executable: return "Executable";
    case TargetKind::StaticLibrary: return "StaticLibrary";
    case TargetKind::SharedLibrary: return "SharedLibrary";
    case TargetKind::Interface: return "Interface";
    case TargetKind::ImportedLibrary: return "ImportedLibrary";
    case TargetKind::CustomCommand: return "CustomCommand";
    }
    return "Unknown";
}

Result<std::vector<std::string>> finalize_sources(
    const Target& t,
    std::vector<std::string> files,
    const std::vector<std::filesystem::path>& globbed) {
    const auto screen = [&](const std::string& f) -> Result<void> {
        /* source paths become compile-edge inputs and depfile entries: hold
         * them to the same bar as every other manifest path (a filename
         * planted in the source tree must not reach the shell) */
        if (!path_is_safe(std::string_view(f)))
            return std::unexpected(Error {
                Error::Kind::Config,
                "source file '" + f + "' for target '" + t.name() +
                    "' contains unsupported characters (it lands in a ninja "
                    "command line executed through the shell)",
                std::filesystem::path(f),
            });
        return {};
    };
    for (const auto& f : globbed)
        files.push_back(f.generic_string());

    for (const auto& removed : t.removed_sources()) {
        if (std::erase(files, removed) == 0)
            log::warn("target '" + t.name() + "': remove_source('" + removed + "') did not match any source file");
    }
    std::erase_if(files, [](const std::string& f) { return f.empty(); });
    std::ranges::sort(files);
    files.erase(std::ranges::unique(files).begin(), files.end());
    for (const auto& f : files)
        if (auto r = screen(f); !r)
            return std::unexpected(r.error());
    return files;
}

Result<void> validate(const std::vector<std::unique_ptr<Target>>& targets) {
    for (const auto& t : targets) {
        const std::string& name = t->name();
        if (const auto& err = t->deferred_error(); err) {
            Error e = *err;
            e.message = "target '" + name + "': depends_on()/merge() was given a failed result:\n" + e.message;
            return std::unexpected(std::move(e));
        }
        if (name.empty())
            return std::unexpected(Error {Error::Kind::Config, "target with an empty name"});
        if (name.find_first_of("/\\") != std::string::npos || name == "." || name == "..")
            return std::unexpected(Error {
                Error::Kind::Config,
                "target name '" + name + "' must be a bare name, not a path, e.g:\n"
                "  correct:   proj.add_executable(\"app\")\n"
                "  incorrect: proj.add_executable(\"./bin/app\")",
            });
        if (ends_with_any(name, kPlatformExts))
            return std::unexpected(Error {
                Error::Kind::Config,
                "target name '" + name + "' must not carry a platform extension; truss adds it automatically",
            });
        if (!path_is_safe(std::filesystem::path(name)))
            return std::unexpected(Error {Error::Kind::Config, "target name '" + name + "' contains unsupported characters"});

        /* output_name(): the artifact basename follows the same rules as a
         * target name (bare, no platform extension: truss adds it) */
        if (!t->output_name().empty()) {
            const std::string& out = t->output_name();
            if (out.find_first_of("/\\") != std::string::npos || out == "." || out == ".."
                || ends_with_any(out, kPlatformExts)
                || !path_is_safe(std::filesystem::path(out)))
                return std::unexpected(Error {
                    Error::Kind::Config,
                    "target '" + name + "': output_name('" + out + "') must be a bare name "
                    "(no path separators, no platform extension), e.g. output_name(\"net\")",
                });
        }
        if (t->is_default_target() && (t->kind() != TargetKind::Executable || t->is_test_target()))
            return std::unexpected(Error {
                Error::Kind::Config,
                "target '" + name + "': default_target() marks the executable `run` starts; "
                "it needs an executable target (and not a test)",
            });
        if (!t->linkable() && t->kind() != TargetKind::SharedLibrary)
            return std::unexpected(Error {
                Error::Kind::Config,
                "target '" + name + "': not_linkable() marks a runtime-loaded shared library "
                "(dlopen/LoadLibrary); create it with add_shared_library()",
            });
        if (t->as_shared_called() && t->kind() != TargetKind::StaticLibrary
            && t->kind() != TargetKind::SharedLibrary)
            return std::unexpected(Error {
                Error::Kind::Config,
                "target '" + name + "': as_shared() is only valid on library targets "
                "(add_static_library / add_shared_library), not " + std::string(kind_name(t->kind())),
            });
        if (!t->merged_libraries().empty() && t->kind() != TargetKind::StaticLibrary)
            return std::unexpected(Error {
                Error::Kind::Config,
                "target '" + name + "': merge() combines static archives and is only valid on "
                "a static library target (add_static_library)",
            });
        if (!t->tags().empty()) {
            if (!t->is_test_target())
                return std::unexpected(Error {
                    Error::Kind::Config,
                    "target '" + name + "': tag() is only valid on test targets (mark with .is_test())",
                });
            for (const auto& tg : t->tags()) {
                if (tg.empty() || tg.front() == '!' || !no_control_chars(tg)
                    || tg.find_first_of(" \t") != std::string::npos)
                    return std::unexpected(Error {
                        Error::Kind::Config,
                        "target '" + name + "': invalid test tag '" + tg
                            + "' (must be non-empty, no whitespace, and cannot start with '!')",
                    });
            }
        }
        if (t->is_installed() && t->kind() != TargetKind::Executable
            && t->kind() != TargetKind::StaticLibrary && t->kind() != TargetKind::SharedLibrary)
            return std::unexpected(Error {
                Error::Kind::Config,
                "target '" + name + "': install() is only valid on Executable, StaticLibrary, or SharedLibrary targets",
            });
        if (!t->install_subdir().empty()) {
            const std::filesystem::path norm = std::filesystem::path(t->install_subdir()).lexically_normal();
            const std::string g = norm.generic_string();
            if (norm.is_absolute() || !no_control_chars(g) || g == ".." || g.starts_with("../"))
                return std::unexpected(Error {
                    Error::Kind::Config,
                    "target '" + name + "': install_dir('" + t->install_subdir() + "') must be a relative path without '..'",
                });
        }
        for (const auto& hi : t->installed_headers()) {
            if (hi.dir.empty() || !no_control_chars(hi.dir))
                return std::unexpected(Error {
                    Error::Kind::Config,
                    "target '" + name + "': install_headers() requires a non-empty directory path",
                });
            if (!hi.subdir.empty()) {
                const std::filesystem::path norm = std::filesystem::path(hi.subdir).lexically_normal();
                const std::string g = norm.generic_string();
                if (norm.is_absolute() || !no_control_chars(g) || g == ".." || g.starts_with("../"))
                    return std::unexpected(Error {
                        Error::Kind::Config,
                        "target '" + name + "': install_headers() subdir '" + hi.subdir + "' must be relative without '..'",
                    });
            }
        }

        /* flags/defines/dirs land in ninja edge variables (shell-run by
         * samurai): a control character — above all a newline — would end the
         * binding and let the rest inject manifest statements */
        {
            const auto first_bad = [](auto&& v) -> const std::string* {
                for (const auto& s : v)
                    if (!s.empty() && !no_control_chars(s))
                        return &s;
                return nullptr;
            };
            std::string what;
            if (const auto* s = first_bad(t->defines()))
                what = "define '" + *s + "'";
            else if (const auto* s = first_bad(t->public_defines()))
                what = "public define '" + *s + "'";
            else if (const auto* s = first_bad(t->include_dirs()))
                what = "include dir '" + *s + "'";
            else if (const auto* s = first_bad(t->system_include_dirs()))
                what = "system include dir '" + *s + "'";
            else if (const auto* s = first_bad(t->link_libs()))
                what = "link lib '" + *s + "'";
            else if (const auto* s = first_bad(t->link_paths()))
                what = "link path '" + *s + "'";
            else if (const auto* s = first_bad(t->frameworks()))
                what = "framework '" + *s + "'";
            else if (const auto* s = first_bad(t->framework_paths()))
                what = "framework path '" + *s + "'";
            else if (first_bad(t->public_flags()) != nullptr)
                what = "public_flags()";
            else if (!t->flags().empty() && !no_control_chars(t->flags()))
                what = "flags()";
            else if (!t->c_flags().empty() && !no_control_chars(t->c_flags()))
                what = "c_flags()";
            else if (!t->linker_flags().empty() && !no_control_chars(t->linker_flags()))
                what = "linker_flags()";
            if (!what.empty())
                return std::unexpected(Error {
                    Error::Kind::Config,
                    "target '" + name + "': " + what + " contains control characters "
                    "(it lands in a ninja command line executed through the shell)",
                });
        }

        if (t->kind() == TargetKind::CustomCommand) {
            const auto& cc = static_cast<const CustomCommand&>(*t);
            if (!cc.source_patterns().empty() || !t->removed_sources().empty())
                return std::unexpected(Error {
                    Error::Kind::Config,
                    "custom command '" + name + "' takes no sources; describe the work with .command(...), e.g.:\n"
                    "  correct:   proj.add_custom_command(\"generated\").command({\"$tool\", \"-o\", \"$out\"})\n"
                    "  incorrect: proj.add_custom_command(\"generated\").sources(\"gen.cpp\")",
                });
            if (cc.is_test_target())
                return std::unexpected(Error {
                    Error::Kind::Config,
                    "custom command '" + name + "' cannot be a test (is_test()); it produces files, not a runnable test",
                });
            if (cc.command_tokens().empty())
                return std::unexpected(Error {
                    Error::Kind::Config,
                    "custom command '" + name + "' has an empty command; set one with .command(...), e.g.:\n"
                    "  correct:   proj.add_custom_command(\"generated\").command({\"$tool\", \"-o\", \"$out\", \"input.txt\"})\n"
                    "  incorrect: proj.add_custom_command(\"generated\")",
                });
            bool uses_tool_placeholder = false;
            for (const auto& tok : cc.command_tokens()) {
                if (tok.empty() || tok.find_first_of(" \t\n\r") != std::string::npos)
                    return std::unexpected(Error {
                        Error::Kind::Config,
                        "custom command '" + name + "': command token '" + tok +
                            "' is empty or contains whitespace (tokens are joined with spaces and run "
                            "through the shell)",
                    });
                if (tok.find("$tool") != std::string::npos)
                    uses_tool_placeholder = true;
            }
            if (uses_tool_placeholder && cc.used_tool() == nullptr)
                return std::unexpected(Error {
                    Error::Kind::Config,
                    "custom command '" + name + "': the command uses the $tool placeholder but no tool was "
                    "set; add one with .uses(tool), e.g.:\n"
                    "  correct:   proj.add_custom_command(\"generated\").command({\"$tool\", \"-o\", \"$out\"}).uses(gen)\n"
                    "  incorrect: proj.add_custom_command(\"generated\").command({\"$tool\", \"-o\", \"$out\"})",
                });
            if (const Target* tool = cc.used_tool(); tool != nullptr && tool->kind() != TargetKind::Executable)
                return std::unexpected(Error {
                    Error::Kind::Config,
                    "custom command '" + name + "': uses('" + tool->name() + "') must name an executable "
                    "target (add_executable), got a " + std::string(kind_name(tool->kind())) + " target",
                });
            for (const auto& out : cc.outputs()) {
                const std::filesystem::path p(out);
                if (out.empty())
                    return std::unexpected(Error {
                        Error::Kind::Config,
                        "custom command '" + name + "': outputs() got an empty path",
                    });
                if (!path_is_safe(p) || p.is_absolute() || out.starts_with('-') ||
                    p.generic_string().find("../") != std::string::npos ||
                    p.generic_string() == "..")
                    return std::unexpected(Error {
                        Error::Kind::Config,
                        "custom command '" + name + "': output '" + out + "' must be a relative, "
                        "path-safe path inside the project (no spaces, ':', '$', no absolute paths, no '..')",
                        p,
                    });
            }
            /* duplicate outputs: linear via sort + adjacent_find */
            auto outs = cc.outputs();
            std::ranges::sort(outs);
            if (auto dup = std::ranges::adjacent_find(outs); dup != outs.end())
                return std::unexpected(Error {
                    Error::Kind::Config,
                    "custom command '" + name + "': duplicate output '" + *dup + "'",
                });
        }
    }
    /* duplicate target names: linear via sort + adjacent_find */
    {
        std::vector<std::string_view> names;
        names.reserve(targets.size());
        for (const auto& t : targets)
            names.push_back(t->name());
        std::ranges::sort(names);
        if (auto dup = std::ranges::adjacent_find(names); dup != names.end())
            return std::unexpected(Error {Error::Kind::Config, "duplicate target name '" + std::string(*dup) + "'"});
    }
    /* dependency cycles: detect at configure time instead of letting samurai
     * abort with a raw "dependency cycle" fatal */
    {
        std::set<const Target*> visited, visiting;
        auto dfs = [&](this const auto& self, const Target& cur) -> Result<void> {
            visiting.insert(&cur);
            auto check_edge = [&](const Target* dep) -> Result<void> {
                if (!dep)
                    return {};
                if (visiting.contains(dep))
                    return std::unexpected(Error {
                        Error::Kind::Config,
                        "dependency cycle: target '" + cur.name() + "' depends on '" + dep->name()
                            + "' which already depends on it",
                    });
                if (!visited.contains(dep))
                    return self(*dep);
                return {};
            };
            for (const Target* dep : cur.deps())
                if (auto r = check_edge(dep); !r)
                    return r;
            if (cur.kind() == TargetKind::CustomCommand) {
                const auto& cc = static_cast<const CustomCommand&>(cur);
                if (auto r = check_edge(cc.used_tool()); !r)
                    return r;
            }
            visiting.erase(&cur);
            visited.insert(&cur);
            return {};
        };
        for (const auto& t : targets)
            if (!visited.contains(t.get())) {
                if (auto r = dfs(*t); !r)
                    return r;
            }
    }
    return {};
}

} // namespace

/* --- Project::build ----------------------------------------------------- */

Result<void> Project::build() {
    /* single error-logging boundary: every failure returned by Project::build()
     * is logged exactly once, so no validation branch can silently exit 1 */
    auto res = [&]() -> Result<void> {
    const auto start = std::chrono::steady_clock::now();
    detail::scan_cache_reset_stats();
    if (cli_error_)
        return std::unexpected(*cli_error_);
    if (dep_error_)
        return std::unexpected(*dep_error_);

    const auto config_error = [](std::string msg) -> Result<void> {
        return std::unexpected(Error {Error::Kind::Config, std::move(msg)});
    };

    const std::filesystem::path bld = build_dir();
    if (!path_is_safe(cwd_) || !path_is_safe(bld))
        return std::unexpected(Error {
            Error::Kind::Config,
            "paths containing spaces or ':' are not supported yet (project root or build dir)",
            cwd_,
        });

    /* user task registry: checked first so `task list` reports it too */
    for (const auto& t : user_tasks_) {
        const auto& name = t.name;
        if (name.empty() || name == "list" || name.starts_with('-'))
            return config_error("invalid task name '" + name
                                + "' (empty, 'list' and '-'-prefixed names are reserved)");
    }
    /* duplicate registration: linear via sort + adjacent_find */
    {
        std::vector<std::string_view> task_names;
        task_names.reserve(user_tasks_.size());
        for (const auto& t : user_tasks_)
            task_names.push_back(t.name);
        std::ranges::sort(task_names);
        if (auto dup = std::ranges::adjacent_find(task_names); dup != task_names.end())
            return config_error("task '" + std::string(*dup) + "' is registered twice");
    }

    if (list_tasks_) {
        if (user_tasks_.empty()) {
            std::puts("no tasks defined (register one with proj.task(name, \"description\", fn))");
            return {};
        }
        std::size_t width = 0;
        for (const auto& u : user_tasks_)
            width = std::max(width, u.name.size());
        std::puts("tasks (run with ./truss task <name>):");
        for (const auto& u : user_tasks_)
            std::printf("  %-*s  %s\n", static_cast<int>(width), u.name.c_str(),
                        u.description.empty() ? "" : u.description.c_str());
        return {};
    }

    std::vector<std::string> tasks = requested_tasks_;
    if (tasks.empty())
        tasks.push_back("build");

    /* clean-only: never resolve sources or emit a manifest just to delete it;
     * clean also works on a project whose sources are broken */
    if (std::ranges::any_of(tasks, [](const std::string& t) { return t == "clean"; })) {
        if (tasks.size() > 1)
            return std::unexpected(Error {
                Error::Kind::Config,
                "'clean' deletes the whole build directory and cannot be combined with other "
                "tasks (./truss clean, then rerun the rest)",
            });
        if (dry_run_) {
            log::info("dry run: would remove " + bld.generic_string());
            return {};
        }
        return detail::remove_tree(bld);
    }

    if (std::ranges::any_of(tasks, [](const std::string& t) { return t == "uninstall"; })) {
        if (tasks.size() > 1)
            return config_error("'uninstall' cannot be combined with other tasks");
        return detail::run_uninstall(cwd_, bld, install_prefix_, dry_run_);
    }

    /* preset registry validation */
    {
        std::vector<std::string_view> preset_names;
        preset_names.reserve(presets_.size());
        for (const auto& p : presets_) {
            if (p.name.empty() || p.name.starts_with('-'))
                return config_error("invalid preset name '" + p.name + "' (must be non-empty and not start with '-')");
            preset_names.push_back(p.name);
        }
        std::ranges::sort(preset_names);
        if (auto dup = std::ranges::adjacent_find(preset_names); dup != preset_names.end())
            return config_error("preset '" + std::string(*dup) + "' is registered twice");
    }

    const bool has_presets = std::ranges::any_of(tasks, [](const std::string& t) { return t == "presets"; });
    if (has_presets) {
        if (tasks.size() > 1)
            return config_error("'presets' cannot be combined with other tasks");
        print_presets();
        return {};
    }

    if (!selected_preset_.empty() && !preset_matched_)
        return config_error("unknown preset '" + selected_preset_ + "' (run ./truss presets to list available presets)");

    const bool has_configure = std::ranges::any_of(tasks, [](const std::string& t) { return t == "configure"; });
    const bool has_options = std::ranges::any_of(tasks, [](const std::string& t) { return t == "options"; });
    if (reset_options_ && !has_configure)
        return config_error("'--reset' can only be used with 'configure' (./truss configure --reset)");

    if (has_configure && reset_options_) {
        if (tasks.size() > 1)
            return config_error("'configure' cannot be combined with other tasks");
        if (!cli_options_.empty())
            return config_error("'configure --reset' cannot be combined with -D options");
        if (dry_run_) {
            log::info("dry run: would reset " + (bld / "options.cache").generic_string());
            return {};
        }
        return reset_options_cache();
    }

    if (auto r = validate_options(); !r)
        return r;

    if (has_options) {
        if (tasks.size() > 1)
            return config_error("'options' cannot be combined with other tasks");
        print_options();
        return {};
    }

    if (has_configure) {
        if (tasks.size() > 1)
            return config_error("'configure' cannot be combined with other tasks");
        if (!dry_run_ && !registered_options_.empty() && cli_options_.empty()
            && ::isatty(STDIN_FILENO) != 0 && ::isatty(STDOUT_FILENO) != 0) {
            return run_options_tui();
        }
        if (!dry_run_) {
            if (auto r = save_options_cache(); !r)
                return r;
        }
        print_options();
        return {};
    }

    if (update_mode_) {
        for (const auto& req : update_targets_) {
            if (!std::ranges::contains(fetched_packages_, req))
                return config_error("update: unknown fetched package '" + req + "'");
        }
        if (tasks.size() == 1 && tasks.front() == "update") {
            if (fetched_packages_.empty())
                log::warn("update: no fetch() dependencies declared in this project");
            else
                log::success("updated " + std::to_string(updated_count_) + " package(s)");
            return {};
        }
    }

    if (auto r = validate(targets_); !r)
        return r;

    if (!dry_run_) {
        if (auto r = save_options_cache(); !r)
            return r;
    }

    /* per-triple subgraphs: without targets() this is one unnamed subgraph
     * carrying the project Config */
    struct SubCtx {
        std::string name;
        Config config;
        TargetTriple base, host; /* base triple + the for_host()-pinned one */
    };
    std::vector<SubCtx> sub_ctx;
    {
        auto merge_config = [](Config base, const Config& overlay) -> Config {
            if (!overlay.compiler().empty()) base.compiler(overlay.compiler());
            if (!overlay.linker().empty()) base.linker(overlay.linker());
            if (!overlay.ar().empty()) base.ar(overlay.ar());
            if (overlay.stdlib() != StdLib::Default) base.stdlib(overlay.stdlib());
            if (!overlay.target().empty()) base.target(overlay.target());
            if (!overlay.sysroot().empty()) base.sysroot(overlay.sysroot());
            if (overlay.launcher_set()) base.launcher(overlay.launcher());
            if (overlay.runner_set()) base.runner(overlay.runner());
            return base;
        };
        std::vector<std::pair<std::string, Config>> subs;
        if (!subgraphs_.empty()) {
            if (configured_)
                return config_error(
                    "configure() and targets() are mutually exclusive:\n"
                    "  correct:   proj.targets({{\"linux\", Config{}.toolchain(...)}, ...})\n"
                    "  incorrect: proj.configure(conf) followed by proj.targets(...)");
            subs = subgraphs_;
            if (active_preset_config_) {
                for (auto& [sg, cfg] : subs)
                    cfg = merge_config(cfg, *active_preset_config_);
            }
        } else {
            Config effective = active_preset_config_ ? merge_config(config_, *active_preset_config_) : config_;
            subs = {{"", std::move(effective)}};
        }
        /* subgraph names: target-name rules, unique, 'all' reserved (it is the
         * union phony) */
        std::set<std::string> names;
        for (const auto& [sg, conf] : subs) {
            if (!sg.empty() && (sg == "all" || sg == "." || sg == ".." || sg.contains(':')
                                || !path_is_safe(std::filesystem::path(sg))))
                return config_error("subgraph name '" + sg + "' is invalid (bare name, no ':', not 'all')");
            if (!names.insert(sg).second)
                return config_error("subgraph '" + sg + "' is declared twice");
        }
        /* validate each subgraph's config: control chars, runner + triple resolution */
        std::set<std::string> seen_triples;
        for (auto& [sg, conf] : subs) {
            for (const auto& [field, val] : std::array<std::pair<std::string_view, const std::string&>, 5> {{
                     {"compiler()", conf.compiler()},
                     {"linker()", conf.linker()},
                     {"ar()", conf.ar()},
                     {"target()", conf.target()},
                     {"sysroot()", conf.sysroot()},
                 }})
                if (!val.empty() && !no_control_chars(val))
                    return config_error((sg.empty() ? "" : "subgraph '" + sg + "': ")
                                        + std::string(field) + " contains control characters");
            if (conf.runner_set()) {
                if (conf.runner().empty())
                    return config_error(
                        (sg.empty() ? "" : "subgraph '" + sg + "': ") +
                        "runner(\"\"): the runner must be a non-empty command prefix, e.g.:\n"
                        "  correct:   conf.runner(\"qemu-aarch64 -L /sysroot\")\n"
                        "  incorrect: conf.runner(\"\")");
                if (conf.runner().starts_with('-'))
                    return config_error(
                        (sg.empty() ? "" : "subgraph '" + sg + "': ") +
                        "runner('" + conf.runner() + "'): the runner must be a command, not a flag "
                        "(e.g. runner(\"qemu-aarch64\"))");
            }
            auto base = detail::apply_config(conf, host_triple());
            if (!base) {
                Error e = std::move(base.error());
                if (!sg.empty())
                    e.message = "subgraph '" + sg + "': " + e.message;
                return config_error(e.message);
            }
            Config host_conf = conf;
            host_conf.target(""); /* a for_host() tool never crosses, whatever the project does */
            auto host_pinned = detail::apply_config(host_conf, host_triple());
            if (!host_pinned)
                return config_error(host_pinned.error().message);
            /* two subgraphs on one triple would collide on every output path */
            if (const auto td = detail::triple_dir(*base); !seen_triples.insert(td).second)
                return config_error("subgraph '" + sg + "' builds for '" + td +
                                    "', which another subgraph already covers: per-triple "
                                    "subgraphs must use distinct triples");
            sub_ctx.push_back({sg, std::move(conf), std::move(*base), std::move(*host_pinned)});
        }
    }

    /* resolve sources & text-scan module syntax ONCE across all targets and
     * subgraphs (one shared filesystem pass dedupes roots, caps recursion
     * depth, and skips build_root unless explicitly targeted) */
    struct TargetSources {
        std::vector<std::string> files;
    };
    /* One shared text-scan map across all targets: a source file listed by
     * multiple targets is stat'd, hashed, read, and scanned only once. */
    std::map<std::string, detail::ModuleUnitInfo, std::less<>> text_scans;
    const std::filesystem::path scan_cache = bld / "scan-cache";
    const std::filesystem::path build_root = build_root_.has_value() ? *build_root_ : cwd_ / "build";
    std::vector<TargetSources> target_sources(targets_.size());
    std::vector<std::vector<std::string>> magic_groups(targets_.size());
    for (std::size_t ti = 0; ti < targets_.size(); ++ti) {
        const auto& t = targets_[ti];
        if (t->kind() == TargetKind::ImportedLibrary || t->kind() == TargetKind::CustomCommand)
            continue;
        for (const auto& pattern : t->source_patterns()) {
            if (!detail::has_glob_magic(pattern)) {
                std::filesystem::path p(pattern);
                std::error_code ec;
                if (!std::filesystem::is_regular_file(p, ec))
                    return std::unexpected(Error {
                        Error::Kind::Config,
                        "source file '" + pattern + "' not found for target '" + t->name() + "'",
                        p,
                    });
                target_sources[ti].files.emplace_back(p.generic_string());
            } else {
                magic_groups[ti].push_back(pattern);
            }
        }
    }
    auto globbed_groups = detail::glob_batch(magic_groups, build_root);
    if (!globbed_groups)
        return std::unexpected(globbed_groups.error());
    for (std::size_t ti = 0; ti < targets_.size(); ++ti) {
        const auto& t = targets_[ti];
        if (t->kind() == TargetKind::ImportedLibrary || t->kind() == TargetKind::CustomCommand)
            continue;
        auto rs = finalize_sources(*t, std::move(target_sources[ti].files), (*globbed_groups)[ti]);
        if (!rs)
            return std::unexpected(rs.error());
        target_sources[ti].files = std::move(*rs);
        for (const auto& f : target_sources[ti].files) {
            if (f.ends_with(".cppm") || f.ends_with(".ixx")
                || f.ends_with(".cpp") || f.ends_with(".cc") || f.ends_with(".cxx")) {
                if (text_scans.contains(f))
                    continue;
                auto info = detail::scan_module_unit_cached(scan_cache, f);
                if (!info)
                    return std::unexpected(info.error());
                text_scans.emplace(f, std::move(*info));
            }
        }
    }

    /* resolve + validate sources: the whole graph, once per subgraph */
    std::vector<detail::ResolvedTarget> resolved;
    resolved.reserve(targets_.size() * sub_ctx.size());
    for (const auto& sub : sub_ctx) {
      const TargetTriple& base_triple = sub.base;
      const TargetTriple& host_pinned = sub.host;
      for (std::size_t ti = 0; ti < targets_.size(); ++ti) {
        const auto& t = targets_[ti];
        detail::ResolvedTarget r;
        r.target = t.get();
        r.subgraph = sub.name;
        r.triple = t->is_for_host() ? host_pinned : t->triple_override().value_or(base_triple);

        const auto& sources = target_sources[ti].files;
        if (sources.empty() && t->kind() != TargetKind::Interface &&
            t->kind() != TargetKind::ImportedLibrary && t->kind() != TargetKind::CustomCommand &&
            t->merged_libraries().empty()) {
            return std::unexpected(Error {
                Error::Kind::Config,
                "target '" + t->name() + "' has no sources; add some with .sources(...) or .sources_in(...)",
            });
        }

        /* a dependency edge must stay on one side of the host/target boundary:
         * objects built for different ABIs cannot link together */
        const auto describe_triple = [](const TargetTriple& tr) -> std::string {
            return tr.target.empty() ? "the host (" + detail::triple_dir(tr) + ")" : "'" + tr.target + "'";
        };
        for (const Target* dep : t->deps()) {
            if (!dep->linkable())
                return std::unexpected(Error {
                    Error::Kind::Config,
                    "target '" + t->name() + "' depends_on('" + dep->name() + "'), which is marked "
                    "not_linkable():\n"
                    "  that artifact is loaded at runtime (dlopen/LoadLibrary), not linked;\n"
                    "  drop the depends_on() edge and open it by path instead",
                });
            if (dep->kind() == TargetKind::Interface ||
                dep->kind() == TargetKind::ImportedLibrary)
                continue; /* no artifact: usable from either side */
            const TargetTriple dep_triple = dep->is_for_host()
                                                ? host_pinned
                                                : dep->triple_override().value_or(base_triple);
            if (dep_triple.target != r.triple.target)
                return std::unexpected(Error {
                    Error::Kind::Config,
                    "target '" + t->name() + "' (built for " + describe_triple(r.triple) + ") depends on '" +
                        dep->name() + "' (built for " + describe_triple(dep_triple) + "):\n"
                        "  a dependency must be built for the same machine as its consumer\n"
                        "  (different ABI and C library — the link would be broken anyway).\n"
                        "  Mark host-side tools with .for_host(), or drop the edge.",
                });
        }

        /* a custom command executes on the build host (that is the point of a
         * host tool), so its uses() tool must be a host binary — in a cross
         * project the tool has to be for_host() */
        if (t->kind() == TargetKind::CustomCommand) {
            const auto& cc = static_cast<const CustomCommand&>(*t);
            if (const Target* tool = cc.used_tool(); tool != nullptr) {
                if (!tool->linkable())
                    return std::unexpected(Error {
                        Error::Kind::Config,
                        "custom command '" + t->name() + "' uses('" + tool->name() + "'), which is marked "
                        "not_linkable(): a tool must be an executable to be run",
                    });
                const TargetTriple tool_triple = tool->is_for_host()
                                                     ? host_pinned
                                                     : tool->triple_override().value_or(base_triple);
                if (!tool_triple.target.empty())
                    return std::unexpected(Error {
                        Error::Kind::Config,
                        "custom command '" + t->name() + "' uses '" + tool->name() + "', which is built for '" +
                            tool_triple.target + "', but the command runs on the build host:\n"
                            "  mark the tool with .for_host() so it is built for the host, e.g.:\n"
                            "  correct:   proj.add_executable(\"gen\").sources(\"gen.cpp\").for_host()\n"
                            "  incorrect: proj.add_executable(\"gen\").sources(\"gen.cpp\")   // in a cross project",
                    });
            }
            /* resolve the outputs: user-given, else the default
             * build/<mode>/gen/<name>/output (scoped by triple in multi-subgraph builds) */
            r.cmd_outputs = cc.outputs();
            if (r.cmd_outputs.empty())
                r.cmd_outputs.push_back(
                    (r.subgraph.empty()
                         ? (bld / "gen" / t->name() / "output")
                         : (bld / "gen" / detail::triple_dir(r.triple) / t->name() / "output"))
                        .generic_string());
        }

        /* pch(): the path lands in -include/-include-pch flags and a ninja
         * edge input — refuse anything the flag grammar or shell would break */
        if (!t->pch().empty() && !path_is_safe(std::filesystem::path(t->pch())))
            return std::unexpected(Error {
                Error::Kind::Config,
                "target '" + t->name() + "': pch('" + t->pch() + "') contains unsupported characters",
            });

        /* import_archive() is an ImportedLibrary-only builder: on anything
         * buildable the intent is ambiguous (sources or prebuilt?) */
        if (!t->import_archives().empty() && t->kind() != TargetKind::ImportedLibrary)
            return std::unexpected(Error {
                Error::Kind::Config,
                "target '" + t->name() + "': import_archive() is only valid on an imported library "
                "(create it with proj.import_library(...))",
            });

        /* imported prebuilt libraries: validate each named file up front */
        for (const auto& a : t->import_archives()) {
            if (a.empty())
                return std::unexpected(Error {
                    Error::Kind::Config,
                    "target '" + t->name() + "': import_archive(\"\") is empty",
                });
            if (!path_is_safe(a))
                return std::unexpected(Error {
                    Error::Kind::Config,
                    "target '" + t->name() + "': import_archive('" + a +
                        "') contains unsupported characters",
                    std::filesystem::path(a),
                });
            if (a.starts_with('-'))
                return std::unexpected(Error {
                    Error::Kind::Config,
                    "target '" + t->name() + "': import_archive('" + a +
                        "') must be a library file path, not a linker flag",
                });
            std::error_code ec;
            if (!std::filesystem::exists(cwd_ / a, ec))
                return std::unexpected(Error {
                    Error::Kind::Config,
                    "target '" + t->name() + "': imported library '" + a + "' not found\n"
                    "  import_archive() names an existing prebuilt file (absolute, or\n"
                    "  relative to the project root); truss links it but never builds it",
                    std::filesystem::path(a),
                });
        }

        const ModulesMode mm =
            t->modules_mode() == ModulesMode::Default ? ModulesMode::Auto : t->modules_mode();

        /* modules_mode(Manual) drives clang-scan-deps, which cannot parse the
         * two-token `zig c++` command line (it reads 'zig' as the compiler and
         * 'c++' as an input file). Fail with the fix instead of a scan error. */
        if (mm == ModulesMode::Manual && detail::is_zig(r.triple))
            return std::unexpected(Error {
                Error::Kind::Config,
                "target '" + t->name() + "' sets modules_mode(Manual), but clang-scan-deps cannot "
                "run the zig driver; use modules_mode(Auto) (the default) with clang for modules "
                "(the zig toolchain does not build C++20 modules at all)",
            });

        const std::string tdir = detail::triple_dir(r.triple);
        r.objdir = (bld / "obj" / tdir / t->name()).generic_string();

        for (const auto& f : sources) {
            const bool is_bmi = f.ends_with(".cppm") || f.ends_with(".ixx");
            if (is_bmi && mm == ModulesMode::Off) {
                return std::unexpected(Error {
                    Error::Kind::Config,
                    "'" + f + "' is a module interface unit, but target '" + t->name() +
                        "' has modules_mode(Off)",
                    std::filesystem::path(f),
                });
            }
            if (is_bmi) {
                detail::ModuleUnitInfo info = text_scans.at(f);
                if (info.module_name.empty()) {
                    return std::unexpected(Error {
                        Error::Kind::Config,
                        "no 'export module <name>;' declaration found in '" + f + "'",
                        std::filesystem::path(f),
                    });
                }
                info.is_bmi_source = true;
                std::string flat = info.module_name;
                std::replace(flat.begin(), flat.end(), ':', '_');
                detail::BmiUnit b;
                b.source = f;
                b.module_name = info.module_name;
                /* clang: .pcm (written by -fmodule-output); GCC: .gcm (the
                 * module mapper routes the CMI here) */
                b.bmi_path = r.objdir + "/bmi/" + flat
                           + (r.triple.family == CompilerFamily::Gcc ? ".gcm" : ".pcm");
                b.object = r.objdir + "/" + f + (r.triple.family == CompilerFamily::Msvc ? ".obj" : ".o");
                r.units.push_back(std::move(info));
                r.bmis.push_back(std::move(b));
            } else if (f.ends_with(".cpp") || f.ends_with(".cc") || f.ends_with(".cxx")) {
                detail::ModuleUnitInfo info = text_scans.at(f);
                r.cxx_sources.push_back(f);
                r.units.push_back(std::move(info));
            } else if (f.ends_with(".c")) {
                r.c_sources.push_back(f);
            } else {
                return std::unexpected(Error {
                    Error::Kind::Config, "unsupported source file '" + f + "'", std::filesystem::path(f)});
            }
        }

        /* BMI wiring is clang-specific (-fmodule-output/-fmodule-file) */
        if (r.triple.family == CompilerFamily::Msvc && !r.bmis.empty())
            return std::unexpected(Error {
                Error::Kind::Config,
                "target '" + t->name() + "' has .cppm sources, but C++ module BMI wiring is not "
                "implemented for MSVC targets (it relies on clang's -fmodule-output/-fmodule-file)",
            });

        /* zig's `zig c++` wrapper does not route a module-interface compile
         * through its C++ setup: a .cppm gets the host's system headers and a
         * default triple (not zig's bundled libc++), and forcing -x c++ makes
         * its build cache discard the emitted BMI. No consumable BMI comes out.
         * (Verified with zig 0.17; see docs/cross-compilation.md "Known gaps".) */
        if (detail::is_zig(r.triple) && !r.bmis.empty())
            return std::unexpected(Error {
                Error::Kind::Config,
                "target '" + t->name() + "' has .cppm sources, but the zig toolchain cannot build "
                "C++20 named modules (its driver gives module units the wrong headers and discards "
                "the BMI); build modules with clang, e.g:\n"
                "  correct:   proj.configure(Config().toolchain(truss::Toolchain::LLVM))\n"
                "  incorrect: Config().toolchain(truss::Toolchain::Zig)   // with .cppm sources",
            });
        if (detail::is_zig(r.triple) && !t->pch().empty())
            return std::unexpected(Error {
                Error::Kind::Config,
                "target '" + t->name() + "' uses pch(), but the zig toolchain cannot build a "
                "precompiled header (its driver sends the -x c++-header output to the linker); "
                "drop pch() for zig targets or build with clang",
            });

        for (const auto& u : r.units) {
            r.needs_std |= std::ranges::find(u.imports, std::string_view("std")) != u.imports.end();
            r.needs_std_compat |= std::ranges::find(u.imports, std::string_view("std.compat")) != u.imports.end();
        }
        /* import std; toolchain/standard validation runs inside detail::emit_manifest()
         * after the authoritative compiler scan has refined r.units */

        r.output = detail::output_path_for(*t, bld, tdir, r.triple);
        if (t->kind() == TargetKind::CustomCommand)
            r.output = r.cmd_outputs.front(); /* --target/all address the first output */
        if (t->kind() == TargetKind::SharedLibrary &&
            (r.triple.family == CompilerFamily::Msvc || r.triple.os == Os::Windows))
            r.implib = detail::import_lib_path(*t, bld, tdir, r.triple);
        resolved.push_back(std::move(r));
      }
    }

    /* default_target(): at most one executable per subgraph may claim it */
    {
        std::map<std::string, std::string, std::less<>> defaults;
        for (const auto& r : resolved)
            if (r.target->is_default_target()) {
                const auto [it, inserted] = defaults.try_emplace(r.subgraph, r.target->name());
                if (!inserted)
                    return std::unexpected(Error {
                        Error::Kind::Config,
                        "two executables claim default_target() in subgraph '" + r.subgraph +
                            "': '" + it->second + "' and '" + r.target->name() + "'",
                    });
            }
    }

    /* two targets writing the same artifact (primary output, import lib, or
     * any custom-command output) — checked across all resolved targets */
    {
        std::map<std::string, std::pair<std::string, std::string>, std::less<>> owner;
        const auto claim = [&](const std::string& path, const detail::ResolvedTarget& r) -> Result<void> {
            if (path.empty())
                return {};
            const auto [it, inserted] = owner.try_emplace(path, r.target->name(), r.subgraph);
            if (!inserted)
                return std::unexpected(Error {
                    Error::Kind::Config,
                    "targets '" + it->second.first + "' and '" + r.target->name() +
                        "' both write '" + path + "' (subgraph '" + r.subgraph +
                        "'): pick distinct output_name() values",
                });
            return {};
        };
        for (const auto& r : resolved) {
            if (r.target->kind() == TargetKind::CustomCommand) {
                for (const auto& o : r.cmd_outputs)
                    if (auto c = claim(o, r); !c)
                        return c;
            } else {
                if (auto c = claim(r.output, r); !c)
                    return c;
                if (auto c = claim(r.implib, r); !c)
                    return c;
            }
        }
    }

    /* a module name must have exactly one source: two .cppm files declaring
     * the same module would emit two compile_bmi edges for one BMI (samurai
     * refuses the manifest), and across targets the BMI wiring would silently
     * pick whichever target the dep walk reached first */
    {
        std::map<std::pair<std::string, std::string>, std::string, std::less<>> module_owner;
        for (const auto& r : resolved)
            for (const auto& u : r.units)
                if (u.is_bmi_source && !u.module_name.empty()) {
                    /* keyed per subgraph: the same module legitimately exists
                     * once per subgraph of a multi-triple build */
                    const auto [it, inserted] =
                        module_owner.try_emplace({r.subgraph, u.module_name}, r.target->name());
                    if (!inserted)
                        return std::unexpected(Error {
                            Error::Kind::Config,
                            "module '" + u.module_name + "' is exported by both target '" +
                                it->second + "' and target '" + r.target->name() +
                                "' (subgraph '" + r.subgraph +
                                "'): a module must have exactly one interface unit",
                        });
                }
    }

    /* generate the manifest */
    NinjaWriter w;
    std::vector<std::string> bmi_outputs;
    if (auto r = detail::emit_manifest(*this, resolved, bld, w, &bmi_outputs); !r)
        return r;
    const std::filesystem::path manifest = bld / "ninja" / "build.ninja";
    /* if_changed: an unchanged manifest keeps its mtime (no disk churn) */
    if (auto r = detail::write_file_if_changed(manifest, w.str()); !r)
        return r;

    /* phase timing: everything up to here is configuration + graph emission */
    const auto ms_since = [](std::chrono::steady_clock::time_point t0) {
        return static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::steady_clock::now() - t0)
                                          .count());
    };
    const detail::ScanCacheStats scan = detail::scan_cache_stats();
    {
        std::string phase = std::to_string(ms_since(start)) + " ms";
        if (scan.hot != 0 || scan.cold != 0 || scan.skipped != 0)
            phase += " \u00b7 scan " + std::to_string(scan.hot) + " hot / "
                   + std::to_string(scan.cold) + " cold / " + std::to_string(scan.skipped)
                   + " skipped";
        log::step("configure", phase);
    }
    /* derived data, bounded: only GC when cold scans actually wrote new cache
     * entries, so no-op builds never walk scan-cache/ (-n changes nothing) */
    if (!dry_run_ && scan.cold > 0)
        static_cast<void>(detail::scan_cache_gc(bld / "scan-cache"));

    /* dispatch tasks */
    const TaskContext ctx {name_, mode_, bld, cwd_, jobs_, verbose_};

    /* build hooks: pre_build once before the first compile step, post_build
     * once after the first successful one; a failing hook aborts. A dry run
     * reports the graph without side effects, so hooks never fire. */
    bool hooks_pre_done = false, hooks_post_done = false;
    auto run_samu = [&](std::span<const std::string> targets) -> Result<void> {
        if (!hooks_pre_done && !dry_run_) {
            for (auto& fn : pre_build_)
                if (auto r = fn(ctx); !r)
                    return r;
            hooks_pre_done = true;
        }
        const auto samu_start = std::chrono::steady_clock::now();
        if (auto r = detail::samu_build(manifest.generic_string(), jobs_, verbose_, dry_run_, explain_, targets); !r)
            return r;
        /* the phase line belongs to the build, not to the invocation: tests,
         * `run` output and user tasks must come after it */
        std::string phase = std::to_string(ms_since(samu_start)) + " ms";
        if (dry_run_)
            phase += " \u00b7 dry run";
        log::step("build", phase);
        if (!hooks_post_done && !dry_run_) {
            for (auto& fn : post_build_)
                if (auto r = fn(ctx); !r)
                    return r;
            hooks_post_done = true;
        }
        return {};
    };

    /* subgraph lookup for task dispatch (the runner is per subgraph) */
    std::map<std::string, const Config*, std::less<>> sub_configs;
    for (const auto& sub : sub_ctx)
        sub_configs[sub.name] = &sub.config;
    const auto config_for = [&](const std::string& sg) -> const Config& {
        const auto it = sub_configs.find(sg);
        return it != sub_configs.end() ? *it->second : config_;
    };
    if (!for_selector_.empty()) {
        if (subgraphs_.empty())
            return config_error(
                "--for '" + for_selector_ +
                "': this project has no subgraphs (--for selects among proj.targets() configurations)");
        if (!sub_configs.contains(for_selector_)) {
            std::string known;
            for (const auto& [sg, cfg] : sub_configs) {
                if (!known.empty())
                    known += ", ";
                known += sg.empty() ? "(default)" : sg;
            }
            return config_error("unknown --for '" + for_selector_ + "' (subgraphs: " + known + ")");
        }
    }
    /* --target selection with subgraph support: "subgraph:target" picks one, a
     * bare target name applies to every subgraph that has it */
    const auto target_selected = [&](const std::string& sg, const std::string& name) {
        return only_targets_.empty() ||
               std::ranges::any_of(only_targets_, [&](const std::string& sel) {
                   const auto colon = sel.find(':');
                   return colon == std::string::npos
                              ? sel == name
                              : sel.substr(0, colon) == sg && sel.substr(colon + 1) == name;
               });
    };

    const std::string first_sg = sub_ctx.empty() ? std::string {} : sub_ctx.front().name;
    detail::TaskRunCtx tctx {
        .cwd = cwd_,
        .bld = bld,
        .resolved = resolved,
        .for_selector = for_selector_,
        .first_subgraph = first_sg,
        .subgraph_count = sub_ctx.size(),
        .only_targets = only_targets_,
        .test_tags = test_tags_,
        .run_args = run_args_,
        .install_prefix = install_prefix_,
        .install_strip = install_strip_,
        .dry_run = dry_run_,
        .config_for = config_for,
        .target_selected = target_selected,
        .run_samu = run_samu,
    };

    for (const auto& task : tasks) {
        Result<void> step = [&]() -> Result<void> {
            /* note: "clean" never reaches this loop — a clean-only run
             * short-circuits above, and clean combined with other tasks is
             * rejected (it would delete the manifest they need) */

            if (task == "build")
                return run_samu({});
            if (task == "install")
                return detail::task_install(tctx);
            if (task == "compdb") {
                /* Build BMI artifacts (including std.pcm) first so clangd does not
                 * fail with ast_file_not_found on `import std;` / project modules. */
                if (!bmi_outputs.empty() && !dry_run_)
                    if (auto r = run_samu(bmi_outputs); !r)
                        return r;
                return compile_commands(cwd_);
            }
            if (task == "why")
                return detail::task_why(tctx, why_target_);
            if (task == "update")
                return {};
            if (task == "reload")
                return detail::task_reload(tctx);
            if (task == "test")
                return detail::task_test(tctx);
            if (task == "run")
                return detail::task_run(tctx);

            const auto find_user = [&](std::string_view name) {
                return std::ranges::find(user_tasks_, name, &UserTask::name);
            };
            if (task.starts_with("task:")) {
                const std::string_view name = std::string_view(task).substr(5);
                const auto it = find_user(name);
                if (it == user_tasks_.end())
                    return std::unexpected(Error {
                        Error::Kind::Config, "unknown task '" + std::string(name) + "' (see ./truss task list)",
                    });
                /* user tasks build first, then run (skipping side effects under -n) */
                if (auto r = run_samu({}); !r)
                    return r;
                if (dry_run_) {
                    log::info("dry run: would run task '" + std::string(name) + "'");
                    return {};
                }
                return it->fn(ctx);
            }
            if (find_user(task) != user_tasks_.end())
                return std::unexpected(Error {
                    Error::Kind::Config,
                    "'" + task + "' is a user task: run it with ./truss task " + task,
                });
            return std::unexpected(Error {
                Error::Kind::Config,
                "unknown command '" + task + "' (built-ins: test, run, clean, options, configure, presets, install, uninstall, compdb, why, update, reload; "
                    "user tasks: ./truss task list; see ./truss --help)",
            });
        }();

        if (!step)
            return step;
    }

    if (export_graph_path_.has_value() && !dry_run_) {
        nlohmann::json out = {
            {"archives", nlohmann::json::array()},
            {"include_dirs", nlohmann::json::array()},
            {"system_include_dirs", nlohmann::json::array()},
            {"defines", nlohmann::json::array()},
            {"link_libs", nlohmann::json::array()},
            {"link_paths", nlohmann::json::array()},
        };
        auto abs_str = [&](const std::string& p) {
            std::filesystem::path fp(p);
            return (fp.is_absolute() ? fp : (cwd_ / fp)).lexically_normal().generic_string();
        };
        for (const auto& r : resolved) {
            const TargetKind k = r.target->kind();
            if (k == TargetKind::Executable || k == TargetKind::CustomCommand)
                continue;
            if (!r.output.empty())
                out["archives"].push_back(abs_str(r.output));
            for (const auto& a : r.target->import_archives())
                out["archives"].push_back(abs_str(a));
            for (const auto& d : r.target->include_dirs())
                out["include_dirs"].push_back(abs_str(d));
            for (const auto& d : r.target->system_include_dirs())
                out["system_include_dirs"].push_back(abs_str(d));
            for (const auto& d : r.target->public_defines())
                out["defines"].push_back(d);
            if (k == TargetKind::Interface || k == TargetKind::ImportedLibrary)
                for (const auto& d : r.target->defines())
                    out["defines"].push_back(d);
            for (const auto& l : r.target->link_libs())
                out["link_libs"].push_back(l);
            for (const auto& p : r.target->link_paths())
                out["link_paths"].push_back(abs_str(p));
        }
        if (auto wr = detail::write_file(*export_graph_path_, out.dump(2) + "\n"); !wr)
            return wr;
    }

    return {};
    }();
    if (!res)
        log::error(res.error());
    return res;
}

} // namespace truss
