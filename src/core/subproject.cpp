// Nested truss.cpp subprojects and foreign build-system interop (CMake, Meson,
// Make) with configure-skip fingerprinting and cross-triple forwarding.
module;
#include <algorithm>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

module truss;
import :api;
import :impl;

namespace truss {
namespace {

bool foreign_no_ctrl(std::string_view s) {
    return std::ranges::none_of(s, [](unsigned char c) { return c < 0x20 || c == 0x7f; });
}

std::string foreign_cmake_system(Os os) {
    switch (os) {
    case Os::Linux: return "Linux";
    case Os::Windows: return "Windows";
    case Os::MacOS: return "Darwin";
    case Os::FreeBSD: return "FreeBSD";
    case Os::Android: return "Android";
    default: return {};
    }
}

std::string foreign_arch_name(Arch arch) {
    switch (arch) {
    case Arch::X64: return "x86_64";
    case Arch::Arm64: return "aarch64";
    case Arch::X86: return "i686";
    case Arch::Riscv64: return "riscv64";
    default: return {};
    }
}

std::string foreign_meson_system(Os os) {
    switch (os) {
    case Os::Linux: return "linux";
    case Os::Windows: return "windows";
    case Os::MacOS: return "darwin";
    case Os::FreeBSD: return "freebsd";
    case Os::Android: return "android";
    default: return {};
    }
}

bool foreign_is_archive_file(const std::filesystem::path& p) {
    const std::string name = p.filename().generic_string();
    return name.ends_with(".a") || name.ends_with(".lib")
        || name.ends_with(".so") || name.contains(".so.")
        || name.ends_with(".dylib");
}

/* Scan an install prefix for libraries (lib/, lib64/) and include/. */
void foreign_scan_install_prefix(const std::filesystem::path& install_dir,
                                 std::vector<std::string>& archives,
                                 std::vector<std::string>& includes) {
    std::error_code ec;
    const auto inc = install_dir / "include";
    if (std::filesystem::is_directory(inc, ec))
        includes.push_back(inc.generic_string());
    for (const std::string_view sub : {"lib", "lib64"}) {
        const auto libdir = install_dir / sub;
        if (!std::filesystem::is_directory(libdir, ec))
            continue;
        for (const auto& entry : std::filesystem::directory_iterator(libdir, ec)) {
            if (ec)
                break;
            if (entry.is_regular_file(ec) && foreign_is_archive_file(entry.path()))
                archives.push_back(entry.path().generic_string());
        }
    }
    std::ranges::sort(archives);
    archives.erase(std::ranges::unique(archives).begin(), archives.end());
}

Result<std::string> foreign_fingerprint(const std::filesystem::path& manifest,
                                        BuildMode mode,
                                        const TargetTriple& triple,
                                        const ForeignBuildOptions& opts) {
    auto hash = fs::sha256_file(manifest);
    if (!hash)
        return std::unexpected(hash.error());
    std::string mat = *hash + "|" + (mode == BuildMode::Release ? "release" : "debug")
                    + "|" + detail::triple_dir(triple) + "|" + triple.compiler
                    + "|" + opts.install_target;
    for (const auto& a : opts.configure_args)
        mat += "|" + a;
    return detail::sha256_bytes(mat);
}

bool foreign_cache_hit(const std::filesystem::path& spec_path,
                       const std::string& fp,
                       const std::filesystem::path& install_dir,
                       std::vector<std::string>& archives,
                       std::vector<std::string>& includes) {
    auto text = detail::read_file(spec_path);
    if (!text)
        return false;
    const auto j = nlohmann::json::parse(*text, nullptr, false);
    if (j.is_discarded() || j.value("fingerprint", "") != fp)
        return false;
    std::error_code ec;
    if (!std::filesystem::is_directory(install_dir, ec))
        return false;
    if (j.contains("archives") && j["archives"].is_array()) {
        for (const auto& a : j["archives"]) {
            if (!a.is_string())
                return false;
            const std::string p = a.get<std::string>();
            if (!std::filesystem::exists(p, ec))
                return false;
            archives.push_back(p);
        }
    }
    if (j.contains("include_dirs") && j["include_dirs"].is_array()) {
        for (const auto& d : j["include_dirs"])
            if (d.is_string())
                includes.push_back(d.get<std::string>());
    }
    return true;
}

Result<void> foreign_write_spec(const std::filesystem::path& spec_path,
                                const std::string& fp,
                                const std::vector<std::string>& archives,
                                const std::vector<std::string>& includes) {
    const nlohmann::json j = {
        {"fingerprint", fp},
        {"archives", archives},
        {"include_dirs", includes},
    };
    return detail::write_file(spec_path, j.dump(2) + "\n");
}

} // namespace

Result<TargetRef> Project::add_truss_subproject(const std::filesystem::path& abs,
                                                const std::string& name) {
    const std::filesystem::path sub_root = build_dir() / "subprojects" / name;
    if (auto r = detail::make_dirs(sub_root); !r)
        return std::unexpected(r.error());

    const std::filesystem::path script = abs / "truss.cpp";
    const std::filesystem::path sub_bin = sub_root / "truss-sub";
    const std::filesystem::path spec_json = sub_root / "export_graph.json";
    const std::filesystem::path sub_bld = sub_root / "build";

    std::error_code ec;
    bool need_compile = !std::filesystem::is_regular_file(sub_bin, ec);
    if (!need_compile) {
        const auto s_time = std::filesystem::last_write_time(script, ec);
        const auto b_time = std::filesystem::last_write_time(sub_bin, ec);
        if (ec || s_time > b_time)
            need_compile = true;
    }

    if (need_compile) {
        bool uses_module = false;
        if (auto script_txt = detail::read_file(script)) {
            std::string_view sv(*script_txt);
            while (!sv.empty()) {
                const auto nl = sv.find('\n');
                std::string_view line = nl == std::string_view::npos ? sv : sv.substr(0, nl);
                sv = nl == std::string_view::npos ? std::string_view {} : sv.substr(nl + 1);
                while (!line.empty() && (line.front() == ' ' || line.front() == '\t'))
                    line.remove_prefix(1);
                if (line.starts_with("import truss;")) {
                    uses_module = true;
                    break;
                }
            }
        }

        std::vector<std::string> compile_argv;
        if (!uses_module) {
            auto amalgam = os::find_truss_amalgam(abs);
            if (!amalgam)
                return std::unexpected(Error {
                    Error::Kind::Toolchain,
                    "add_subdirectory('" + name + "'): cannot locate truss_all.hpp to compile nested truss.cpp",
                    script,
                });
            std::string cxx;
            if (auto env_cxx = os::env("CXX"); env_cxx && !env_cxx->empty())
                cxx = std::move(*env_cxx);
            else if (auto found = os::find_program({"g++", "c++", "clang++"}))
                cxx = found->generic_string();
            else
                return std::unexpected(Error {
                    Error::Kind::Toolchain,
                    "add_subdirectory('" + name + "'): no C++ compiler found (set CXX)",
                    script,
                });
            bool is_clang = detail::family_from_compiler_name(cxx) == CompilerFamily::Clang;
            if (!is_clang) {
                if (auto ver = os::capture({cxx, "--version"}); ver && ver->exit_code == 0)
                    is_clang = ver->output.find("clang") != std::string::npos
                            || ver->output.find("Clang") != std::string::npos;
            }
            compile_argv = {cxx, "-std=c++26"};
            if (auto env_std = os::env("TRUSS_STDLIB");
                env_std && !env_std->empty() && *env_std != "default") {
                if (is_clang)
                    compile_argv.push_back("-stdlib=" + *env_std);
                else if (*env_std != "libstdc++")
                    return std::unexpected(Error {
                        Error::Kind::Toolchain,
                        "add_subdirectory('" + name + "'): compiler '" + cxx +
                            "' does not support TRUSS_STDLIB=" + *env_std,
                        script,
                    });
            }
            compile_argv.push_back("-I" + amalgam->parent_path().generic_string());
            compile_argv.push_back(script.generic_string());
            compile_argv.push_back("-o");
            compile_argv.push_back(sub_bin.generic_string());
        } else {
            const auto& mod_paths = truss_module_paths();
            std::filesystem::path truss_pcm, api_pcm, libtruss;
            for (const auto& mp : mod_paths) {
                if (std::filesystem::exists(mp / "truss.pcm", ec)
                    && std::filesystem::exists(mp / "truss_api.pcm", ec)
                    && std::filesystem::exists(mp / "libtruss.a", ec)) {
                    truss_pcm = mp / "truss.pcm";
                    api_pcm = mp / "truss_api.pcm";
                    libtruss = mp / "libtruss.a";
                    break;
                }
            }
            if (truss_pcm.empty() || api_pcm.empty() || libtruss.empty())
                return std::unexpected(Error {
                    Error::Kind::Toolchain,
                    "add_subdirectory('" + name + "'): cannot locate truss module artifacts "
                    "(truss.pcm, truss_api.pcm, libtruss.a) to compile nested truss.cpp",
                    script,
                });
            const std::string cxx = os::env("CXX").value_or("clang++");
            const std::string stdlib = os::env("TRUSS_STDLIB").value_or("libc++");
            compile_argv = {cxx, "-std=c++26"};
            if (!stdlib.empty() && stdlib != "default")
                compile_argv.push_back("-stdlib=" + stdlib);
            compile_argv.push_back("-fmodule-file=truss=" + truss_pcm.generic_string());
            compile_argv.push_back("-fmodule-file=truss:api=" + api_pcm.generic_string());
            compile_argv.push_back(script.generic_string());
            compile_argv.push_back(libtruss.generic_string());
            compile_argv.push_back("-o");
            compile_argv.push_back(sub_bin.generic_string());
        }
        auto cres = detail::run_process(compile_argv, true, abs, 120);
        if (!cres)
            return std::unexpected(cres.error());
        if (cres->exit_code != 0)
            return std::unexpected(Error {
                Error::Kind::Command,
                "add_subdirectory('" + name + "'): failed to compile nested truss.cpp:\n" + cres->output,
                script,
            });
    }

    std::vector<std::string> run_argv {
        sub_bin.generic_string(),
        mode_ == BuildMode::Release ? "release" : "debug",
        "--build-dir", sub_bld.generic_string(),
        "--export-graph", spec_json.generic_string(),
    };
    if (jobs_ > 0) {
        run_argv.push_back("-j");
        run_argv.push_back(std::to_string(jobs_));
    }
    if (dry_run_)
        run_argv.push_back("-n");
    /* forward scoped `-D<name>.<opt>=<val>` CLI overrides to the child */
    const std::string scope_prefix = name + ".";
    for (const auto& opt : cli_options_) {
        if (opt.key.starts_with(scope_prefix)) {
            const std::string child_key = opt.key.substr(scope_prefix.size());
            if (!child_key.empty())
                run_argv.push_back(opt.bare ? ("-D" + child_key) : ("-D" + child_key + "=" + opt.value));
        }
    }

    auto rres = detail::run_process(run_argv, true, abs, 600);
    if (!rres)
        return std::unexpected(rres.error());
    if (rres->exit_code != 0)
        return std::unexpected(Error {
            Error::Kind::Command,
            "add_subdirectory('" + name + "'): nested truss.cpp build failed:\n" + rres->output,
            script,
        });

    if (dry_run_) {
        auto& iface = add_interface_library(name);
        return TargetRef(iface);
    }

    auto spec_text = detail::read_file(spec_json);
    if (!spec_text)
        return std::unexpected(spec_text.error());
    const auto j = nlohmann::json::parse(*spec_text, nullptr, false);
    if (j.is_discarded())
        return std::unexpected(Error {
            Error::Kind::Internal,
            "add_subdirectory('" + name + "'): invalid exported graph JSON from nested truss.cpp",
            spec_json,
        });

    auto& imp = import_library(name);
    if (j.contains("archives") && j["archives"].is_array())
        for (const auto& a : j["archives"])
            if (a.is_string())
                imp.import_archive(a.get<std::string>());
    if (j.contains("include_dirs") && j["include_dirs"].is_array())
        for (const auto& d : j["include_dirs"])
            if (d.is_string())
                imp.include_dirs(d.get<std::string>());
    if (j.contains("system_include_dirs") && j["system_include_dirs"].is_array())
        for (const auto& d : j["system_include_dirs"])
            if (d.is_string())
                imp.system_include_dirs(d.get<std::string>());
    if (j.contains("defines") && j["defines"].is_array())
        for (const auto& d : j["defines"])
            if (d.is_string())
                imp.defines(d.get<std::string>());
    if (j.contains("link_libs") && j["link_libs"].is_array())
        for (const auto& l : j["link_libs"])
            if (l.is_string())
                imp.link_libs(l.get<std::string>());
    if (j.contains("link_paths") && j["link_paths"].is_array())
        for (const auto& p : j["link_paths"])
            if (p.is_string())
                imp.link_paths(p.get<std::string>());
    return TargetRef(imp);
}

Result<TargetRef> Project::cmake(const std::filesystem::path& dir, ForeignBuildOptions opts) {
    const std::filesystem::path abs = dir.is_absolute() ? dir : cwd_ / dir;
    const std::filesystem::path manifest = abs / "CMakeLists.txt";
    std::error_code ec;
    if (!std::filesystem::is_regular_file(manifest, ec))
        return std::unexpected(Error {Error::Kind::Config, "cmake: CMakeLists.txt not found", manifest});

    const std::string name = opts.name.empty() ? abs.filename().generic_string() : opts.name;
    if (name.empty() || !detail::path_is_safe(std::string_view(name)))
        return std::unexpected(Error {Error::Kind::Config, "cmake: invalid target name '" + name + "'", abs});
    for (const auto& a : opts.configure_args)
        if (!foreign_no_ctrl(a))
            return std::unexpected(Error {Error::Kind::Config, "cmake: configure_args contains control characters", abs});

    auto triple = detail::apply_config(config_, host_triple());
    if (!triple)
        return std::unexpected(triple.error());

    const std::filesystem::path work = build_dir() / "foreign" / detail::triple_dir(*triple) / name;
    const std::filesystem::path bdir = work / "build";
    const std::filesystem::path idir = work / "install";
    const std::filesystem::path spec = work / "spec.json";

    auto fp = foreign_fingerprint(manifest, mode_, *triple, opts);
    if (!fp)
        return std::unexpected(fp.error());

    std::vector<std::string> archives, includes;
    if (!foreign_cache_hit(spec, *fp, idir, archives, includes)) {
        if (!os::program_exists("cmake"))
            return std::unexpected(Error {Error::Kind::Toolchain, "cmake: 'cmake' not found on PATH"});
        if (auto r = detail::make_dirs(work); !r)
            return std::unexpected(r.error());

        const std::string cc = detail::c_driver(triple->compiler);
        std::vector<std::string> cfg_argv {
            "cmake", "-S", abs.generic_string(), "-B", bdir.generic_string(),
            "-DCMAKE_BUILD_TYPE=" + std::string(mode_ == BuildMode::Release ? "Release" : "Debug"),
            "-DCMAKE_INSTALL_PREFIX=" + idir.generic_string(),
            "-DCMAKE_C_COMPILER=" + cc,
            "-DCMAKE_CXX_COMPILER=" + triple->compiler,
        };
        if (!triple->target.empty()) {
            if (const auto sys = foreign_cmake_system(triple->os); !sys.empty())
                cfg_argv.push_back("-DCMAKE_SYSTEM_NAME=" + sys);
            if (const auto proc = foreign_arch_name(triple->arch); !proc.empty())
                cfg_argv.push_back("-DCMAKE_SYSTEM_PROCESSOR=" + proc);
        }
        if (!triple->sysroot.empty())
            cfg_argv.push_back("-DCMAKE_SYSROOT=" + triple->sysroot);
        for (const auto& a : opts.configure_args)
            cfg_argv.push_back(a);

        log::info("cmake configure " + name);
        auto cr = detail::run_process(cfg_argv, true, cwd_, 300);
        if (!cr)
            return std::unexpected(cr.error());
        if (cr->exit_code != 0)
            return std::unexpected(Error {Error::Kind::Command, "cmake configure failed for '" + name + "':\n" + cr->output, abs});

        std::vector<std::string> bld_argv {"cmake", "--build", bdir.generic_string()};
        if (jobs_ > 0) {
            bld_argv.push_back("-j");
            bld_argv.push_back(std::to_string(jobs_));
        }
        auto br = detail::run_process(bld_argv, true, cwd_, 600);
        if (!br)
            return std::unexpected(br.error());
        if (br->exit_code != 0)
            return std::unexpected(Error {Error::Kind::Command, "cmake build failed for '" + name + "':\n" + br->output, abs});

        auto ir = detail::run_process(
            std::vector<std::string> {"cmake", "--install", bdir.generic_string(), "--prefix", idir.generic_string()},
            true, cwd_, 300);
        if (!ir)
            return std::unexpected(ir.error());
        if (ir->exit_code != 0)
            return std::unexpected(Error {Error::Kind::Command, "cmake install failed for '" + name + "':\n" + ir->output, abs});

        foreign_scan_install_prefix(idir, archives, includes);
        if (auto wr = foreign_write_spec(spec, *fp, archives, includes); !wr)
            return std::unexpected(wr.error());
    }

    auto& imp = import_library(name);
    for (const auto& a : archives)
        imp.import_archive(a);
    for (const auto& d : includes)
        imp.include_dirs(d);
    for (const auto& d : opts.include_dirs)
        imp.include_dirs(d);
    for (const auto& l : opts.libs)
        imp.link_libs(l);
    return TargetRef(imp);
}

Result<TargetRef> Project::meson(const std::filesystem::path& dir, ForeignBuildOptions opts) {
    const std::filesystem::path abs = dir.is_absolute() ? dir : cwd_ / dir;
    const std::filesystem::path manifest = abs / "meson.build";
    std::error_code ec;
    if (!std::filesystem::is_regular_file(manifest, ec))
        return std::unexpected(Error {Error::Kind::Config, "meson: meson.build not found", manifest});

    const std::string name = opts.name.empty() ? abs.filename().generic_string() : opts.name;
    if (name.empty() || !detail::path_is_safe(std::string_view(name)))
        return std::unexpected(Error {Error::Kind::Config, "meson: invalid target name '" + name + "'", abs});
    for (const auto& a : opts.configure_args)
        if (!foreign_no_ctrl(a))
            return std::unexpected(Error {Error::Kind::Config, "meson: configure_args contains control characters", abs});

    auto triple = detail::apply_config(config_, host_triple());
    if (!triple)
        return std::unexpected(triple.error());

    const std::filesystem::path work = build_dir() / "foreign" / detail::triple_dir(*triple) / name;
    const std::filesystem::path bdir = work / "build";
    const std::filesystem::path idir = work / "install";
    const std::filesystem::path spec = work / "spec.json";

    auto fp = foreign_fingerprint(manifest, mode_, *triple, opts);
    if (!fp)
        return std::unexpected(fp.error());

    std::vector<std::string> archives, includes;
    if (!foreign_cache_hit(spec, *fp, idir, archives, includes)) {
        if (!os::program_exists("meson"))
            return std::unexpected(Error {Error::Kind::Toolchain, "meson: 'meson' not found on PATH"});
        if (auto r = detail::make_dirs(work); !r)
            return std::unexpected(r.error());

        std::vector<std::string> setup_argv {
            "meson", "setup", bdir.generic_string(), abs.generic_string(),
            "--prefix=" + idir.generic_string(),
            "--buildtype=" + std::string(mode_ == BuildMode::Release ? "release" : "debug"),
            "--wipe",
        };
        if (!std::filesystem::exists(bdir / "meson-private", ec))
            setup_argv.pop_back(); /* --wipe only valid on an existing build dir */
        if (!triple->target.empty()) {
            const std::filesystem::path cross_ini = work / "cross.ini";
            const std::string sys = foreign_meson_system(triple->os);
            const std::string cpu = foreign_arch_name(triple->arch);
            std::string ini =
                "[binaries]\n"
                "c = '" + detail::c_driver(triple->compiler) + "'\n"
                "cpp = '" + triple->compiler + "'\n"
                "ar = '" + triple->ar + "'\n"
                "[host_machine]\n"
                "system = '" + (sys.empty() ? "linux" : sys) + "'\n"
                "cpu_family = '" + (cpu.empty() ? "x86_64" : cpu) + "'\n"
                "cpu = '" + (cpu.empty() ? "x86_64" : cpu) + "'\n"
                "endian = 'little'\n";
            if (auto wr = detail::write_file(cross_ini, ini); !wr)
                return std::unexpected(wr.error());
            setup_argv.push_back("--cross-file=" + cross_ini.generic_string());
        }
        for (const auto& a : opts.configure_args)
            setup_argv.push_back(a);

        log::info("meson setup " + name);
        auto sr = detail::run_process(setup_argv, true, cwd_, 300);
        if (!sr)
            return std::unexpected(sr.error());
        if (sr->exit_code != 0)
            return std::unexpected(Error {Error::Kind::Command, "meson setup failed for '" + name + "':\n" + sr->output, abs});

        auto br = detail::run_process(
            std::vector<std::string> {"meson", "compile", "-C", bdir.generic_string()},
            true, cwd_, 600);
        if (!br)
            return std::unexpected(br.error());
        if (br->exit_code != 0)
            return std::unexpected(Error {Error::Kind::Command, "meson compile failed for '" + name + "':\n" + br->output, abs});

        auto ir = detail::run_process(
            std::vector<std::string> {"meson", "install", "-C", bdir.generic_string()},
            true, cwd_, 300);
        if (!ir)
            return std::unexpected(ir.error());
        if (ir->exit_code != 0)
            return std::unexpected(Error {Error::Kind::Command, "meson install failed for '" + name + "':\n" + ir->output, abs});

        foreign_scan_install_prefix(idir, archives, includes);
        if (auto wr = foreign_write_spec(spec, *fp, archives, includes); !wr)
            return std::unexpected(wr.error());
    }

    auto& imp = import_library(name);
    for (const auto& a : archives)
        imp.import_archive(a);
    for (const auto& d : includes)
        imp.include_dirs(d);
    for (const auto& d : opts.include_dirs)
        imp.include_dirs(d);
    for (const auto& l : opts.libs)
        imp.link_libs(l);
    return TargetRef(imp);
}

Result<TargetRef> Project::make(const std::filesystem::path& dir, ForeignBuildOptions opts) {
    const std::filesystem::path abs = dir.is_absolute() ? dir : cwd_ / dir;
    std::error_code ec;
    std::filesystem::path manifest = abs / "Makefile";
    if (!std::filesystem::is_regular_file(manifest, ec))
        manifest = abs / "GNUmakefile";
    if (!std::filesystem::is_regular_file(manifest, ec))
        return std::unexpected(Error {Error::Kind::Config, "make: Makefile not found", abs});

    const std::string name = opts.name.empty() ? abs.filename().generic_string() : opts.name;
    if (name.empty() || !detail::path_is_safe(std::string_view(name)))
        return std::unexpected(Error {Error::Kind::Config, "make: invalid target name '" + name + "'", abs});
    for (const auto& a : opts.configure_args)
        if (!foreign_no_ctrl(a))
            return std::unexpected(Error {Error::Kind::Config, "make: configure_args contains control characters", abs});

    auto triple = detail::apply_config(config_, host_triple());
    if (!triple)
        return std::unexpected(triple.error());

    const std::filesystem::path work = build_dir() / "foreign" / detail::triple_dir(*triple) / name;
    const std::filesystem::path idir = work / "install";
    const std::filesystem::path spec = work / "spec.json";

    auto fp = foreign_fingerprint(manifest, mode_, *triple, opts);
    if (!fp)
        return std::unexpected(fp.error());

    std::vector<std::string> archives, includes;
    if (!foreign_cache_hit(spec, *fp, idir, archives, includes)) {
        if (!os::program_exists("make"))
            return std::unexpected(Error {Error::Kind::Toolchain, "make: 'make' not found on PATH"});
        if (auto r = detail::make_dirs(idir); !r)
            return std::unexpected(r.error());

        std::vector<std::string> mk_argv {
            "make", "-C", abs.generic_string(),
            "CC=" + detail::c_driver(triple->compiler),
            "CXX=" + triple->compiler,
            "AR=" + triple->ar,
            "PREFIX=" + idir.generic_string(),
        };
        if (jobs_ > 0)
            mk_argv.push_back("-j" + std::to_string(jobs_));
        for (const auto& a : opts.configure_args)
            mk_argv.push_back(a);

        log::info("make " + name);
        auto mr = detail::run_process(mk_argv, true, cwd_, 600);
        if (!mr)
            return std::unexpected(mr.error());
        if (mr->exit_code != 0)
            return std::unexpected(Error {Error::Kind::Command, "make failed for '" + name + "':\n" + mr->output, abs});

        if (!opts.install_target.empty()) {
            mk_argv.push_back(opts.install_target);
            auto ir = detail::run_process(mk_argv, true, cwd_, 300);
            if (!ir)
                return std::unexpected(ir.error());
            if (ir->exit_code != 0)
                return std::unexpected(Error {Error::Kind::Command, "make " + opts.install_target + " failed for '" + name + "':\n" + ir->output, abs});
        }

        foreign_scan_install_prefix(idir, archives, includes);
        if (auto wr = foreign_write_spec(spec, *fp, archives, includes); !wr)
            return std::unexpected(wr.error());
    }

    auto& imp = import_library(name);
    for (const auto& a : archives)
        imp.import_archive(a);
    for (const auto& d : includes)
        imp.include_dirs(d);
    for (const auto& d : opts.include_dirs)
        imp.include_dirs(d);
    for (const auto& l : opts.libs)
        imp.link_libs(l);
    return TargetRef(imp);
}

} // namespace truss
