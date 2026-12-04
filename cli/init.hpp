// truss init & CLI project bootstrapper, compiled into every truss binary.
//
// The template files are embedded at compile time with #embed (C++26 /
// P1967) from cli/templates/init/, so the binary is self-contained and the
// templates stay plain files in the repo
// (cli/templates/init/*.in, @NAME@ / @IDENT@ substituted at generation time).
// Include after `import truss;`.
#pragma once

#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <expected>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace truss::cli {
namespace init_detail {

/* #embed is standard C++26; clang still flags it under -Wpedantic */
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wc23-extensions"
#endif
inline constexpr unsigned char kTrussCpp[] = {
#embed "templates/init/truss.cpp.in"
};
inline constexpr unsigned char kCoreHpp[] = {
#embed "templates/init/core.hpp.in"
};
inline constexpr unsigned char kCoreCpp[] = {
#embed "templates/init/core.cpp.in"
};
inline constexpr unsigned char kMainCpp[] = {
#embed "templates/init/main.cpp.in"
};
inline constexpr unsigned char kTestCpp[] = {
#embed "templates/init/test_core.cpp.in"
};
inline constexpr unsigned char kGitignore[] = {
#embed "templates/init/gitignore.in"
};
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

struct Template {
    std::string_view path; /* relative to the project dir; @NAME@ expanded */
    std::span<const unsigned char> body;
};

inline constexpr std::array kTemplates {
    Template {"truss.cpp", kTrussCpp},
    Template {"include/@NAME@/core.hpp", kCoreHpp},
    Template {"src/core/core.cpp", kCoreCpp},
    Template {"src/app/main.cpp", kMainCpp},
    Template {"tests/test_core.cpp", kTestCpp},
    Template {".gitignore", kGitignore},
};
static_assert(kTemplates[0].body.size() >= 9 && kTemplates[0].body[0] == '/' && kTemplates[0].body[1] == '/',
              "init templates not embedded");

inline std::string expand(std::string_view text, std::span<const std::pair<std::string_view, std::string>> vars) {
    std::string out;
    out.reserve(text.size());
    while (!text.empty()) {
        const auto at = text.find('@');
        out += text.substr(0, at);
        if (at == std::string_view::npos)
            break;
        text.remove_prefix(at);
        bool hit = false;
        for (const auto& [key, value] : vars)
            if (text.starts_with(key)) {
                out += value;
                text.remove_prefix(key.size());
                hit = true;
                break;
            }
        if (!hit) {
            out += '@';
            text.remove_prefix(1);
        }
    }
    return out;
}

/* project names double as directory, target and file names */
inline bool valid_name(std::string_view name) {
    if (name.empty() || name.size() > 64 || name.front() == '-' || name.front() == '.')
        return false;
    for (const char c : name)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_'))
            return false;
    return true;
}

/* C++ namespace from the project name: '-' -> '_', leading digit prefixed,
 * C++ keywords suffixed with '_' so `truss init class` produces valid C++. */
inline std::string identifier(std::string_view name) {
    std::string id(name);
    for (char& c : id)
        if (c == '-') c = '_';
    if (!id.empty() && id.front() >= '0' && id.front() <= '9')
        id.insert(0, "_");
    static constexpr std::array<std::string_view, 79> kKeywords {
        "alignas", "alignof", "and", "and_eq", "asm", "auto", "bitand", "bitor", "bool", "break",
        "case", "catch", "char", "char8_t", "char16_t", "char32_t", "class", "compl", "concept",
        "const", "consteval", "constexpr", "constinit", "const_cast", "continue", "co_await",
        "co_return", "co_yield", "decltype", "default", "delete", "do", "double", "dynamic_cast",
        "else", "enum", "explicit", "export", "extern", "false", "float", "for", "friend", "goto",
        "if", "import", "inline", "int", "long", "module", "mutable", "namespace", "new", "noexcept",
        "not", "not_eq", "nullptr", "operator", "or", "or_eq", "private", "protected", "public",
        "register", "reinterpret_cast", "requires", "return", "short", "signed", "sizeof", "static",
        "static_assert", "static_cast", "struct", "switch", "template", "this", "thread_local",
        "throw",
    };
    static constexpr std::array<std::string_view, 18> kKeywords2 {
        "true", "try", "typedef", "typeid", "typename", "union", "unsigned", "using", "virtual",
        "void", "volatile", "wchar_t", "while", "xor", "xor_eq", "final", "override", "truss",
    };
    for (const auto kw : kKeywords)
        if (id == kw)
            return id + "_";
    for (const auto kw : kKeywords2)
        if (id == kw)
            return id + "_";
    return id;
}

struct HostToolchain {
    std::string cxx;
    std::string version_line;
    std::string stdlib_flag; /* empty => compiler native default */
    bool is_clang = false;
};

inline bool contains_icase(std::string_view hay, std::string_view needle) {
    if (needle.empty() || needle.size() > hay.size())
        return false;
    for (std::size_t i = 0; i + needle.size() <= hay.size(); ++i) {
        bool match = true;
        for (std::size_t j = 0; j < needle.size(); ++j) {
            const char a = (hay[i + j] >= 'A' && hay[i + j] <= 'Z') ? static_cast<char>(hay[i + j] + 32) : hay[i + j];
            const char b = (needle[j] >= 'A' && needle[j] <= 'Z') ? static_cast<char>(needle[j] + 32) : needle[j];
            if (a != b) {
                match = false;
                break;
            }
        }
        if (match)
            return true;
    }
    return false;
}

inline Result<HostToolchain> resolve_host_toolchain() {
    HostToolchain tc;
    if (auto env_cxx = os::env("CXX"); env_cxx && !env_cxx->empty()) {
        tc.cxx = std::move(*env_cxx);
    } else if (auto found = os::find_program({"g++", "c++", "clang++"})) {
        tc.cxx = fs::generic_str(*found);
    } else {
        return std::unexpected(Error {
            Error::Kind::Toolchain,
            "no C++ compiler found (tried $CXX, g++, c++, clang++); set CXX to your compiler",
        });
    }
    tc.version_line = tc.cxx;
    if (auto ver = os::capture({tc.cxx, "--version"}); ver && ver->exit_code == 0) {
        const auto nl = ver->output.find('\n');
        tc.version_line = nl == std::string::npos ? ver->output : ver->output.substr(0, nl);
        tc.is_clang = contains_icase(tc.version_line, "clang");
    } else {
        tc.is_clang = contains_icase(std::filesystem::path(tc.cxx).filename().generic_string(), "clang");
    }
    if (auto env_stdlib = os::env("TRUSS_STDLIB");
        env_stdlib && !env_stdlib->empty() && *env_stdlib != "default") {
        if (tc.is_clang) {
            tc.stdlib_flag = "-stdlib=" + *env_stdlib;
        } else if (*env_stdlib != "libstdc++") {
            return std::unexpected(Error {
                Error::Kind::Toolchain,
                "compiler '" + tc.cxx + "' does not support TRUSS_STDLIB=" + *env_stdlib +
                    " (only clang accepts -stdlib=; use 'libstdc++' or 'default' with GCC)",
            });
        }
        /* GCC uses libstdc++ natively and rejects -stdlib=libstdc++; leave empty. */
    }
    return tc;
}

inline std::string fnv1a64_hex(std::span<const std::string_view> parts) {
    std::uint64_t h = 14695981039346656037ULL;
    for (const std::string_view s : parts) {
        for (const char c : s) {
            h ^= static_cast<std::uint64_t>(static_cast<unsigned char>(c));
            h *= 1099511628211ULL;
        }
        h ^= 0xffULL;
        h *= 1099511628211ULL;
    }
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(16, '0');
    for (int i = 15; i >= 0; --i) {
        out[static_cast<std::size_t>(i)] = kHex[h & 0xfU];
        h >>= 4U;
    }
    return out;
}

inline std::vector<std::string> parse_depfile_deps(std::string_view text) {
    std::vector<std::string> deps;
    std::string joined;
    joined.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\\' && i + 1 < text.size() && text[i + 1] == '\n') {
            ++i;
            continue;
        }
        if (text[i] == '\\' && i + 2 < text.size() && text[i + 1] == '\r' && text[i + 2] == '\n') {
            i += 2;
            continue;
        }
        joined.push_back(text[i]);
    }
    std::size_t pos = 0;
    while (pos < joined.size()) {
        const auto nl = joined.find('\n', pos);
        const std::string_view line =
            nl == std::string::npos ? std::string_view(joined).substr(pos)
                                    : std::string_view(joined).substr(pos, nl - pos);
        pos = nl == std::string::npos ? joined.size() : nl + 1;
        const auto colon = line.find(':');
        if (colon == std::string_view::npos)
            continue;
        std::string_view rhs = line.substr(colon + 1);
        std::string cur;
        for (std::size_t i = 0; i < rhs.size(); ++i) {
            if (rhs[i] == '\\' && i + 1 < rhs.size() && rhs[i + 1] == ' ') {
                cur.push_back(' ');
                ++i;
            } else if (rhs[i] == ' ' || rhs[i] == '\t' || rhs[i] == '\r') {
                if (!cur.empty()) {
                    deps.push_back(std::move(cur));
                    cur.clear();
                }
            } else {
                cur.push_back(rhs[i]);
            }
        }
        if (!cur.empty())
            deps.push_back(std::move(cur));
    }
    return deps;
}

