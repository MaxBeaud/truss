// truss's own build script — truss building truss, and the shipped CLI.
//
// Build the first ./truss with ./setup.sh build (plain clang++), then
// `./truss debug` rebuilds truss with truss. Unit tests (doctest) run through
// ./setup.sh unit and are not part of the self-host graph.
//
// This file is also the CLI front-end (`truss init`, and the usage printed
// outside a checkout): cli/init.hpp is compiled into every binary, with its
// templates #embed'ed (~3 KB). `truss-dist` differs only in static linking.
//
// Standard headers must precede `import truss;` for GCC C++20/26 modules
// (including the ones used by cli/init.hpp so their guards are already set).
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <expected>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#ifdef TRUSS_USE_AMALGAM
#include "truss_all.hpp"
#else
import truss;
#endif

#include "cli/init.hpp"

int main(int argc, char** argv) {
    /* CLI verbs first; outside a truss checkout, either bootstrap/run the
     * project's truss.cpp or print top-level usage */
    const std::span<char* const> args(argv, static_cast<std::size_t>(argc));
    if (args.size() >= 2 && std::string_view(args[1]) == "init")
        return truss::cli::init(args.subspan(2));
    if (args.size() >= 2 && std::string_view(args[1]) == "--bootstrap-only")
        return truss::cli::run_project(".", {}, true);
    if (std::error_code ec; !std::filesystem::exists("src/api.cppm", ec)) {
        if (std::filesystem::is_regular_file("truss.cpp", ec))
            return truss::cli::run_project(".", args.subspan(1));
        const bool want_help = args.size() >= 2
            && (std::string_view(args[1]) == "-h" || std::string_view(args[1]) == "--help"
                || std::string_view(args[1]) == "help");
        std::fputs("usage: truss init [--vendor] <project-name|.>  scaffold a new truss project\n"
                   "       truss [debug|release] [cmd...]          build/run the truss.cpp project in cwd\n",
                   want_help ? stdout : stderr);
        return args.size() >= 2 && !want_help ? 2 : 0;
    }

    truss::Project proj{"truss", argc, argv};

    /* vendored samurai (C17): samu.c excluded, its main() is replaced by
     * src/samu/shim.c; warnings off since upstream code is unmodified */
    auto& samu = proj.add_static_library("samu")
                     .warnings(truss::Warnings::None)
                     .defines({"_DEFAULT_SOURCE", "_POSIX_C_SOURCE=200809L"})
                     .sources_in("vendor/samurai")
                     .remove_source("vendor/samurai/samu.c");

    /* truss itself: module interface units (.cppm in src/), implementation
     * units (.cpp in src/core/) and the samurai shim (.c in src/samu/) */
    auto& lib = proj.add_static_library("truss-lib")
                    .sources_in("src")
                    .include_dirs({"vendor/samurai", "vendor"})
                    .defines({"_DEFAULT_SOURCE", "_POSIX_C_SOURCE=200809L"})
                    .cpp_standard(truss::CppStandard::Cpp26)
                    .depends_on(samu);

    /* the CLI: this very file, compiled against the truss module built above */
    proj.add_executable("truss")
        .sources("truss.cpp")
        .cpp_standard(truss::CppStandard::Cpp26)
        .depends_on(lib);

    /* the shippable binary: same source, every dependency and the C++ runtime
     * (libstdc++/libgcc) linked statically -> needs only glibc at runtime.
     * Build just this one: ./truss release --target truss-dist */
    proj.add_executable("truss-dist")
        .sources("truss.cpp")
        .cpp_standard(truss::CppStandard::Cpp26)
        .static_deps()
        .static_stdlib(truss::StaticStdlib::Gcc)
        .depends_on(lib);
    
    auto result = proj.build(); /* build() logs its own errors */
    if (!result)
        return 1;

    /* compdb after build(): compile_commands needs the generated manifest,
     * so a fresh checkout must build first */
    if (auto cc = proj.compile_commands(); !cc) {
        truss::log::error(cc.error());
        return 1;
    }
    return 0;
}
