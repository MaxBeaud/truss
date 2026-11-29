// Built-in task execution (install, reload, test, run) factored out of
// Project::build() over TaskRunCtx.
module;
#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <expected>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <unistd.h>

module truss;
import :api;
import :impl;

namespace truss::detail {
namespace {

/* argv to execute `exe` on the host: a cross exe goes through Config::runner. */
std::vector<std::string> tasks_exec_argv(const Config& conf, bool cross, const std::string& exe) {
    std::vector<std::string> argv;
    if (cross && conf.runner_set() && !conf.runner().empty())
        argv = split_words(conf.runner());
    argv.push_back(exe);
    return argv;
}

} // namespace

std::vector<std::string> split_words(std::string_view s) {
    std::vector<std::string> words;
    for (auto word : std::views::split(s, ' ') | std::views::filter([](auto w) { return !w.empty(); }))
        words.emplace_back(word.begin(), word.end());
    return words;
}

bool path_is_safe(std::string_view s) {
    return s.find_first_of(" \t:$\"'`;|&<>()\\#~*?") == std::string_view::npos
        && std::ranges::none_of(s, [](unsigned char c) { return c < 0x20 || c == 0x7f; });
}

bool path_is_safe(const std::filesystem::path& p) {
    return path_is_safe(std::string_view(p.generic_string()));
}

Result<void> task_install(TaskRunCtx& tctx) {
    const std::string target_sg = !tctx.for_selector.empty()
                                      ? tctx.for_selector
                                      : tctx.first_subgraph;
    if (tctx.for_selector.empty() && tctx.subgraph_count > 1)
        log::warn("multiple subgraphs defined; installing subgraph '" + target_sg
                  + "' only (pass --for <subgraph> to select another)");
    std::vector<InstallItem> items;
    std::vector<std::string> to_build;
    for (const auto& r : tctx.resolved) {
        if (r.subgraph != target_sg)
            continue;
        if (!r.target->is_installed() && r.target->installed_headers().empty())
            continue;
        items.push_back({r.target, r.target->is_installed() ? r.output : std::string {}});
        if (r.target->is_installed() && !r.output.empty())
            to_build.push_back(r.output);
    }
    if (items.empty()) {
        log::warn("no targets marked install() or install_headers(); nothing to install");
        return {};
    }
    if (!to_build.empty()) {
        if (auto r = tctx.run_samu(to_build); !r)
            return r;
    }
    return run_install(tctx.cwd, tctx.bld, tctx.install_prefix, tctx.install_strip, tctx.dry_run, items);
}

Result<void> task_reload(TaskRunCtx& tctx) {
    /* replacing the binary while privilege was RAISED (a setuid or
     * setgid install) would let an unprivileged caller replace a
     * privileged executable with a build of their choosing: refuse */
    if (::geteuid() != ::getuid() || ::getegid() != ::getgid())
        return std::unexpected(Error {
            Error::Kind::Config,
            "reload: refusing to replace the executable while running with elevated privileges",
        });
    std::error_code ec;
    if (!std::filesystem::exists(tctx.cwd / "truss.cpp", ec)) {
        return std::unexpected(Error {
            Error::Kind::Config,
            "reload: truss.cpp not found. This command only works from the truss repository root."
        });
    }

    const ResolvedTarget* truss_rt = nullptr;
    for (const auto& rt : tctx.resolved) {
        if (rt.target->name() == "truss" && rt.target->kind() == TargetKind::Executable) {
            truss_rt = &rt;
            break;
        }
    }
    if (!truss_rt) {
        /* User project (no 'truss' executable target): force-rebuild via
         * bootstrap.sh (legacy) or the installed `truss` CLI on PATH. */
        const std::filesystem::path bootstrap = tctx.cwd / "bootstrap.sh";
        if (std::filesystem::is_regular_file(bootstrap, ec)) {
            if (tctx.dry_run) {
                log::info("dry run: would rebuild ./truss via bootstrap.sh");
                return {};
            }
            log::info("reloading ./truss from truss.cpp (bootstrap.sh)");
            auto outcome = run_process(std::vector<std::string> {"sh", bootstrap.string()}, false, tctx.cwd);
            if (!outcome)
                return std::unexpected(outcome.error());
            if (outcome->exit_code != 0)
                return std::unexpected(Error {
                    Error::Kind::Command,
                    "reload: bootstrap.sh exited with " + std::to_string(outcome->exit_code),
                    bootstrap,
                });
            log::success("truss reloaded from truss.cpp. New binary active for next run.");
            return {};
        }
        if (auto installed = os::find_program("truss")) {
            if (tctx.dry_run) {
                log::info("dry run: would rebuild build/truss via truss --bootstrap-only");
                return {};
            }
            log::info("reloading build/truss from truss.cpp");
            auto outcome =
                run_process(std::vector<std::string> {installed->string(), "--bootstrap-only"}, false, tctx.cwd);
            if (!outcome)
                return std::unexpected(outcome.error());
            if (outcome->exit_code != 0)
                return std::unexpected(Error {
                    Error::Kind::Command,
                    "reload: truss --bootstrap-only exited with " + std::to_string(outcome->exit_code),
                });
            log::success("truss reloaded from truss.cpp. New binary active for next run.");
            return {};
        }
        return std::unexpected(Error {
            Error::Kind::Config,
            "reload: no 'truss' executable target, no bootstrap.sh, and no installed 'truss' on PATH"
        });
    }

    if (auto r = tctx.run_samu({}); !r)
        return r;
    if (tctx.dry_run) {
        log::info("dry run: would replace running truss binary from " + truss_rt->output);
        return {};
    }

    if (truss_rt->output.empty() || !std::filesystem::exists(truss_rt->output, ec)) {
        return std::unexpected(Error {
            Error::Kind::Internal,
            "reload: truss executable not found at " + truss_rt->output
        });
    }

    auto current_exe = std::filesystem::canonical("/proc/self/exe", ec);
    if (ec || current_exe.empty()) {
        return std::unexpected(Error {
            Error::Kind::Io,
            "reload: cannot determine current executable path"
        });
    }
    const auto cur_status = std::filesystem::status(current_exe, ec);
    if (ec) {
        return std::unexpected(Error {
            Error::Kind::Io,
            "reload: cannot stat current executable: " + ec.message(),
            current_exe,
        });
    }

    auto built_bytes = read_file(truss_rt->output);
    if (!built_bytes)
        return std::unexpected(built_bytes.error());

    const unsigned mode = static_cast<unsigned>(cur_status.permissions()) & 07777u;
    if (auto r = write_file_mode(current_exe, *built_bytes, mode); !r)
        return std::unexpected(Error {
            r.error().kind,
            "reload: failed to replace binary: " + r.error().message,
            current_exe,
        });

    log::success("truss reloaded from source. New binary active for next run.");
    return {};
}

Result<void> task_test(TaskRunCtx& tctx) {
    struct TestExe {
        std::string output, subgraph;
        bool cross;
    };
    std::vector<std::string_view> inc_tags, exc_tags;
    for (const auto& tg : tctx.test_tags) {
        if (!tg.empty() && tg.front() == '!')
            exc_tags.push_back(std::string_view(tg).substr(1));
        else
            inc_tags.push_back(tg);
    }
    const auto tag_matches = [&](const Target& t) {
        const auto& ttags = t.tags();
        if (!inc_tags.empty()) {
            const bool any_inc = std::ranges::any_of(inc_tags, [&](std::string_view want) {
                return std::ranges::find(ttags, want) != ttags.end();
            });
            if (!any_inc)
                return false;
        }
        if (!exc_tags.empty()) {
            const bool any_exc = std::ranges::any_of(exc_tags, [&](std::string_view ban) {
                return std::ranges::find(ttags, ban) != ttags.end();
            });
            if (any_exc)
                return false;
        }
        return true;
    };
    std::vector<TestExe> tests;
    bool any_tests_defined = false;
    bool any_tests_in_scope = false;
    for (const auto& r : tctx.resolved) {
        if (r.target->is_test_target()
            && (tctx.for_selector.empty() || r.subgraph == tctx.for_selector)) {
            any_tests_defined = true;
            if (!tctx.target_selected(r.subgraph, r.target->name()))
                continue;
            any_tests_in_scope = true;
            if (tag_matches(*r.target))
                tests.push_back({r.output, r.subgraph, !r.triple.target.empty()});
        }
    }
    if (tests.empty()) {
        if (any_tests_in_scope && !tctx.test_tags.empty())
            log::warn("no tests matched --tag filter; nothing to run");
        else if (any_tests_defined && !tctx.only_targets.empty())
            log::warn("no tests matched --target filter; nothing to run");
        else
            log::warn("no targets marked is_test(); nothing to run");
        return {};
    }
    std::vector<std::string> to_build;
    to_build.reserve(tests.size());
    for (const auto& t : tests)
        to_build.push_back(t.output);
    if (auto r = tctx.run_samu(to_build); !r)
        return r;
    if (tctx.dry_run) {
        log::info("dry run: would run " + std::to_string(tests.size()) + " test(s)");
        return {};
    }
    int failures = 0, skipped = 0;
    for (const auto& test : tests) {
        const Config& cfg = tctx.config_for(test.subgraph);
        const bool has_runner = cfg.runner_set() && !cfg.runner().empty();
        if (test.cross && !has_runner) {
            log::warn("test '" + test.output +
                      "' skipped: it was built for a different machine "
                      "(configure Config::runner to execute cross-compiled tests)");
            ++skipped;
            continue;
        }
        log::info("running " + test.output
                  + (test.cross ? " (via runner '" + cfg.runner() + "')" : ""));
        const auto argv = tasks_exec_argv(cfg, test.cross, test.output);
        auto outcome = run_process(argv, false, {}, 0); /* tests: no timeout */
        if (!outcome)
            return std::unexpected(outcome.error());
        if (outcome->exit_code != 0) {
            log::error("test '" + test.output + "' failed with exit code " + std::to_string(outcome->exit_code));
            ++failures;
        }
    }
    if (failures)
        return std::unexpected(Error {Error::Kind::Command, std::to_string(failures) + " test(s) failed"});
    if (skipped)
        log::warn(std::to_string(skipped) + " cross-compiled test(s) skipped (no runner configured)");
    log::success("all tests passed");
    return {};
}

Result<void> task_run(TaskRunCtx& tctx) {
    std::vector<std::string> exe_outputs, exe_names, exe_subgraphs;
    std::vector<bool> exe_cross;
    std::size_t exe_default = std::string::npos;
    for (const auto& r : tctx.resolved) {
        if (r.target->kind() != TargetKind::Executable || r.target->is_test_target())
            continue;
        if (!tctx.for_selector.empty() && r.subgraph != tctx.for_selector)
            continue;
        if (!tctx.target_selected(r.subgraph, r.target->name()))
            continue;
        if (r.target->is_default_target())
            exe_default = exe_outputs.size();
        exe_outputs.push_back(r.output);
        exe_names.push_back(r.target->name());
        exe_subgraphs.push_back(r.subgraph);
        exe_cross.push_back(!r.triple.target.empty());
    }
    if (exe_default != std::string::npos && exe_default != 0 && tctx.only_targets.empty()) {
        std::swap(exe_outputs[0], exe_outputs[exe_default]);
        std::swap(exe_names[0], exe_names[exe_default]);
        std::swap(exe_subgraphs[0], exe_subgraphs[exe_default]);
        const bool cross_first = exe_cross[0];
        exe_cross[0] = exe_cross[exe_default];
        exe_cross[exe_default] = cross_first;
    }
    if (exe_outputs.empty())
        return std::unexpected(Error {Error::Kind::Config, "no executable to run (test executables are excluded)"});
    const Config& cfg = tctx.config_for(exe_subgraphs.front());
    const bool has_runner = cfg.runner_set() && !cfg.runner().empty();
    if (exe_cross.front() && !has_runner)
        return std::unexpected(Error {
            Error::Kind::Config,
            "cannot run '" + exe_outputs.front() + "': it is cross-compiled for a different "
            "machine than the host; configure a runner (e.g. wine for Windows builds, "
            "qemu for foreign architectures) to execute it",
        });
    if (auto r = tctx.run_samu(std::span(exe_outputs).first(1)); !r)
        return r;
    if (exe_outputs.size() > 1)
        log::info("running '" + exe_names.front() + "' (" + std::to_string(exe_outputs.size())
                  + " executables; pick one with --target NAME)");
    if (tctx.dry_run) {
        log::info("dry run: would run " + exe_outputs.front());
        return {};
    }
    auto argv = tasks_exec_argv(cfg, exe_cross.front(), exe_outputs.front());
    argv.insert(argv.end(), tctx.run_args.begin(), tctx.run_args.end());
    auto outcome = run_process(argv, false, {}, 0); /* run: no timeout */
    if (!outcome)
        return std::unexpected(outcome.error());
    if (outcome->exit_code != 0)
        return std::unexpected(Error {Error::Kind::Command, "'" + exe_outputs.front() + "' exited with " + std::to_string(outcome->exit_code)});
    return {};
}

Result<std::vector<std::string>> explain_why(const std::vector<ResolvedTarget>& resolved,
                                             std::string_view for_selector,
                                             std::string_view query) {
    if (query.empty())
        return std::unexpected(Error {Error::Kind::Config, "why requires a target name"});

    std::string_view want_sg = for_selector;
    std::string_view want_name = query;
    if (const auto colon = query.find(':'); colon != std::string_view::npos) {
        want_sg = query.substr(0, colon);
        want_name = query.substr(colon + 1);
    }

    auto kind_label = [](TargetKind k) -> std::string_view {
        switch (k) {
        case TargetKind::Executable: return "executable";
        case TargetKind::StaticLibrary: return "static_lib";
        case TargetKind::SharedLibrary: return "shared_lib";
        case TargetKind::Interface: return "interface";
        case TargetKind::ImportedLibrary: return "imported";
        case TargetKind::CustomCommand: return "custom_command";
        }
        return "target";
    };

    std::vector<const ResolvedTarget*> matches;
    for (const auto& r : resolved) {
        if (r.target->name() != want_name)
            continue;
        if (!want_sg.empty() && r.subgraph != want_sg)
            continue;
        matches.push_back(&r);
    }
    if (matches.empty())
        return std::unexpected(Error {
            Error::Kind::Config,
            "why: unknown target '" + std::string(query) + "'",
        });

    std::vector<std::string> lines;
    constexpr std::size_t kMaxPaths = 64;

    for (const ResolvedTarget* target_rt : matches) {
        const std::string& sg = target_rt->subgraph;
        const std::string root_label = sg.empty() ? "all" : (sg + ":all");

        /* Collect paths from a set of root targets in this subgraph to target_rt. */
        auto find_paths = [&](const std::vector<const ResolvedTarget*>& roots,
                              const std::string& prefix_label) {
            std::vector<std::string> found;
            std::set<const Target*> on_path;
            std::vector<std::pair<const Target*, std::string_view>> chain;

            auto dfs = [&](this const auto& self, const Target* cur) -> void {
                if (found.size() >= kMaxPaths)
                    return;
                if (cur == target_rt->target) {
                    std::string line = prefix_label;
                    for (const auto& [node, edge_lbl] : chain) {
                        if (edge_lbl.empty())
                            line += " -> ";
                        else {
                            line += " -[";
                            line += edge_lbl;
                            line += "]-> ";
                        }
                        line += node->name();
                        line += " (";
                        line += kind_label(node->kind());
                        line += ')';
                    }
                    found.push_back(std::move(line));
                    return;
                }
                for (const Target* dep : cur->deps()) {
                    if (on_path.insert(dep).second) {
                        chain.emplace_back(dep, "");
                        self(dep);
                        chain.pop_back();
                        on_path.erase(dep);
                    }
                }
                for (const Target* m : cur->merged_libraries()) {
                    if (on_path.insert(m).second) {
                        chain.emplace_back(m, "merge");
                        self(m);
                        chain.pop_back();
                        on_path.erase(m);
                    }
                }
                if (cur->kind() == TargetKind::CustomCommand) {
                    const auto& cc = static_cast<const CustomCommand&>(*cur);
                    if (const Target* tool = cc.used_tool(); tool && on_path.insert(tool).second) {
                        chain.emplace_back(tool, "uses");
                        self(tool);
                        chain.pop_back();
                        on_path.erase(tool);
                    }
                }
            };

            for (const ResolvedTarget* root : roots) {
                on_path.insert(root->target);
                chain.emplace_back(root->target, "");
                dfs(root->target);
                chain.pop_back();
                on_path.erase(root->target);
            }
            return found;
        };

        std::vector<const ResolvedTarget*> all_roots, test_roots;
        for (const auto& r : resolved) {
            if (r.subgraph != sg)
                continue;
            if (!r.output.empty() && r.target->is_built_by_default())
                all_roots.push_back(&r);
            if (r.target->is_test_target())
                test_roots.push_back(&r);
        }

        auto all_paths = find_paths(all_roots, root_label);
        if (!all_paths.empty()) {
            lines.insert(lines.end(), all_paths.begin(), all_paths.end());
            continue;
        }
        auto test_paths = find_paths(test_roots, sg.empty() ? "test" : (sg + ":test"));
        if (!test_paths.empty()) {
            lines.insert(lines.end(), test_paths.begin(), test_paths.end());
            continue;
        }
        lines.push_back(target_rt->target->name() + " (" + std::string(kind_label(target_rt->target->kind()))
                        + "): not reachable from '" + root_label
                        + "' (build_by_default(false) or no default target depends on it)");
    }
    return lines;
}

Result<void> task_why(TaskRunCtx& tctx, std::string_view query) {
    auto lines = explain_why(tctx.resolved, tctx.for_selector, query);
    if (!lines)
        return std::unexpected(lines.error());
    for (const auto& line : *lines)
        std::puts(line.c_str());
    return {};
}

} // namespace truss::detail