inline bool script_uses_module(const std::filesystem::path& script) {
    auto content = fs::read_text(script);
    if (!content)
        return false;
    std::string_view sv(*content);
    while (!sv.empty()) {
        const auto nl = sv.find('\n');
        std::string_view line = nl == std::string_view::npos ? sv : sv.substr(0, nl);
        sv = nl == std::string_view::npos ? std::string_view {} : sv.substr(nl + 1);
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t'))
            line.remove_prefix(1);
        if (line.starts_with("import truss;"))
            return true;
    }
    return false;
}

inline std::filesystem::path cache_root(const std::filesystem::path& project_dir) {
    if (auto xdg = os::env("XDG_CACHE_HOME"); xdg && !xdg->empty())
        return std::filesystem::path(*xdg) / "truss" / "lib";
    if (auto home = os::env("HOME"); home && !home->empty())
        return std::filesystem::path(*home) / ".cache" / "truss" / "lib";
    return project_dir / "build" / ".truss-cache";
}

/* Compile truss_all.hpp (-O3) once per (compiler version, stdlib, header hash)
 * into ~/.cache/truss/lib/<hash>/libtruss.a and reuse across all projects. */
inline Result<std::filesystem::path> ensure_cached_lib(const std::filesystem::path& amalgam,
                                                       const HostToolchain& tc,
                                                       const std::filesystem::path& project_dir) {
    auto amalgam_text = fs::read_text(amalgam);
    if (!amalgam_text)
        return std::unexpected(amalgam_text.error());

    const std::array<std::string_view, 3> hash_parts {tc.version_line, tc.stdlib_flag, *amalgam_text};
    const std::string key = fnv1a64_hex(hash_parts);
    const std::filesystem::path dir = cache_root(project_dir) / key;
    const std::filesystem::path lib_path = dir / "libtruss.a";

    std::error_code ec;
    if (std::filesystem::is_regular_file(lib_path, ec))
        return lib_path;

    std::filesystem::create_directories(dir, ec);
    if (ec)
        return std::unexpected(Error {Error::Kind::Io, "cannot create truss cache directory", dir});

    const os::temp_scope scratch;
    if (!scratch.valid())
        return std::unexpected(Error {Error::Kind::Io, "cannot create temp directory for cached libtruss.a"});

    const std::filesystem::path obj_path = scratch.path() / "truss_all.o";
    const std::filesystem::path tmp_lib = scratch.path() / "libtruss.a";

    log::info("building cached libtruss.a for " + tc.cxx + " (-O3, one-time)...");
    std::vector<std::string> compile_argv {tc.cxx, "-std=c++26"};
    if (!tc.stdlib_flag.empty())
        compile_argv.push_back(tc.stdlib_flag);
    compile_argv.push_back("-O3");
    compile_argv.push_back("-DNDEBUG");
    compile_argv.push_back("-x");
    compile_argv.push_back("c++");
    compile_argv.push_back("-c");
    compile_argv.push_back(fs::generic_str(amalgam));
    compile_argv.push_back("-o");
    compile_argv.push_back(fs::generic_str(obj_path));

    auto cres = os::run(compile_argv);
    if (!cres)
        return std::unexpected(cres.error());
    if (cres->exit_code != 0)
        return std::unexpected(Error {
            Error::Kind::Command,
            "failed to compile cached libtruss.a with '" + tc.cxx + "' (exit " +
                std::to_string(cres->exit_code) + ")",
            amalgam,
        });

    auto ares = os::run({"ar", "rcs", fs::generic_str(tmp_lib), fs::generic_str(obj_path)});
    if (!ares)
        return std::unexpected(ares.error());
    if (ares->exit_code != 0)
        return std::unexpected(Error {Error::Kind::Command, "ar failed creating cached libtruss.a", lib_path});

    /* Publish atomically via sibling temp file (handles cross-filesystem /tmp -> ~/.cache). */
    const std::filesystem::path staging = dir / ("libtruss.a.tmp." + std::to_string(::getpid()));
    std::filesystem::copy_file(tmp_lib, staging, std::filesystem::copy_options::overwrite_existing, ec);
    if (ec) {
        std::filesystem::remove(staging, ec);
        return std::unexpected(Error {Error::Kind::Io, "failed to stage cached libtruss.a", lib_path});
    }
    std::filesystem::rename(staging, lib_path, ec);
    if (ec) {
        std::filesystem::remove(staging, ec);
        return std::unexpected(Error {Error::Kind::Io, "failed to publish cached libtruss.a", lib_path});
    }
    return lib_path;
}

