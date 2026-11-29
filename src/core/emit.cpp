// Ninja manifest emission: rules, parallel module-scan pool, BMI/PCH/unity
// edges, import std; discovery, and link/archive edges.
module;
#include <algorithm>
#include <cctype>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <iterator>
#include <map>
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

module truss;
import :api;
import :impl;

namespace truss::detail {
namespace {

/* Join parts with single spaces (custom-command $out/$in expansion). */
std::string join_spaced(std::span<const std::string> parts) {
    std::string out;
    for (const auto& p : parts) {
        if (!out.empty())
            out += ' ';
        out += p;
    }
    return out;
}

/* Replace every occurrence of `from` in `s` with `to` (placeholder expansion). */
void replace_all(std::string& s, std::string_view from, std::string_view to) {
    if (from.empty())
        return;
    for (size_t at = s.find(from); at != std::string::npos; at = s.find(from, at + to.size()))
        s.replace(at, from.size(), to);
}


using SubName = std::pair<std::string_view, std::string_view>;
using TargetIndex = std::map<SubName, const ResolvedTarget*, std::less<>>;

/* BMIs visible to a target: its own plus those of depends_on (transitively). */
void collect_bmis(const ResolvedTarget& r, const TargetIndex& idx,
                  std::map<std::string, std::string, std::less<>>& out,
                  std::map<std::string, std::vector<std::string>, std::less<>>& module_imports,
                  std::set<const Target*>& seen) {
    if (!seen.insert(r.target).second)
        return;
    for (const auto& b : r.bmis)
        out.emplace(b.module_name, b.bmi_path);
    /* per-module import lists drive the transitive BMI closure */
    for (const auto& u : r.units)
        if (u.is_bmi_source)
            module_imports.emplace(u.module_name, u.imports);
    for (const Target* dep : r.target->deps()) {
        const auto it = idx.find({r.subgraph, dep->name()});
        if (it != idx.end())
            collect_bmis(*it->second, idx, out, module_imports, seen);
    }
}

/* `import std;` / `import std.compat;`: libc++ ships the module sources, and
 * one clang call builds both the BMI and its object. Built once per
 * (toolchain, -std) and shared by every target that imports it. */
struct StdModule {
    std::string pcm, obj, compat_pcm, compat_obj;
};

struct StdManifest {
    std::string std_source, compat_source;
    std::vector<std::string> system_dirs;
};

/* -std flag for the std module; the guard has already ensured >= C++23 */
std::string_view std_module_flag(CppStandard s) {
    return s == CppStandard::Cpp26 ? "-std=c++26" : "-std=c++23";
}

/* Ask the compiler for the std module's manifest (libc++: -print-library-
 * module-manifest-path; GCC 15+ or clang+libstdc++: -print-file-name=libstdc++.modules.json).
 * Paths in it are relative to the manifest's directory. Cached per query. */
Result<StdManifest> discover_std_manifest(const TargetTriple& triple, std::string_view std_flag) {
    static std::mutex mutex;
    static std::map<std::string, StdManifest, std::less<>> cache;
    const std::string& compiler = triple.compiler;
    const bool gcc = triple.family == CompilerFamily::Gcc;
    const bool use_libstdcxx = gcc || (triple.family == CompilerFamily::Clang && triple.stdlib != StdLib::Libcxx);
    const std::string key = compiler + ' ' + std::string(std_flag) + ' ' + triple.target
                          + (use_libstdcxx ? " libstdc++" : " libc++");
    const std::scoped_lock lock(mutex);
    if (const auto it = cache.find(key); it != cache.end())
        return it->second;

    const auto fail = [&](std::string why) {
        return std::unexpected(Error {
            Error::Kind::Toolchain,
            "`import std;` needs the standard library's module manifest, but " + why +
                " (compiler: '" + compiler + "'); " +
                (use_libstdcxx ? "GCC 15+ ships libstdc++.modules.json (install a recent libstdc++)"
                               : "install libc++ with its module sources (e.g. libc++-dev / libc++ 18+)"),
        });
    };
    std::vector<std::string> argv {compiler};
    if (use_libstdcxx) {
        if (!gcc) {
            if (!triple.target.empty())
                argv.push_back("--target=" + triple.target);
            argv.push_back("-stdlib=libstdc++");
        }
        argv.push_back("-print-file-name=libstdc++.modules.json");
    } else {
        if (!triple.target.empty())
            argv.push_back("--target=" + triple.target);
        argv.push_back(std::string(std_flag));
        argv.push_back("-stdlib=libc++");
        argv.push_back("-print-library-module-manifest-path");
    }
    auto out = detail::run_process_stdout(argv);
    if (!out || out->exit_code != 0)
        return fail("querying the manifest path failed");
    std::string path = out->output;
    while (!path.empty() && std::isspace(static_cast<unsigned char>(path.back())))
        path.pop_back();
    std::error_code ec;
    if (path.empty() || !std::filesystem::is_regular_file(path, ec))
        return fail("the compiler reports no manifest ('" + path + "')");

    const std::filesystem::path manifest(path);
    const std::filesystem::path base = manifest.parent_path();
    const auto text = detail::read_file(manifest);
    if (!text)
        return std::unexpected(text.error());
    const auto j = nlohmann::json::parse(*text, nullptr, false);
    if (j.is_discarded() || !j.contains("modules") || !j["modules"].is_array())
        return fail("'" + path + "' is not a module manifest");

    StdManifest m;
    for (const auto& mod : j["modules"]) {
        const std::string name = mod.value("logical-name", "");
        if (name != "std" && name != "std.compat")
            continue;
        const std::string src =
            std::filesystem::weakly_canonical(base / mod.value("source-path", "")).generic_string();
        (name == "std" ? m.std_source : m.compat_source) = src;
        if (name == "std" && mod.contains("local-arguments"))
            for (const auto& d : mod["local-arguments"].value("system-include-directories",
                                                              nlohmann::json::array()))
                m.system_dirs.push_back(
                    std::filesystem::weakly_canonical(base / d.get<std::string>()).generic_string());
    }
    if (m.std_source.empty())
        return fail("'" + path + "' has no `std` module");
    return cache.emplace(key, std::move(m)).first->second;
}

/* Usage requirements a target sees through depends_on (transitively):
 * include dirs from every dependency; defines/link flags only from Interface
 * (header-only / prebuilt package) targets, mirroring CMake INTERFACE semantics
 * so user static libs never leak private defines into consumers. */
struct Usage {
    std::vector<std::string> includes, defines, link_paths, link_libs;
    std::vector<std::string> system_includes, flags; /* flags: public_flags() of self + deps */
    std::vector<std::string> static_link_libs; /* from Interface deps marked static_link() */
    std::vector<std::string> gen_outputs; /* outputs of depends_on custom commands */
};

/* One walk per consumer; the dedupe sets live for the whole walk (rebuilding
 * them from `out` at every recursion level made deep graphs quadratic). */
class UsageWalk {
public:
    explicit UsageWalk(const TargetIndex& idx) : idx_(idx) {}

    Usage run(const ResolvedTarget& r) {
        visit(r);
        return std::move(out_);
    }

private:
    static void add(std::vector<std::string>& v, std::unordered_set<std::string>& seen, const std::string& x) {
        if (seen.insert(x).second)
            v.push_back(x);
    }

    void visit(const ResolvedTarget& r) {
        if (!visited_.insert(r.target).second)
            return;
        for (const auto& d : r.target->include_dirs())
            add(out_.includes, includes_, d);
        for (const auto& d : r.target->system_include_dirs())
            add(out_.system_includes, system_includes_, d);
        for (const auto& d : r.target->public_defines())
            add(out_.defines, defines_, d);
        for (const auto& f : r.target->public_flags())
            add(out_.flags, flags_, f);
        if (r.target->kind() == TargetKind::Interface ||
            r.target->kind() == TargetKind::ImportedLibrary) {
            for (const auto& d : r.target->defines())
                add(out_.defines, defines_, d);
            for (const auto& p : r.target->link_paths())
                add(out_.link_paths, link_paths_, p);
            auto& libs = r.target->static_link_enabled() ? out_.static_link_libs : out_.link_libs;
            for (const auto& l : r.target->link_libs())
                add(libs, link_libs_, l);
        }
        /* a custom command's outputs are implicit inputs of the consumer's
         * compile edges, and each output's directory is an include dir (-I) —
         * the codegen-header pattern */
        if (r.target->kind() == TargetKind::CustomCommand) {
            for (const auto& o : r.cmd_outputs) {
                add(out_.gen_outputs, gen_outputs_, o);
                std::string dir = std::filesystem::path(o).parent_path().generic_string();
                if (dir.empty())
                    dir = ".";
                add(out_.includes, includes_, dir);
            }
        }
        for (const Target* dep : r.target->deps())
            if (const auto it = idx_.find({r.subgraph, dep->name()}); it != idx_.end())
                visit(*it->second);
    }

