// Unit tests for foreign build-system interop (make/cmake) and nested
// subproject validation.
module;
#include <doctest/doctest.h>

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <unistd.h>

module truss;
import :api;
import :impl;

using namespace truss;

namespace {

struct SubScratchDir {
    std::filesystem::path prev;
    std::filesystem::path dir;
    explicit SubScratchDir(const std::string& name) {
        prev = std::filesystem::current_path();
        dir = std::filesystem::temp_directory_path() / ("truss-subproj-" + name);
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        REQUIRE(chdir(dir.c_str()) == 0);
    }
    ~SubScratchDir() { chdir(prev.c_str()); }
};

} // namespace

TEST_CASE("foreign: make() builds, installs, caches, and links a static library") {
    if (!os::program_exists("make")) {
        MESSAGE("make not found; skipping make() e2e test");
        return;
    }
    SubScratchDir scratch {"make-e2e"};

    // Minimal Makefile library
    REQUIRE(detail::write_file("ext/mylib.h", "#pragma once\nint ext_answer(void);\n").has_value());
    REQUIRE(detail::write_file("ext/mylib.c", "#include \"mylib.h\"\nint ext_answer(void) { return 42; }\n").has_value());
    REQUIRE(detail::write_file(
                "ext/Makefile",
                "all: libmylib.a\n"
                "libmylib.a: mylib.c\n"
                "\t$(CC) -c mylib.c -o mylib.o\n"
                "\t$(AR) rcs libmylib.a mylib.o\n"
                "install: libmylib.a\n"
                "\tmkdir -p $(PREFIX)/lib $(PREFIX)/include\n"
                "\tcp libmylib.a $(PREFIX)/lib/\n"
                "\tcp mylib.h $(PREFIX)/include/\n")
                .has_value());
    REQUIRE(detail::write_file(
                "main.cpp",
                "extern \"C\" { #include \"mylib.h\"\n }\n"
                "int main() { return ext_answer() == 42 ? 0 : 1; }\n")
                .has_value());
    // Fix preprocessor directive on its own line
    REQUIRE(detail::write_file(
                "main.cpp",
                "extern \"C\" {\n#include \"mylib.h\"\n}\n"
                "int main() { return ext_answer() == 42 ? 0 : 1; }\n")
                .has_value());

    std::vector<char*> argv {const_cast<char*>("truss")};
    Project proj {"demo", argv};
    auto ext = proj.make("ext");
    INFO((ext ? "ok" : ext.error().message));
    REQUIRE(ext.has_value());
    proj.add_executable("app").sources("main.cpp").depends_on(*ext);
    REQUIRE(proj.build().has_value());

    // Second invocation hits configure-skip spec cache
    {
        Project proj2 {"demo", argv};
        auto ext2 = proj2.make("ext");
        REQUIRE(ext2.has_value());
    }

    // Run built app
    std::filesystem::path app_bin;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(scratch.dir / "build/debug/bin")) {
        if (entry.path().filename() == "app") {
            app_bin = entry.path();
            break;
        }
    }
    REQUIRE_FALSE(app_bin.empty());
    auto run = os::run({app_bin.generic_string()});
    REQUIRE(run.has_value());
    CHECK(run->exit_code == 0);
}

TEST_CASE("foreign: missing manifest returns Config error") {
    SubScratchDir scratch {"missing-manifest"};
    REQUIRE(detail::make_dirs("empty_dir").has_value());
    std::vector<char*> argv {const_cast<char*>("truss"), const_cast<char*>("-n")};
    Project proj {"demo", argv};
    auto r1 = proj.cmake("empty_dir");
    REQUIRE_FALSE(r1.has_value());
    CHECK(r1.error().kind == Error::Kind::Config);
    auto r2 = proj.meson("empty_dir");
    REQUIRE_FALSE(r2.has_value());
    CHECK(r2.error().kind == Error::Kind::Config);
    auto r3 = proj.make("empty_dir");
    REQUIRE_FALSE(r3.has_value());
    CHECK(r3.error().kind == Error::Kind::Config);
}

TEST_CASE("cross: Config::sysroot emits --sysroot= on clang/gcc and errors on zig/msvc") {
    {
        auto t = detail::apply_config(
            Config().toolchain(Toolchain::LLVM).target("aarch64-linux-gnu").sysroot("/opt/arm64-sysroot"),
            host_triple());
        REQUIRE(t.has_value());
        CHECK(t->sysroot == "/opt/arm64-sysroot");
        auto cf = detail::build_flags(*t, BuildMode::Debug, CppStandard::Cpp23, Warnings::Default,
                                      DebugInfo::Default, Optimization::Default, Sanitizer::None,
                                      Lto::None, Hardening::None, false, {}, {}, {});
        REQUIRE(cf.has_value());
        CHECK(cf->compile.find("--sysroot=\"/opt/arm64-sysroot\"") != std::string::npos);
        CHECK(cf->compile_c.find("--sysroot=\"/opt/arm64-sysroot\"") != std::string::npos);
        auto lf = detail::link_flags(*t, BuildMode::Debug, DebugInfo::Default, Sanitizer::None,
                                     Lto::None, Hardening::None, {}, {}, {}, {}, {});
        REQUIRE(lf.has_value());
        CHECK(lf->driver.find("--sysroot=\"/opt/arm64-sysroot\"") != std::string::npos);
    }
    {
        auto tz = detail::apply_config(
            Config().toolchain(Toolchain::Zig).sysroot("/opt/sysroot"),
            host_triple());
        REQUIRE_FALSE(tz.has_value());
        CHECK(tz.error().kind == Error::Kind::Config);
    }
    {
        auto tm = detail::apply_config(
            Config().compiler("clang-cl").sysroot("/opt/sysroot"),
            host_triple());
        REQUIRE_FALSE(tm.has_value());
        CHECK(tm.error().kind == Error::Kind::Config);
    }
}