/* Compile project_dir/truss.cpp -> project_dir/build/truss if missing or stale. */
inline Result<std::filesystem::path> ensure_project_binary(const std::filesystem::path& project_dir) {
    std::error_code ec;
    const std::filesystem::path abs_dir = std::filesystem::weakly_canonical(project_dir, ec);
    const std::filesystem::path dir = ec ? project_dir : abs_dir;
    const std::filesystem::path script = dir / "truss.cpp";
    if (!std::filesystem::is_regular_file(script, ec))
        return std::unexpected(Error {Error::Kind::Config, "no truss.cpp found in " + fs::generic_str(dir), script});

    const std::filesystem::path bld_dir = dir / "build";
    std::filesystem::create_directories(bld_dir, ec);
    if (ec)
        return std::unexpected(Error {Error::Kind::Io, "cannot create build/ directory", bld_dir});

    const std::filesystem::path out_bin = bld_dir / "truss";
    const std::filesystem::path depfile = bld_dir / "truss.d";
    const std::filesystem::path stamp_file = bld_dir / ".truss-cxx";

    auto tc = resolve_host_toolchain();
    if (!tc)
        return std::unexpected(tc.error());

    const bool use_mod = script_uses_module(script);
    std::vector<std::string> compile_argv;
    std::vector<std::filesystem::path> extra_deps;
    std::string stamp_value;

    if (use_mod) {
        const auto mods = os::find_truss_modules();
        if (mods.empty())
            return std::unexpected(Error {
                Error::Kind::Toolchain,
                "truss.cpp uses `import truss;` but no installed truss BMIs were found;\n"
                "  correct:   switch truss.cpp to `#include \"truss_all.hpp\"` for compiler-agnostic builds,\n"
                "             or install truss modules (`./setup.sh install`)",
                script,
            });
        const std::filesystem::path mod_dir = mods.front();
        const std::string cxx = os::env("CXX").value_or("clang++");
        const std::string stdlib = os::env("TRUSS_STDLIB").value_or("libc++");
        compile_argv = {cxx, "-std=c++26"};
        if (!stdlib.empty() && stdlib != "default")
            compile_argv.push_back("-stdlib=" + stdlib);
        compile_argv.push_back("-MMD");
        compile_argv.push_back("-MF");
        compile_argv.push_back(fs::generic_str(depfile));
        compile_argv.push_back("-fmodule-file=truss=" + fs::generic_str(mod_dir / "truss.pcm"));
        compile_argv.push_back("-fmodule-file=truss:api=" + fs::generic_str(mod_dir / "truss_api.pcm"));
        compile_argv.push_back(fs::generic_str(script));
        compile_argv.push_back(fs::generic_str(mod_dir / "libtruss.a"));
        compile_argv.push_back("-o");
        compile_argv.push_back(fs::generic_str(out_bin));
        extra_deps = {mod_dir / "truss.pcm", mod_dir / "truss_api.pcm", mod_dir / "libtruss.a"};
        stamp_value = "mod\n" + cxx + "\n" + stdlib + "\n" + fs::generic_str(mod_dir) + "\n";
    } else {
        auto amalgam = os::find_truss_amalgam(dir);
        if (!amalgam)
            return std::unexpected(Error {
                Error::Kind::Toolchain,
                "cannot locate truss_all.hpp (checked project root, vendor/, and installed share/truss/);\n"
                "  correct:   install truss (`./setup.sh install`) or copy truss_all.hpp into the project",
                script,
            });
        auto lib = ensure_cached_lib(*amalgam, *tc, dir);
        if (!lib)
            return std::unexpected(lib.error());

        compile_argv = {tc->cxx, "-std=c++26"};
        if (!tc->stdlib_flag.empty())
            compile_argv.push_back(tc->stdlib_flag);
        compile_argv.push_back("-DTRUSS_USE_PREBUILT_LIB");
        compile_argv.push_back("-I" + fs::generic_str(amalgam->parent_path()));
        compile_argv.push_back("-MMD");
        compile_argv.push_back("-MF");
        compile_argv.push_back(fs::generic_str(depfile));
        compile_argv.push_back(fs::generic_str(script));
        compile_argv.push_back(fs::generic_str(*lib));
        compile_argv.push_back("-o");
        compile_argv.push_back(fs::generic_str(out_bin));
        extra_deps = {*amalgam, *lib};
        stamp_value = "hdr\n" + tc->cxx + "\n" + tc->stdlib_flag + "\n" + fs::generic_str(*lib) + "\n" +
                      fs::generic_str(amalgam->parent_path()) + "\n";
    }

    bool need_build = !std::filesystem::is_regular_file(out_bin, ec);
    if (!need_build) {
        auto prev_stamp = fs::read_text(stamp_file);
        if (!prev_stamp || *prev_stamp != stamp_value)
            need_build = true;
    }
    if (!need_build) {
        const auto bin_time = std::filesystem::last_write_time(out_bin, ec);
        const auto script_time = std::filesystem::last_write_time(script, ec);
        if (ec || script_time > bin_time)
            need_build = true;
        if (!need_build) {
            for (const auto& dep : extra_deps) {
                const auto dep_time = std::filesystem::last_write_time(dep, ec);
                if (ec || dep_time > bin_time) {
                    need_build = true;
                    break;
                }
            }
        }
        if (!need_build) {
            if (auto df = fs::read_text(depfile)) {
                for (const auto& dep : parse_depfile_deps(*df)) {
                    std::filesystem::path dp(dep);
                    if (dp.is_relative())
                        dp = dir / dp;
                    const auto dep_time = std::filesystem::last_write_time(dp, ec);
                    if (!ec && dep_time > bin_time) {
                        need_build = true;
                        break;
                    }
                }
            }
        }
    }

    if (!need_build)
        return out_bin;

    auto res = os::run(compile_argv, {.cwd = dir});
    if (!res)
        return std::unexpected(res.error());
    if (res->exit_code != 0)
        return std::unexpected(Error {
            Error::Kind::Command,
            "failed to compile truss.cpp (exit " + std::to_string(res->exit_code) + ")",
            script,
        });

    /* Append extra deps (libtruss.a / BMIs) to build/truss.d so self-rebuild sees them. */
    if (auto df = fs::read_text(depfile)) {
        std::string updated = *df;
        if (!updated.empty() && updated.back() != '\n')
            updated.push_back('\n');
        updated += "build/truss:";
        for (const auto& d : extra_deps) {
            updated.push_back(' ');
            updated += fs::generic_str(d);
        }
        updated.push_back('\n');
        static_cast<void>(fs::write_text(depfile, updated));
    }
    static_cast<void>(fs::write_text(stamp_file, stamp_value));
    log::info("rebuilt build/truss from truss.cpp");
    return out_bin;
}

} // namespace init_detail