    const TargetIndex& idx_;
    Usage out_;
    std::set<const Target*> visited_;
    std::unordered_set<std::string> includes_, system_includes_, defines_, flags_, link_paths_, link_libs_;
    std::unordered_set<std::string> gen_outputs_;
};


constexpr std::string_view obj_ext(CompilerFamily family) {
    return family == CompilerFamily::Msvc ? ".obj" : ".o";
}

} // namespace

/* Artifact naming follows the target OS (a zig/clang cross build to
 * windows-gnu still wants app.exe), the lib prefix/.lib suffix the family. */
std::string output_path_for(const Target& t, const std::filesystem::path& build_dir,
                            const std::string& triple_dir, const TargetTriple& triple) {
    /* the artifact basename: output_name() overrides the target name */
    const std::string name = t.output_name().empty() ? t.name() : t.output_name();
    const bool msvc = triple.family == CompilerFamily::Msvc;
    const bool windows = msvc || triple.os == Os::Windows;
    switch (t.kind()) {
    case TargetKind::Executable:
        return (build_dir / "bin" / triple_dir / (name + (windows ? ".exe" : ""))).generic_string();
    case TargetKind::StaticLibrary:
        return (build_dir / "lib" / triple_dir / (msvc ? name + ".lib" : "lib" + name + ".a")).generic_string();
    case TargetKind::SharedLibrary: {
        /* Windows has no rpath: a dll must sit next to the executables that
         * load it (bin/), only its import lib goes to lib/ (import_lib_path) */
        const std::string_view ext = windows ? ".dll" : triple.os == Os::MacOS ? ".dylib" : ".so";
        return (build_dir / (windows ? "bin" : "lib") / triple_dir /
                ((msvc ? name : "lib" + name) + std::string(ext))).generic_string();
    }
    case TargetKind::Interface:
    case TargetKind::ImportedLibrary:
        return {}; /* header-only / prebuilt: no built artifact */
    case TargetKind::CustomCommand:
        return {}; /* outputs are resolved separately (cmd_outputs) */
    }
    std::unreachable(); /* the switch covers every TargetKind */
}

/* Windows shared libraries come with an import lib in lib/ (the dll itself
 * lives in bin/); consumers link against the import lib, never the dll.
 * MSVC: <name>.lib, MinGW (zig/clang *-windows-gnu): lib<name>.dll.a. */
std::string import_lib_path(const Target& t, const std::filesystem::path& build_dir,
                            const std::string& triple_dir, const TargetTriple& triple) {
    const bool msvc = triple.family == CompilerFamily::Msvc;
    const std::string name = t.output_name().empty() ? t.name() : t.output_name();
    return (build_dir / "lib" / triple_dir /
            (msvc ? name + ".lib" : "lib" + name + ".dll.a")).generic_string();
}

Result<void> emit_manifest(const Project& proj, std::vector<ResolvedTarget>& resolved,
                          const std::filesystem::path& build_dir, NinjaWriter& w,
                          std::vector<std::string>* bmi_outputs) {

    TargetIndex by_name;
    for (const auto& r : resolved)
        by_name[{r.subgraph, r.target->name()}] = &r;

    /* std / std.compat edges: one pair per (triple dir, -std), emitted on first use */
    struct StdEntry {
        StdModule paths;
        StdManifest manifest;
        std::string flags;
        bool compat_emitted {};
    };
    std::map<std::string, StdEntry, std::less<>> std_modules;
    const auto std_for = [&](const ResolvedTarget& r, bool compat) -> Result<StdModule> {
        const std::string_view flag = std_module_flag(r.target->cpp_standard());
        const bool gcc = r.triple.family == CompilerFamily::Gcc;
        const bool clang_libstdcxx = !gcc && r.triple.stdlib != StdLib::Libcxx;
        const std::string config_flags =
            detail::bmi_config_flags(r.triple, r.target->hardening(), r.target->sanitizer(),
                                     r.target->lto());
        /* the BMI config flags (hardening/sanitizer/LTO) must match the
         * consumers', or clang rejects the module file — they key the std
         * build apart too. Percent-encode for the directory name: the
         * encoding is injective, so two different flag sets can never share
         * a std build (a plain space-collapsing rename is not). */
        std::string key_config;
        for (const char c : config_flags)
            if (c == '%')
                key_config += "%25";
            else if (c == ' ')
                key_config += "%20";
            else if (c == '/') /* one path component */
                key_config += "%2F";
            else
                key_config += c;
        std::string key = detail::triple_dir(r.triple) + "-" + std::string(flag.substr(5))
                        + (clang_libstdcxx ? "-libstdcxx" : "")
                        + (key_config.empty() ? "" : "-" + key_config);
        const auto emit = [&](const StdEntry& en, const std::string& src, const std::string& obj,
                              const std::string& pcm, std::string_view extra, std::vector<std::string> ins) {
            NinjaWriter::Edge e;
            e.outputs = {obj};
            e.implicit_outs = {pcm};
            if (bmi_outputs != nullptr)
                bmi_outputs->push_back(pcm);
            e.rule = gcc ? "compile_bmi_gcc" : "compile_bmi";
            e.inputs = {src};
            e.implicit_ins = std::move(ins);
            e.vars = {
                {"cxx", r.triple.compiler},
                {"flags", en.flags + std::string(extra)},
                {"bmi", pcm},
                {"depfile", obj + ".d"},
            };
            w.build(std::move(e));
        };
        auto it = std_modules.find(key);
        if (it == std_modules.end()) {
            auto man = discover_std_manifest(r.triple, flag);
            if (!man)
                return std::unexpected(man.error());
            const std::string dir = (build_dir / "std" / key).generic_string();
            if (auto mk = detail::make_dirs(dir); !mk)
                return std::unexpected(mk.error());
            StdEntry en;
            if (gcc) {
                /* GCC: the CMI path comes from the module mapper, not
                 * -fmodule-output; the map pins both std CMIs */
                en.paths = {dir + "/std.gcm", dir + "/std.o",
                            dir + "/std.compat.gcm", dir + "/std.compat.o"};
                const std::string map = dir + "/std.map";
                std::string body = "$root .\nstd " + en.paths.pcm + "\n";
                if (!man->compat_source.empty())
                    body += "std.compat " + en.paths.compat_pcm + "\n";
                if (auto wr = detail::write_file_if_changed(map, body); !wr)
                    return std::unexpected(wr.error());
                en.flags = std::string(flag) + " -fmodules -fmodule-mapper=" + map;
            } else {
                en.paths = {dir + "/std.pcm", dir + "/std.o", dir + "/std.compat.pcm",
                            dir + "/std.compat.o"};
                en.flags = std::string(flag)
                         + (clang_libstdcxx ? " -stdlib=libstdc++" : " -stdlib=libc++");
                /* -fPIC only where consumers get it (Windows targets don't;
                 * a mismatching PIC setting is another config check) */
                if (r.triple.os != Os::Windows)
                    en.flags += " -fPIC";
                en.flags += " -Wno-reserved-module-identifier";
                if (clang_libstdcxx)
                    /* libstdc++ names its module source std.cc (not .cppm), so
                     * clang needs -x c++-module to emit -fmodule-output=$bmi */
                    en.flags += " -Wno-include-angled-in-module-purview -x c++-module";
            }
            if (!config_flags.empty())
                en.flags += " " + config_flags;
            if (!gcc && !r.triple.target.empty())
                en.flags += " --target=" + r.triple.target;
            for (const auto& d : man->system_dirs) {
                if (!path_is_safe(std::filesystem::path(d)))
                    return std::unexpected(Error {
                        Error::Kind::Toolchain,
                        "the std module manifest has an unsafe system include dir '" + d + "'",
                    });
                en.flags += " -isystem \"" + d + "\"";
            }
            en.manifest = std::move(*man);
            emit(en, en.manifest.std_source, en.paths.obj, en.paths.pcm, "", {});
            it = std_modules.emplace(key, std::move(en)).first;
        }
        StdEntry& en = it->second;
        if (compat && !en.compat_emitted) {
            if (en.manifest.compat_source.empty())
                return std::unexpected(Error {
                    Error::Kind::Toolchain, "the std module manifest has no `std.compat` module",
                });
            /* GCC's mapper already routes std.compat's import of std, while
             * clang needs -fmodule-file=; BOTH need std's BMI/CMI as an
             * implicit input so samurai orders std before std.compat */
            emit(en, en.manifest.compat_source, en.paths.compat_obj, en.paths.compat_pcm,
                 gcc ? "" : " -fmodule-file=std=" + en.paths.pcm,
                 std::vector<std::string> {en.paths.pcm});
            en.compat_emitted = true;
        }
        return en.paths;
    };

    w.comment("generated by truss " + std::string(kVersion) + " — do not edit");
    w.var("ninja_required_version", "1.3");
    w.var("builddir", (build_dir / "ninja").generic_string());

    /* compiler cache (ccache/sccache): prefixed into compile commands rather
     * than ninja's RULE_LAUNCH_COMPILE special var — samurai support for it
     * is unverified, the command string always works. MSVC rules stay raw. */
    auto launcher = detail::resolve_launcher(proj.config());
    if (!launcher)
        return std::unexpected(launcher.error());
    /* ccache/sccache do not recognize `zig c++` as a compiler: no launcher
     * when any target compiles with zig (rules are shared by all targets) */
    if (std::ranges::any_of(resolved, [](const ResolvedTarget& r) { return detail::is_zig(r.triple); }))
        launcher->clear();
    /* double quotes work in both /bin/sh and cmd.exe (ninja's shell on
     * Windows); single quotes would break a spaced ccache path there */
    const std::string launch = launcher->empty()
        ? std::string {}
        : (launcher->find(' ') == std::string::npos ? *launcher : "\"" + *launcher + "\"") + " ";

    w.rule("compile_cxx", {
        {"command", launch + "$cxx $flags -MMD -MF $depfile -c $in -o $out"},
        {"deps", "gcc"},
        {"description", "CXX $in"},
    });
    w.rule("compile_c", {
        {"command", launch + "$cc $flags -MMD -MF $depfile -c $in -o $out"},
        {"deps", "gcc"},
        {"description", "CC $in"},
    });
    w.rule("compile_bmi", {
        /* no launcher: ccache's C++20 module (BMI) support is unreliable */
        {"command", "$cxx $flags -fmodule-output=$bmi -MMD -MF $depfile -c $in -o $out"},
        {"deps", "gcc"},
        {"description", "BMI $in"},
    });
    if (std::ranges::any_of(resolved, [](const ResolvedTarget& r) {
            return r.triple.family == CompilerFamily::Gcc
                && (!r.bmis.empty() || r.needs_std || r.needs_std_compat
                    || std::ranges::any_of(r.units, [](const auto& u) {
                           return !u.module_name.empty() || !u.imports.empty();
                       }));
        }))
        w.rule("compile_bmi_gcc", {
            /* GCC writes the CMI where the module mapper routes it (no
             * -fmodule-output; that flag is clang-only) */
            {"command", "$cxx $flags -MMD -MF $depfile -c $in -o $out"},
            {"deps", "gcc"},
            {"description", "BMI $in"},
        });
    w.rule("archive", {
        /* ar r never deletes unlisted members; remove $out first so renamed or
         * deleted sources cannot leave stale objects behind in the archive */
        {"command", "rm -f $out && $ar rcs $out $in"},
        {"description", "AR $out"},
    });
    if (std::ranges::any_of(resolved, [](const ResolvedTarget& r) { return !r.target->merged_libraries().empty(); }))
        w.rule("merge_archive", {
            /* combine several .a into one via an MRI script ($mri) on stdin;
             * GNU ar / llvm-ar / zig ar all accept -M */
            {"command", "$ar -M < $mri"},
            {"description", "AR(merge) $out"},
        });
    w.rule("link_exe", {
        {"command", "$cxx -o $out $in $flags $link"},
        {"description", "LINK $out"},
    });
    w.rule("link_shared", {
        /* $soname_flag: -Wl,-soname (ELF), -Wl,-install_name (macOS), -Wl,--out-implib (MinGW), "" (MSVC) */
        {"command", "$cxx -shared $soname_flag -o $out $in $flags $link"},
        {"description", "LINK $out"},
    });
    if (std::ranges::any_of(resolved, [](const ResolvedTarget& r) { return r.target->kind() == TargetKind::CustomCommand; }))
        w.rule("custom_command", {
            /* the command string is fully expanded per edge ($tool/$out/$in
             * placeholders resolved at emit time); rule bodies keep ninja
             * placeholders verbatim, so only $command/$out appear here */
            {"command", "$command"},
            {"description", "GEN $out"},
        });

    const bool any_msvc = std::ranges::any_of(resolved, [](const ResolvedTarget& r) {
        return r.triple.family == CompilerFamily::Msvc;
    });
    if (std::ranges::any_of(resolved, [](const ResolvedTarget& r) { return !r.target->pch().empty(); }))
        w.rule("compile_pch", {
            /* no launcher: ccache's PCH support is unreliable */
            {"command", "$cxx $flags -x c++-header -MMD -MF $depfile -c $in -o $out"},
            {"deps", "gcc"},
            {"description", "PCH $in"},
        });
    if (any_msvc) {
        /* header deps via /showIncludes: the vendored samurai parses these
         * lines (deps = msvc, see vendor/samurai TRUSS-VENDOR.txt) */
        w.var("msvc_deps_prefix", "Note: including file:");
        w.rule("compile_cxx_msvc", {
            {"command", "$cxx $flags /showIncludes /c /Fo$out $in"},
            {"deps", "msvc"},
            {"description", "CXX $in"},
        });
        w.rule("compile_c_msvc", {
            {"command", "$cc $flags /showIncludes /c /Fo$out $in"},
            {"deps", "msvc"},
            {"description", "CC $in"},
        });
        /* object lists go through response files: Windows command lines are short */
        w.rule("archive_msvc", {
            {"command", "$ar /NOLOGO /OUT:$out @$out.rsp"},
            {"rspfile", "$out.rsp"},
            {"rspfile_content", "$in"},
            {"description", "AR $out"},
        });
        w.rule("link_exe_msvc", {
            {"command", "$cxx $flags @$out.rsp /link /OUT:$out $link"},
            {"rspfile", "$out.rsp"},
            {"rspfile_content", "$in"},
            {"description", "LINK $out"},
        });
        w.rule("link_shared_msvc", {
            {"command", "$cxx /LD $flags @$out.rsp /link /OUT:$out $link"},
            {"rspfile", "$out.rsp"},
            {"rspfile_content", "$in"},
            {"description", "LINK $out"},
        });
    }

    /* static twins: a SharedLib reached (transitively) by a static_deps()
     * consumer also gets an archive over the same PIC objects — linked
     * statically there, no recompilation */
    {
        std::set<const Target*> twins, walked;
        const auto mark = [&](this const auto& self, const Target& t) -> void {
            for (const Target* dep : t.deps()) {
                if (!walked.insert(dep).second)
                    continue;
                if (dep->kind() == TargetKind::SharedLibrary)
                    twins.insert(dep);
                self(*dep);
            }
        };
        for (const auto& r : resolved)
            if (r.target->static_deps_enabled())
                mark(*r.target);
        for (auto& r : resolved)
            if (twins.contains(r.target)) {
                const std::string out_name =
                    r.target->output_name().empty() ? r.target->name() : r.target->output_name();
                r.static_twin = (build_dir / "lib" / detail::triple_dir(r.triple) /
                                 ("lib" + out_name + ".a")).generic_string();
            }
        /* check static_twin against all existing outputs (e.g., another static
         * library writing lib<name>.a in the same subgraph) */
        std::map<std::pair<std::string, std::string>, std::string, std::less<>> twin_check;
        for (const auto& r : resolved) {
            if (!r.output.empty())
                twin_check.try_emplace({r.subgraph, r.output}, r.target->name());
            if (!r.implib.empty())
                twin_check.try_emplace({r.subgraph, r.implib}, r.target->name());
        }
        for (const auto& r : resolved) {
            if (r.static_twin.empty())
                continue;
            const auto [it, inserted] =
                twin_check.try_emplace({r.subgraph, r.static_twin}, r.target->name());
            if (!inserted && it->second != r.target->name())
                return std::unexpected(Error {
                    Error::Kind::Config,
                    "targets '" + it->second + "' and '" + r.target->name() +
                        "' both write '" + r.static_twin + "' (static twin collision; pick distinct output_name() values)",
                });
        }
    }

    /* GCC finds a PCH only through the include search: the .gch must sit in
     * the FIRST -I directory containing the header. The target's own -I
     * dirs (inside usage.includes) usually contain the header too — without
     * a .gch next to it — so the PCH dir goes ahead of all of them (clang's
     * -include-pch names the file and is immune to the order). Multi-subgraph
     * builds scope PCH dirs by triple so subgraphs never collide. */
    const auto pch_dir_for = [&](const ResolvedTarget& rt) {
        return (rt.subgraph.empty()
                    ? (build_dir / "pch" / rt.target->name())
                    : (build_dir / "pch" / detail::triple_dir(rt.triple) / rt.target->name()))
            .generic_string();
    };

    /* Pre-pass: compute per-target usage/flags and collect every cold module
     * scan across ALL targets into one shared thread pool + scratch directory
     * so multi-target module builds do not serialize per target. */
    struct TargetPrep {
        Usage usage;
        detail::FlagSet cflags;
        std::string scan_flags;
        bool run_scan = false;
        ModulesMode mm = ModulesMode::Auto;
    };
    struct PendingScan {
        std::size_t ti;
        std::size_t ui;
        std::string key;
    };
    std::vector<TargetPrep> preps(resolved.size());
    std::vector<std::vector<Result<std::pair<std::vector<std::string>, std::vector<std::string>>>>> scanned(
        resolved.size());
    std::vector<PendingScan> pending;
    const std::filesystem::path cache_dir = build_dir / "scan-cache";
    const std::string cwd_str = proj.cwd().generic_string();

    for (std::size_t ti = 0; ti < resolved.size(); ++ti) {
        auto& r = resolved[ti];
        const Target& t = *r.target;
        if (t.kind() == TargetKind::CustomCommand || t.kind() == TargetKind::Interface
            || t.kind() == TargetKind::ImportedLibrary)
            continue;
        const bool msvc = r.triple.family == CompilerFamily::Msvc;
        const bool pic = t.pic() || t.kind() != TargetKind::Executable;
        if (msvc && t.static_deps_enabled())
            return std::unexpected(Error {
                Error::Kind::Config, "target '" + t.name() + "': static_deps() is not supported on MSVC targets yet",
            });

        Usage usage = UsageWalk(by_name).run(r);

        std::vector<std::string> defines = t.defines();
        defines.insert(defines.end(), usage.defines.begin(), usage.defines.end());

        std::vector<std::string> includes = usage.includes;
        if (r.triple.family == CompilerFamily::Gcc && !t.pch().empty())
            includes.insert(includes.begin(), pch_dir_for(r));

        /* public flags (self + deps) first, so the target's private flags() win */
        std::string user_flags;
        for (const auto& f : usage.flags)
            user_flags.append(f).push_back(' ');
        user_flags += t.flags();

        auto cflags = detail::build_flags(r.triple, proj.mode(), t.cpp_standard(), t.warnings(),
                                          t.debug_info(), t.optimization(), t.sanitizer(), t.lto(),
                                          t.hardening(), pic, defines, includes, user_flags,
                                          usage.system_includes, t.c_standard(), t.c_flags(),
                                          t.symbols_hidden());
        if (!cflags)
            return std::unexpected(cflags.error());

        TargetPrep& prep = preps[ti];
        prep.usage = std::move(usage);
        prep.cflags = std::move(*cflags);
        prep.scan_flags = prep.cflags.compile;
        /* include the raw PCH header during scanning so macros defined in the
         * PCH gate module imports accurately (the compiled .pch/.gch does not
         * exist yet at configure time) */
        if (!t.pch().empty() && !msvc) {
            std::error_code pch_ec;
            if (std::filesystem::exists(proj.cwd() / t.pch(), pch_ec))
                prep.scan_flags += " -include " + std::filesystem::path(t.pch()).generic_string();
        }

        /* Authoritative import lists via the compiler's p1689 output (parallel;
         * ~10 ms per TU). Manual demands it; Auto (the default — Default
         * resolves to Auto here) uses it whenever the toolchain can run it —
         * clang via clang-scan-deps (not zig: its two-token driver is
         * unparseable), GCC via -fdeps-format=p1689r5 — and falls back to the
         * hand-rolled lexer scan otherwise. */
        const bool has_clang_scan_deps =
            r.triple.family == CompilerFamily::Clang && !detail::is_zig(r.triple)
            && detail::find_clang_scan_deps(r.triple.compiler).has_value();
        const bool scan_deps_usable =
            has_clang_scan_deps || r.triple.family == CompilerFamily::Gcc;
        const ModulesMode mm = t.modules_mode() == ModulesMode::Default
                                   ? ModulesMode::Auto
                                   : t.modules_mode();
        if (mm == ModulesMode::Manual || (mm == ModulesMode::Auto && scan_deps_usable)) {
            if (mm == ModulesMode::Manual) {
                if (r.triple.family != CompilerFamily::Clang && r.triple.family != CompilerFamily::Gcc)
                    return std::unexpected(Error {
                        Error::Kind::Config,
                        "modules_mode(Manual) requires a clang- or GCC-family compiler (p1689 scanning)",
                    });
                if (r.triple.family == CompilerFamily::Clang && !has_clang_scan_deps)
                    return std::unexpected(Error {
                        Error::Kind::Toolchain, "modules_mode(Manual): clang-scan-deps not found on PATH",
                    });
            }
            prep.run_scan = true;
            prep.mm = mm;
            scanned[ti].resize(r.units.size());
            /* unchanged TUs are served from build/<mode>/scan-cache/ instead of
             * paying ~10 ms each through the compiler: the key covers the cwd,
             * source, compiler binary identity and the exact flag string, and
             * a hit additionally requires the source's (mtime, size) to match */
            for (std::size_t ui = 0; ui < r.units.size(); ++ui) {
                /* no `import`/`module` anywhere in the raw text: no compiler
                 * scan can find anything (the keywords cannot be
                 * macro-generated), so do not even ask. Conservative on
                 * purpose — a keyword inside a comment or string literal only
                 * costs one scan. */
                if (!r.units[ui].mentions_module_syntax) {
                    scanned[ti][ui] = std::pair<std::vector<std::string>, std::vector<std::string>> {};
                    detail::scan_cache_note_skipped();
                    continue;
                }
                std::string key = detail::scan_cache_key(cwd_str, r.triple.compiler,
                                                         prep.scan_flags, r.units[ui].path);
                if (auto hit = detail::scan_cache_lookup(cache_dir, key, r.units[ui].path);
                    hit && hit->has_value()) {
                    scanned[ti][ui] = std::move(**hit);
                    continue;
                }
                pending.push_back({ti, ui, std::move(key)});
            }
        }
    }

    /* Parallel compiler-scan pool (<=8 threads, shared across all targets):
     * scratch is declared before pool so jthreads join before it is removed. */
    if (!pending.empty()) {
        const std::size_t nthreads = std::min<std::size_t>(pending.size(), 8);
        /* create scratch dir ONLY when cold scans actually run: a
         * 100% cache-hit no-op build avoids mkdtemp/rmdir */
        const os::temp_scope scratch;
        if (!scratch.valid())
            return std::unexpected(Error {
                Error::Kind::Io, "cannot create scan-deps scratch directory",
            });
        std::vector<std::jthread> pool;
        for (std::size_t wi = 0; wi < nthreads; ++wi)
            pool.emplace_back([&, wi] {
                for (std::size_t j = wi; j < pending.size(); j += nthreads) {
                    const auto& job = pending[j];
                    const auto& r = resolved[job.ti];
                    const auto& u = r.units[job.ui];
                    /* capture (mtime, size) BEFORE scanning so a mid-scan
                     * edit never stamps its new mtime onto a stale scan */
                    const auto pre_stat = detail::scan_cache_stat(u.path);
                    auto res = detail::scan_deps_requires(
                        r.triple.compiler, preps[job.ti].scan_flags, u.path, proj.cwd(),
                        scratch.path());
                    if (res)
                        /* an optimization: a read-only build dir must not
                         * fail the build, so the store result is ignored */
                        static_cast<void>(detail::scan_cache_store(
                            cache_dir, job.key, u.path, res->first, res->second, pre_stat));
                    scanned[job.ti][job.ui] = std::move(res);
                }
            });
        /* jthread destructors join at scope end */
    }

    for (std::size_t ti = 0; ti < resolved.size(); ++ti) {
        auto& r = resolved[ti];
        const Target& t = *r.target;
        /* custom command: one edge with every output; the used tool and the
         * depends_on file inputs are explicit inputs (built first, and a
         * tool/input change re-runs the command) */
        if (t.kind() == TargetKind::CustomCommand) {
            const auto& cc = static_cast<const CustomCommand&>(t);
            std::vector<std::string> file_inputs;
            for (const Target* dep : t.deps()) {
                if (dep->kind() == TargetKind::Interface)
                    continue; /* header-only: no file to feed the command */
                const auto it = by_name.find({r.subgraph, dep->name()});
                if (it == by_name.end())
                    return std::unexpected(Error {
                        Error::Kind::Config,
                        "custom command '" + t.name() + "' depends on unknown target '" + dep->name() + "'",
                    });
                if (dep->kind() == TargetKind::CustomCommand)
                    file_inputs.insert(file_inputs.end(), it->second->cmd_outputs.begin(),
                                       it->second->cmd_outputs.end());
                else if (dep->kind() == TargetKind::ImportedLibrary)
                    file_inputs.insert(file_inputs.end(), dep->import_archives().begin(),
                                       dep->import_archives().end());
                else if (!it->second->output.empty())
                    file_inputs.push_back(it->second->output);
            }
            std::string tool_path;
            if (const Target* tool = cc.used_tool(); tool != nullptr) {
                const auto it = by_name.find({r.subgraph, tool->name()});
                if (it == by_name.end() || it->second->output.empty())
                    return std::unexpected(Error {
                        Error::Kind::Config,
                        "custom command '" + t.name() + "': uses('" + tool->name() +
                            "') is not an executable target of this build",
                    });
                tool_path = it->second->output;
            }
            /* expand $tool/$out/$in per token; remaining '$' in the value is
             * escaped by NinjaWriter and reaches the shell verbatim */
            const std::string out_joined = join_spaced(r.cmd_outputs);
            const std::string in_joined = join_spaced(file_inputs);
            std::string command;
            for (const auto& tok : cc.command_tokens()) {
                std::string expanded = tok;
                replace_all(expanded, "$tool", tool_path);
                replace_all(expanded, "$out", out_joined);
                replace_all(expanded, "$in", in_joined);
                if (!command.empty())
                    command += ' ';
                command += expanded;
            }
            NinjaWriter::Edge e;
            e.outputs = r.cmd_outputs;
            e.rule = "custom_command";
            e.inputs = std::move(file_inputs);
            if (!tool_path.empty())
                e.inputs.push_back(tool_path);
            e.vars = {{"command", std::move(command)}};
            w.build(std::move(e));
            continue;
        }
        /* header-only and imported-prebuilt targets contribute usage
         * requirements (via collect_usage) but produce no artifact and no edges */
        if (t.kind() == TargetKind::Interface || t.kind() == TargetKind::ImportedLibrary)
            continue;
        const bool msvc = r.triple.family == CompilerFamily::Msvc;
        const TargetPrep& prep = preps[ti];
        const Usage& usage = prep.usage;
        const detail::FlagSet* cflags = &prep.cflags;

        if (prep.run_scan) {
            for (std::size_t i = 0; i < r.units.size(); ++i) {
                if (!scanned[ti][i]) {
                    if (prep.mm == ModulesMode::Manual)
                        return std::unexpected(scanned[ti][i].error());
                    /* Auto: scan-deps preprocesses, so a TU that includes a
                     * not-yet-generated header (the codegen pattern) cannot be
                     * scanned — fall back to this unit's heuristic import list */
                    log::warn("the module scan failed for '" + r.units[i].path + "' ("
                              + scanned[ti][i].error().message
                              + "); falling back to the heuristic module scan");
                    continue;
                }
                r.units[i].imports = std::move(scanned[ti][i]->first);
                r.units[i].header_imports = std::move(scanned[ti][i]->second);
            }
            /* recompute std requirements from the authoritative compiler scan
             * (macro-gated or line-spliced `import std;` may differ from the
             * heuristic text scan) */
            r.needs_std = false;
            r.needs_std_compat = false;
            for (const auto& u : r.units) {
                r.needs_std |= std::ranges::find(u.imports, std::string_view("std")) != u.imports.end();
                r.needs_std_compat |= std::ranges::find(u.imports, std::string_view("std.compat")) != u.imports.end();
            }
        }

        if (r.needs_std || r.needs_std_compat) {
            const bool clang_ok = r.triple.family == CompilerFamily::Clang && !detail::is_zig(r.triple);
            const bool gcc_ok = r.triple.family == CompilerFamily::Gcc;
            if (!clang_ok && !gcc_ok)
                return std::unexpected(Error {
                    Error::Kind::Config,
                    "target '" + t.name() + "' uses `import std;`, which needs clang (libc++ or "
                    "libstdc++ 15+) or GCC 15+;\n"
                    "  correct:   proj.configure(Config().toolchain(truss::Toolchain::LLVM))\n"
                    "  correct:   proj.configure(Config().toolchain(truss::Toolchain::GCC))\n"
                    "  incorrect: compiler '" + r.triple.compiler + "' (zig and MSVC do not provide "
                    "a buildable std module)",
                });
            if (t.cpp_standard() != CppStandard::Default && t.cpp_standard() < CppStandard::Cpp23)
                return std::unexpected(Error {
                    Error::Kind::Config,
                    "target '" + t.name() + "': `import std;` requires -std=c++23 or later "
                    "(cpp_standard(CppStandard::Cpp23))",
                });
        }

        /* header-unit imports have no BMI wiring (truss builds no header-unit
         * CMIs and the compilers' scanners do not report them reliably): say
         * so clearly instead of failing opaquely inside the compiler */
        for (const auto& u : r.units)
            if (!u.header_imports.empty())
                return std::unexpected(Error {
                    Error::Kind::Config,
                    "'" + u.path + "' imports the header unit '" + u.header_imports.front() +
                        "': truss does not support header units (the compilers' dependency "
                        "scanners cannot report them reliably yet);\n"
                        "  use #include for it instead — macros do not cross module "
                        "boundaries, so this is almost always equivalent",
                    std::filesystem::path(u.path),
                });

        /* precompiled header: one generation edge; every C++ object of this
         * target depends on it and carries the use-flag. GCC finds the .gch
         * through -I + -include <base>; clang takes -include-pch directly. */
        std::string pch_out, pch_flag;
        if (!t.pch().empty()) {
            if (msvc)
                return std::unexpected(Error {
                    Error::Kind::Config, "pch() is not yet supported on MSVC targets", std::filesystem::path(t.pch()),
                });
            const std::filesystem::path hdr = t.pch();
            std::error_code pch_ec;
            if (!std::filesystem::exists(proj.cwd() / hdr, pch_ec))
                return std::unexpected(Error {Error::Kind::Config, "pch: header not found", hdr});
            const std::string base = hdr.filename().generic_string();
            const std::string pch_dir = pch_dir_for(r);
            if (r.triple.family == CompilerFamily::Gcc) {
                pch_out = pch_dir + "/" + base + ".gch";
                /* the -I<pch_dir> is emitted ahead of every other -I (see the
                 * includes assembly above); here only the forced inclusion */
                pch_flag = "-include " + base;
            } else {
                pch_out = pch_dir + "/" + base + ".pch";
                pch_flag = "-include-pch " + pch_out;
            }
            NinjaWriter::Edge pe;
            pe.outputs = {pch_out};
            pe.rule = "compile_pch";
            pe.inputs = {hdr.generic_string()};
            pe.vars = {
                {"cxx", r.triple.compiler},
                {"flags", cflags->compile},
                {"depfile", pch_out + ".d"},
            };
            w.build(std::move(pe));
        }

        /* BMIs visible to this target: own + transitive depends_on */
        std::map<std::string, std::string, std::less<>> bmis;
        std::map<std::string, std::vector<std::string>, std::less<>> module_imports;
        std::set<const Target*> seen;
        collect_bmis(r, by_name, bmis, module_imports, seen);

        /* std / std.compat resolve like any other module */
        StdModule std_mod;
        if (r.needs_std || r.needs_std_compat) {
            auto sm = std_for(r, r.needs_std_compat);
            if (!sm)
                return std::unexpected(sm.error());
            std_mod = std::move(*sm);
            bmis["std"] = std_mod.pcm;
            module_imports["std"] = {};
            if (r.needs_std_compat) {
                bmis["std.compat"] = std_mod.compat_pcm;
                module_imports["std.compat"] = {"std"}; /* re-exports std */
            }
        }

        /* GCC modules: a module-mapper file pins every module this target
         * touches (own BMIs, transitively imported ones, std) to its CMI path;
         * GCC reads and writes CMIs through it ($root = the process cwd, which
         * is the project root for every samurai command). */
        const bool gcc_modules = r.triple.family == CompilerFamily::Gcc
            && std::ranges::any_of(r.units, [](const auto& u) {
                   return !u.module_name.empty() || !u.imports.empty();
               });
        std::string gcc_mod_flags;
        if (gcc_modules) {
            const std::string map_dir =
                (build_dir / "modmap" / detail::triple_dir(r.triple)).generic_string();
            if (auto mk = detail::make_dirs(map_dir); !mk)
                return std::unexpected(mk.error());
            const std::string map = map_dir + "/" + t.name() + ".map";
            std::string body = "$root .\n"; /* paths below are project-root relative */
            for (const auto& [name, path] : bmis)
                body += name + " " + path + "\n";
            if (auto wr = detail::write_file_if_changed(map, body); !wr)
                return std::unexpected(wr.error());
            gcc_mod_flags = "-fmodules -fmodule-mapper=" + map;
        }

        std::map<std::string_view, const detail::ModuleUnitInfo*> unit_by_path;
        for (const auto& u : r.units)
            unit_by_path[std::string_view(u.path)] = &u;
        const auto unit_for = [&](const std::string& src) -> const detail::ModuleUnitInfo* {
            const auto it = unit_by_path.find(src);
            return it == unit_by_path.end() ? nullptr : it->second;
        };

        /* compile units: plain sources, or unity batch TUs that #include them
         * (module units never batched). A batch needs the union of every
         * member's BMI wiring, so imports are merged at generation time. */
        struct CxxUnit {
            std::string path;
            std::string imp_flags;
            std::vector<std::string> imp_ins;
        };
        std::vector<CxxUnit> cxx_units;
        const auto merge_imports = [&](std::span<const std::string> members) -> Result<CxxUnit> {
            CxxUnit unit;
            std::set<std::string> seen; /* dedupe bmi paths across members */
            for (const auto& m : members) {
                const detail::ModuleUnitInfo* u = unit_for(m);
                if (!u)
                    return std::unexpected(Error {
                        Error::Kind::Internal, "no scanned unit info for '" + m + "'", std::filesystem::path(m),
                    });
                auto imp = detail::resolve_module_imports(*u, bmis, module_imports);
                if (!imp)
                    return std::unexpected(imp.error());
                /* imp->first is space-joined -fmodule-file=NAME=PATH tokens,
                 * imp->second the same BMIs as dep paths (parallel order):
                 * scan the string_view directly without allocating a token vector */
                std::string_view fs = imp->first;
                for (std::size_t i = 0; i < imp->second.size(); ++i) {
                    std::string_view tok;
                    if (!fs.empty()) {
                        const auto sp = fs.find(' ');
                        tok = fs.substr(0, sp == std::string_view::npos ? fs.size() : sp);
                        fs = sp == std::string_view::npos ? std::string_view {} : fs.substr(sp + 1);
                    }
                    if (!seen.insert(imp->second[i]).second)
                        continue;
                    unit.imp_ins.push_back(imp->second[i]);
                    if (!tok.empty()) {
                        if (!unit.imp_flags.empty())
                            unit.imp_flags += ' ';
                        unit.imp_flags += tok;
                    }
                }
            }
            return unit;
        };
        if (t.unity() && !r.cxx_sources.empty()) {
            const std::string unity_dir =
                (r.subgraph.empty()
                     ? (build_dir / "unity" / t.name())
                     : (build_dir / "unity" / detail::triple_dir(r.triple) / t.name()))
                    .generic_string();
            if (auto r2 = detail::make_dirs(unity_dir); !r2)
                return std::unexpected(r2.error());
            constexpr size_t kBatch = 16;
            for (size_t begin = 0; begin < r.cxx_sources.size(); begin += kBatch) {
                const size_t end = std::min(begin + kBatch, r.cxx_sources.size());
                const std::span<const std::string> members(r.cxx_sources.data() + begin,
                                                           end - begin);
                auto unit = merge_imports(members);
                if (!unit)
                    return std::unexpected(unit.error());
                std::string body = "/* truss unity batch for target '" + t.name() + "' */\n";
                for (const auto& m : members)
                    body += "#include \"" + (proj.cwd() / m).generic_string() + "\"\n";
                const std::string gen = unity_dir + "/unity_" + std::to_string(begin / kBatch) + ".cpp";
                if (auto r2 = detail::write_file_if_changed(gen, body); !r2)
                    return std::unexpected(r2.error());
                unit->path = gen;
                cxx_units.push_back(std::move(*unit));
            }
        } else {
            for (const auto& src : r.cxx_sources) {
                auto unit = merge_imports(std::span<const std::string> {&src, 1});
                if (!unit)
                    return std::unexpected(unit.error());
                unit->path = src;
                cxx_units.push_back(std::move(*unit));
            }
        }

        /* compile edges */
        std::vector<std::string> objects;
        for (const auto& b : r.bmis) {
            const detail::ModuleUnitInfo* u = unit_for(b.source);
            if (!u)
                return std::unexpected(Error {
                    Error::Kind::Internal, "no scanned unit info for '" + b.source + "'",
                    std::filesystem::path(b.source),
                });
            auto imp = detail::resolve_module_imports(*u, bmis, module_imports);
            if (!imp)
                return std::unexpected(imp.error());
            NinjaWriter::Edge e;
            e.outputs = {b.object};
            /* the BMI is produced alongside the object: declare it as an
             * implicit output so samu can order consumers against it */
            e.implicit_outs = {b.bmi_path};
            if (bmi_outputs != nullptr)
                bmi_outputs->push_back(b.bmi_path);
            e.rule = gcc_modules ? "compile_bmi_gcc" : "compile_bmi";
            e.inputs = {b.source};
            e.implicit_ins = imp->second;
            /* generated files from depends_on custom commands: order-only, so
             * the command runs before this compile (the depfile then tracks
             * the generated header for incremental rebuilds) */
            e.order_only_ins = usage.gen_outputs;
            std::string flags = cflags->compile;
            if (!gcc_mod_flags.empty())
                flags += " " + gcc_mod_flags; /* -fmodules + the mapper; GCC takes no -fmodule-file */
            if (!gcc_modules && !imp->first.empty())
                flags += " " + imp->first;
            e.vars = {
                {"cxx", r.triple.compiler},
                {"flags", std::move(flags)},
                {"bmi", b.bmi_path},
                {"depfile", b.object + ".d"},
            };
            w.build(e);
            objects.push_back(b.object);
        }
        for (const auto& unit : cxx_units) {
            const std::string obj = r.objdir + "/" + unit.path + obj_ext(r.triple.family);
            NinjaWriter::Edge e;
            e.outputs = {obj};
            e.rule = msvc ? "compile_cxx_msvc" : "compile_cxx";
            e.inputs = {unit.path};
            e.implicit_ins = unit.imp_ins;
            if (!pch_out.empty())
                e.implicit_ins.push_back(pch_out);
            e.order_only_ins = usage.gen_outputs;
            std::string flags = cflags->compile;
            if (!gcc_mod_flags.empty())
                flags += " " + gcc_mod_flags; /* module imports resolve via the mapper */
            if (!gcc_modules && !unit.imp_flags.empty())
                flags += " " + unit.imp_flags;
            if (!pch_flag.empty())
                flags += " " + pch_flag;
            e.vars = {
                {"cxx", r.triple.compiler},
                {"flags", std::move(flags)},
            };
            if (!msvc)
                e.vars.emplace_back("depfile", obj + ".d");
            w.build(e);
            objects.push_back(obj);
        }
        const std::string cc = detail::c_driver(r.triple.compiler);
        for (const auto& src : r.c_sources) {
            const std::string obj = r.objdir + "/" + src + obj_ext(r.triple.family);
            NinjaWriter::Edge e;
            e.outputs = {obj};
            e.rule = msvc ? "compile_c_msvc" : "compile_c";
            e.inputs = {src};
            e.order_only_ins = usage.gen_outputs;
            e.vars = {
                {"cc", cc},
                {"flags", cflags->compile_c},
            };
            if (!msvc)
                e.vars.emplace_back("depfile", obj + ".d");
            w.build(e);
            objects.push_back(obj);
        }

        /* dependency outputs (static archives / shared libs), transitive via
         * depends_on. Post-order walk, then reversed: every archive lands to
         * the right of everything that consumes it and to the left of
         * everything that provides it (GNU ld resolves left to right), no
         * matter which depends_on() edge reached a shared provider first. */
        std::vector<std::string> dep_outputs;
        std::set<std::string> import_rpath_dirs; /* imported .so/.dylib directories */
        bool has_shared_dep = false;
        const bool static_consumer = t.static_deps_enabled();
        std::set<const Target*> dep_seen {&t};
        std::vector<const ResolvedTarget*> dep_order; /* post-order: providers before consumers */
        auto collect_dep_order = [&](this auto&& self, const Target& d) -> Result<void> {
            for (const Target* dep : d.deps()) {
                if (!dep_seen.insert(dep).second)
                    continue;
                /* header-only: no artifact to link; custom-command outputs are
                 * implicit compile inputs + include dirs, never link inputs */
                if (dep->kind() == TargetKind::Interface ||
                    dep->kind() == TargetKind::CustomCommand)
                    continue;
                const auto it = by_name.find({r.subgraph, dep->name()});
                if (it == by_name.end())
                    return std::unexpected(Error {
                        Error::Kind::Config,
                        "target '" + d.name() + "' depends on unknown target '" + dep->name() + "'",
                    });
                if (auto sub = self(*dep); !sub)
                    return std::unexpected(sub.error());
                dep_order.push_back(it->second);
            }
            return {};
        };
        if (auto sub = collect_dep_order(t); !sub)
            return std::unexpected(sub.error());
        /* consumers before providers on the link line; each dep's own archive
         * list keeps its given order */
        for (const ResolvedTarget* dep : std::views::reverse(dep_order)) {
            if (dep->target->kind() == TargetKind::ImportedLibrary) {
                /* prebuilt files land on the link line verbatim, ordered
                 * with the dep walk like built artifacts; an imported
                 * shared object needs an rpath to its directory */
                for (const auto& a : dep->target->import_archives()) {
                    dep_outputs.push_back(a);
                    const std::string fname = std::filesystem::path(a).filename().generic_string();
                    const std::string dir = std::filesystem::path(a).parent_path().generic_string();
                    if ((fname.ends_with(".so") || fname.contains(".so.") || fname.ends_with(".dylib"))
                        && !dir.empty()) /* a bare filename sits in the cwd: no rpath */
                        import_rpath_dirs.insert(dir);
                }
            } else if (dep->target->kind() != TargetKind::SharedLibrary)
                dep_outputs.push_back(dep->output);
            /* MSVC links against a dll's import lib, never the dll;
             * static_deps() consumers link a shared lib's static twin */
            else if (static_consumer)
                dep_outputs.push_back(dep->static_twin);
            else {
                dep_outputs.push_back(dep->implib.empty() ? dep->output : dep->implib);
                has_shared_dep = true;
            }
        }

        /* std.o defines the module initializer: link it exactly once per
         * artifact, never inside an archive (a second copy is a duplicate
         * definition). Dependencies reached through a shared lib carry their
         * own copy. */
        std::vector<std::string> std_objects;
        if (t.kind() != TargetKind::StaticLibrary) {
            bool want_std = r.needs_std || r.needs_std_compat, want_compat = r.needs_std_compat;
            std::set<const Target*> std_seen {&t};
            auto walk = [&](this auto&& self, const Target& d) -> void {
                for (const Target* dep : d.deps()) {
                    if (!std_seen.insert(dep).second)
                        continue;
                    const auto it = by_name.find({r.subgraph, dep->name()});
                    if (it == by_name.end())
                        continue;
                    if (dep->kind() == TargetKind::SharedLibrary && !static_consumer)
                        continue;
                    want_std |= it->second->needs_std || it->second->needs_std_compat;
                    want_compat |= it->second->needs_std_compat;
                    self(*dep);
                }
            };
            walk(t);
            if (want_std) {
                auto sm = std_for(r, want_compat);
                if (!sm)
                    return std::unexpected(sm.error());
                std_objects.push_back(sm->obj);
                if (want_compat)
                    std_objects.push_back(sm->compat_obj);
            }
        }

        if (t.kind() == TargetKind::StaticLibrary && !t.merged_libraries().empty()) {
            /* merged archive: combine the listed static libraries (and any own
             * objects) into one .a via an `ar -M` MRI script. */
            if (msvc)
                return std::unexpected(Error {
                    Error::Kind::Config,
                    "target '" + t.name() + "': merge() (ar -M) is not supported for MSVC targets",
                });
            std::vector<std::string> inputs = std::move(objects);
            std::string script = "CREATE " + r.output + "\n";
            for (const auto& obj : inputs)
                script += "ADDMOD " + obj + "\n";
            /* detect self-merge or merge cycles up front with a clear Config error */
            {
                std::set<const Target*> visiting {&t};
                auto check_cycle = [&](this auto&& self, const Target& cur) -> Result<void> {
                    for (const Target* m : cur.merged_libraries()) {
                        if (visiting.contains(m))
                            return std::unexpected(Error {
                                Error::Kind::Config,
                                "target '" + t.name() + "': merge() cycle involving '" + m->name() + "'",
                            });
                        visiting.insert(m);
                        if (auto sub = self(*m); !sub)
                            return sub;
                        visiting.erase(m);
                    }
                    return {};
                };
                if (auto cyc = check_cycle(t); !cyc)
                    return cyc;
            }
            for (const Target* m : t.merged_libraries()) {
                const auto it = by_name.find({r.subgraph, m->name()});
                if (it == by_name.end() || m->kind() != TargetKind::StaticLibrary)
                    return std::unexpected(Error {
                        Error::Kind::Config,
                        "target '" + t.name() + "': merge('" + m->name() + "') must name a static library "
                        "that is part of this build",
                    });
                if (it->second->triple.target != r.triple.target)
                    return std::unexpected(Error {
                        Error::Kind::Config,
                        "target '" + t.name() + "': cannot merge('" + m->name() +
                            "') built for a different target triple (ABI mismatch)",
                    });
                script += "ADDLIB " + it->second->output + "\n";
                inputs.push_back(it->second->output);
            }
            script += "SAVE\nEND\n";
            const std::string mri_dir = (build_dir / "mri" / detail::triple_dir(r.triple)).generic_string();
            if (auto mk = detail::make_dirs(mri_dir); !mk)
                return std::unexpected(mk.error());
            const std::string mri = mri_dir + "/" + t.name() + ".mri";
            if (auto wr = detail::write_file_if_changed(mri, script); !wr)
                return std::unexpected(wr.error());
            NinjaWriter::Edge e;
            e.outputs = {r.output};
            e.rule = "merge_archive";
            e.inputs = std::move(inputs);
            e.implicit_ins = {mri};
            e.vars = {{"ar", r.triple.ar}, {"mri", mri}};
            w.build(std::move(e));
        } else if (t.kind() == TargetKind::StaticLibrary) {
            NinjaWriter::Edge e;
            e.outputs = {r.output};
            e.rule = msvc ? "archive_msvc" : "archive";
            e.inputs = std::move(objects);
            e.vars = {{"ar", r.triple.ar}};
            w.build(std::move(e));
        } else {
            std::vector<std::string> extra_link;
            if (has_shared_dep && !msvc && r.triple.os != Os::Windows) {
                /* exe lives in bin/<tdir> (build tree) or <prefix>/bin (installed),
                 * shared libs in lib/<tdir> or <prefix>/lib;
                 * single-quote $ORIGIN so the shell passes it through to ld.
                 * (Windows has no rpath: dlls are found next to the exe.) */
                const std::string origin = r.triple.os == Os::MacOS ? "@loader_path" : "'$ORIGIN'";
                extra_link.push_back("-Wl,-rpath," + origin + "/../../lib/" + detail::triple_dir(r.triple));
                extra_link.push_back("-Wl,-rpath," + origin + "/../lib");
                if (t.kind() == TargetKind::SharedLibrary)
                    extra_link.push_back("-Wl,-rpath," + origin);
            }
            /* imported shared objects live wherever they were built — point
             * the consumer at their directory (ELF / Mach-O runpath) */
            for (const auto& dir : import_rpath_dirs)
                extra_link.push_back("-Wl,-rpath," + dir);
            std::vector<std::string> link_paths = t.link_paths();
            link_paths.insert(link_paths.end(), usage.link_paths.begin(), usage.link_paths.end());
            /* static_deps() routes every library through -Bstatic except the C
             * runtime family; static_link() Interface deps always do */
            std::vector<std::string> link_libs, static_libs;
            const auto route = [&](const std::string& lib, bool want_static) {
                (want_static && !detail::is_runtime_lib(lib) ? static_libs : link_libs).push_back(lib);
            };
            for (const auto& l : t.link_libs()) route(l, static_consumer);
            for (const auto& l : usage.link_libs) route(l, static_consumer);
            for (const auto& l : usage.static_link_libs) route(l, true);
            /* Pure-C targets (no C++ units, no std module, no C++ or imported
             * deps) link through the C driver ($cc) without -stdlib=... so they
             * never pull in the C++ driver or emit unused -stdlib warnings. */
            const bool c_only = !msvc && r.units.empty() && !r.c_sources.empty() && std_objects.empty()
                && std::ranges::none_of(dep_order, [](const ResolvedTarget* d) {
                       return d->target->kind() == TargetKind::ImportedLibrary
                           || !d->units.empty() || d->needs_std || d->needs_std_compat;
                   });
            TargetTriple link_triple = r.triple;
            if (c_only)
                link_triple.stdlib = StdLib::Default;
            auto link_res = detail::link_flags(link_triple, proj.mode(), t.debug_info(), t.sanitizer(),
                                               t.lto(), t.hardening(), link_paths, link_libs,
                                               t.frameworks(),
                                               t.framework_paths(), t.linker_flags(),
                                               static_libs, t.static_stdlib());
            if (!link_res)
                return std::unexpected(link_res.error());
            std::string link = link_res->linker;
            for (const auto& x : extra_link) link += " " + x;

            const bool shared = t.kind() == TargetKind::SharedLibrary;
            if (!r.static_twin.empty()) {
                /* the twin archives this target's own objects only: its deps'
                 * artifacts reach the consumer's link through the dep walk */
                NinjaWriter::Edge twin;
                twin.outputs = {r.static_twin};
                twin.rule = "archive";
                twin.inputs = objects;
                twin.vars = {{"ar", r.triple.ar}};
                w.build(std::move(twin));
            }
            if (shared && msvc) /* link.exe defaults the import lib next to the dll (bin/) */
                link += " /IMPLIB:\"" + r.implib + "\"";
            NinjaWriter::Edge e;
            e.outputs = {r.output};
            e.rule = msvc ? (shared ? "link_shared_msvc" : "link_exe_msvc")
                          : (shared ? "link_shared" : "link_exe");
            e.inputs = std::move(objects);
            e.inputs.insert(e.inputs.end(), std::make_move_iterator(std_objects.begin()),
                            std::make_move_iterator(std_objects.end()));
            /* samu's $in only carries explicit inputs, so dependency artifacts
             * (archives / shared libs) must be explicit, after the objects. */
            e.inputs.insert(e.inputs.end(), std::make_move_iterator(dep_outputs.begin()),
                            std::make_move_iterator(dep_outputs.end()));
            e.vars = {
                {"cxx", c_only ? detail::c_driver(r.triple.compiler) : r.triple.compiler},
                {"flags", link_res->driver},
                {"link", link},
            };
            if (shared) {
                if (!r.implib.empty()) {
                    e.implicit_outs = {r.implib}; /* the import lib the linker writes */
                    if (!msvc) /* without it zig names the import lib after the first object */
                        e.vars.emplace_back("soname_flag", "-Wl,--out-implib," + r.implib);
                } else {
                    const std::string soname = std::filesystem::path(r.output).filename().generic_string();
                    if (r.triple.os == Os::MacOS)
                        e.vars.emplace_back("soname_flag", "-Wl,-install_name,@rpath/" + soname);
                    else if (detail::is_elf(r.triple.os))
                        e.vars.emplace_back("soname_flag", "-Wl,-soname," + soname);
                }
            }
            w.build(std::move(e));
        }
    }

    /* per-subgraph phony targets (win:all, ...); the unnamed single-config
     * project keeps its bare `all` */
    {
        std::map<std::string, std::vector<std::string>, std::less<>> per_sg;
        for (const auto& r : resolved)
            if (!r.output.empty() && r.target->is_built_by_default())
                per_sg[r.subgraph].push_back(r.output);
        std::vector<std::string> everything;
        for (auto& [sg, outs] : per_sg) {
            if (!sg.empty())
                w.phony(sg + ":all", outs);
            everything.insert(everything.end(), outs.begin(), outs.end());
        }
        w.phony("all", std::move(everything));
    }

    if (proj.only_targets().empty()) {
        /* --for SUBGRAPH narrows a plain build to that subgraph's phony */
        if (!proj.for_selector().empty())
            w.default_targets({proj.for_selector() + ":all"});
        else
            w.default_targets({"all"});
    } else {
        /* --target SUBGRAPH:NAME picks one subgraph; a bare NAME applies to
         * every subgraph that has it */
        std::vector<std::string> selected;
        for (const auto& name : proj.only_targets()) {
            const auto pick = [&](const SubName& key) -> Result<void> {
                const auto it = by_name.find(key);
                if (it == by_name.end())
                    return std::unexpected(Error {Error::Kind::Config,
                        "unknown --target '" + std::string(key.second) + "'" +
                        (key.first.empty() ? "" : " in subgraph '" + std::string(key.first) + "'")});
                if (it->second->output.empty())
                    return std::unexpected(Error {
                        Error::Kind::Config,
                        "--target '" + std::string(key.second) + "': that target produces no artifact "
                        "(header-only interface or imported prebuilt library)",
                    });
                selected.push_back(it->second->output);
                return {};
            };
            if (const auto colon = name.find(':'); colon != std::string::npos) {
                if (auto r = pick({name.substr(0, colon), name.substr(colon + 1)}); !r)
                    return std::unexpected(r.error());
            } else {
                bool found = false;
                for (const auto& [key, rt] : by_name)
                    if (key.second == name) {
                        found = true;
                        if (auto r = pick(key); !r)
                            return std::unexpected(r.error());
                    }
                if (!found)
                    return std::unexpected(Error {Error::Kind::Config, "unknown --target '" + name + "'"});
            }
        }
        w.default_targets(std::move(selected));
    }
    return {};
}

} // namespace truss::detail