/**
 * Compile (if missing/stale) and run `truss.cpp` in `project_dir`.
 * When `bootstrap_only` is true, compiles `build/truss` and returns without
 * exec'ing (used by self-rebuild).
 */
inline int run_project(const std::filesystem::path& project_dir,
                       std::span<char* const> args,
                       bool bootstrap_only = false) {
    auto bin = init_detail::ensure_project_binary(project_dir);
    if (!bin) {
        log::error(bin.error());
        return 1;
    }
    if (bootstrap_only)
        return 0;

    std::string bin_str = fs::generic_str(*bin);
    std::vector<char*> exec_argv;
    exec_argv.reserve(args.size() + 2);
    exec_argv.push_back(bin_str.data());
    for (char* a : args)
        exec_argv.push_back(a);
    exec_argv.push_back(nullptr);
    ::execv(bin_str.c_str(), exec_argv.data());
    log::error("failed to execute " + bin_str + ": " + std::string(std::strerror(errno)));
    return 1;
}

/**
 * `truss init [--vendor] <name|.>`: scaffold `./<name>/` (or the current
 * working directory when `<name>` is `.`, using its basename as the project
 * name) with build script, library + app + test, `.gitignore`, and an initial
 * `compile_commands.json` covering all targets. With `--vendor`, copies
 * `truss_all.hpp` into the project for zero-install standalone builds.
 * \return process exit code.
 */
inline int init(std::span<char* const> args) {
    using namespace init_detail;
    bool vendor = false;
    std::optional<std::string_view> target_arg;
    for (const char* raw : args) {
        const std::string_view a(raw);
        if (a == "--vendor") {
            vendor = true;
        } else if (a == "-h" || a == "--help") {
            log::info("usage: truss init [--vendor] <project-name|.>\n"
                      "  --vendor   copy truss_all.hpp into the project for standalone builds");
            return 0;
        } else if (!target_arg) {
            target_arg = a;
        } else {
            log::error("usage: truss init [--vendor] <project-name|.>");
            return 2;
        }
    }
    if (!target_arg) {
        log::error("usage: truss init [--vendor] <project-name|.>");
        return 2;
    }

    const bool in_place = *target_arg == ".";
    std::error_code ec;
    std::string proj_name;
    if (in_place) {
        const auto cwd = std::filesystem::current_path(ec);
        if (ec || cwd.filename().empty()) {
            log::error("init: cannot determine current directory name for 'truss init .'");
            return 1;
        }
        proj_name = cwd.filename().generic_string();
    } else {
        proj_name = std::string(*target_arg);
    }
    if (!valid_name(proj_name)) {
        log::error("init: invalid project name '" + proj_name + "'\n"
                   "  correct:   truss init my-app      (letters, digits, '-', '_')\n"
                   "  correct:   truss init .           (inside an empty directory with a valid name)\n"
                   "  incorrect: truss init ../my-app   (no paths, no leading '-' or '.')");
        return 2;
    }

    const std::filesystem::path dir = in_place ? std::filesystem::path(".") : std::filesystem::path(proj_name);
    if (std::filesystem::exists(dir, ec)) {
        if (!std::filesystem::is_directory(dir, ec)) {
            log::error("init: '" + proj_name + "' already exists and is not a directory");
            return 1;
        }
        bool has_non_git = false;
        for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
            if (in_place && entry.path().filename() == ".git")
                continue;
            has_non_git = true;
            break;
        }
        if (has_non_git) {
            log::error("init: '" + std::string(in_place ? "." : proj_name) + "' already exists and is not empty");
            return 1;
        }
    }

    std::optional<std::filesystem::path> amalgam_src;
    if (vendor) {
        amalgam_src = os::find_truss_amalgam({});
        if (!amalgam_src) {
            log::error("init --vendor: cannot locate truss_all.hpp to vendor;\n"
                       "  install truss (`./setup.sh install`) or run `./setup.sh amalgam` first");
            return 1;
        }
    }

    const std::array<std::pair<std::string_view, std::string>, 2> vars {{
        {"@NAME@", proj_name},
        {"@IDENT@", identifier(proj_name)},
    }};
    for (const Template& t : kTemplates) {
        const std::filesystem::path path = dir / expand(t.path, vars);
        const std::string_view body(reinterpret_cast<const char*>(t.body.data()), t.body.size());
        if (auto r = fs::write_text(path, expand(body, vars)); !r) {
            log::error(r.error());
            return 1;
        }
    }

    if (vendor && amalgam_src) {
        std::filesystem::copy_file(*amalgam_src, dir / "truss_all.hpp",
                                   std::filesystem::copy_options::overwrite_existing, ec);
        if (ec) {
            log::error("init --vendor: failed to copy truss_all.hpp into project");
            return 1;
        }
    }

    /* Bootstrap build/truss and generate compile_commands.json immediately so
     * editors/LSP have a valid database for src/, tests/, and truss.cpp on day zero. */
    if (auto bin = ensure_project_binary(dir)) {
        auto compdb_res = os::run({fs::generic_str(*bin), "compdb"}, {.cwd = dir});
        if (!compdb_res || compdb_res->exit_code != 0)
            log::warn("init: initial compile_commands.json generation failed; run `truss compdb`");
    } else {
        log::warn("init: skipped initial bootstrap (" + bin.error().message + ")");
    }

    const std::string cd_line = in_place ? "" : ("  cd " + proj_name + "\n");
    if (in_place)
        log::success("created " + proj_name + " in ./");
    else
        log::success("created " + proj_name + "/");

    if (vendor) {
        log::info("next steps:\n" + cd_line +
                  "  truss test                                # with truss installed\n"
                  "  c++ -std=c++26 truss.cpp -o truss && ./truss test  # standalone (no truss needed)");
    } else {
        log::info("next steps:\n" + cd_line +
                  "  truss test         # build + run the tests\n"
                  "  truss run          # build + run the app");
    }
    return 0;
}

} // namespace truss::cli
