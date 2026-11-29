// Unit tests for `./truss why <target>` dependency path queries.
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

bool why_contains(std::string_view hay, std::string_view needle) {
    return hay.find(needle) != std::string_view::npos;
}

struct WhyScratchDir {
    std::filesystem::path prev;
    std::filesystem::path dir;
    explicit WhyScratchDir(const std::string& name) {
        prev = std::filesystem::current_path();
        dir = std::filesystem::temp_directory_path() / ("truss-why-" + name);
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        REQUIRE(chdir(dir.c_str()) == 0);
    }
    ~WhyScratchDir() { chdir(prev.c_str()); }
};

} // namespace

TEST_CASE("why: dependency chains, custom command uses, unreachable, and unknown target") {
    WhyScratchDir dir {"graph"};
    REQUIRE(detail::write_file("core.cpp", "int c() { return 1; }\n").has_value());
    REQUIRE(detail::write_file("mid.cpp", "int c(); int m() { return c(); }\n").has_value());
    REQUIRE(detail::write_file("app.cpp", "int m(); int main() { return m(); }\n").has_value());
    REQUIRE(detail::write_file("tool.cpp", "int main() { return 0; }\n").has_value());
    REQUIRE(detail::write_file("orphan.cpp", "int o() { return 0; }\n").has_value());

    SUBCASE("explain_why reports direct, transitive, uses, and unreachable paths") {
        std::vector<char*> argv {const_cast<char*>("truss")};
        Project proj {"demo", argv};
        auto& core = proj.add_static_library("core").sources("core.cpp");
        auto& mid = proj.add_static_library("mid").sources("mid.cpp").depends_on(core);
        auto& tool = proj.add_executable("gen_tool").sources("tool.cpp").build_by_default(false);
        auto& gen = proj.add_custom_command("gen_hdr").uses(tool).command({"$tool", "$out"});
        auto& app = proj.add_executable("app").sources("app.cpp").depends_on(mid).depends_on(gen);
        auto& orphan = proj.add_static_library("orphan").sources("orphan.cpp").build_by_default(false);
        (void)app;
        (void)orphan;

        std::vector<detail::ResolvedTarget> resolved;
        auto push_rt = [&](Target& t, std::string out) {
            detail::ResolvedTarget rt;
            rt.target = &t;
            rt.output = std::move(out);
            resolved.push_back(std::move(rt));
        };
        push_rt(core, "build/debug/lib/libcore.a");
        push_rt(mid, "build/debug/lib/libmid.a");
        push_rt(tool, "build/debug/bin/gen_tool");
        push_rt(gen, "");
        push_rt(app, "build/debug/bin/app");
        push_rt(orphan, "build/debug/lib/liborphan.a");

        auto core_lines = detail::explain_why(resolved, "", "core");
        REQUIRE(core_lines.has_value());
        bool saw_chain = false;
        for (const auto& l : *core_lines)
            if (why_contains(l, "all -> app (executable) -> mid (static_lib) -> core (static_lib)"))
                saw_chain = true;
        CHECK(saw_chain);

        auto tool_lines = detail::explain_why(resolved, "", "gen_tool");
        REQUIRE(tool_lines.has_value());
        bool saw_uses = false;
        for (const auto& l : *tool_lines)
            if (why_contains(l, "-[uses]-> gen_tool (executable)"))
                saw_uses = true;
        CHECK(saw_uses);

        auto orphan_lines = detail::explain_why(resolved, "", "orphan");
        REQUIRE(orphan_lines.has_value());
        REQUIRE(orphan_lines->size() == 1);
        CHECK(why_contains((*orphan_lines)[0], "not reachable from 'all'"));

        auto missing = detail::explain_why(resolved, "", "does_not_exist");
        REQUIRE_FALSE(missing.has_value());
        CHECK(missing.error().kind == Error::Kind::Config);
    }

    SUBCASE("CLI `./truss why core` succeeds without invoking samurai") {
        std::vector<char*> argv {
            const_cast<char*>("truss"),
            const_cast<char*>("why"),
            const_cast<char*>("core"),
        };
        Project proj {"demo", argv};
        auto& core = proj.add_static_library("core").sources("core.cpp");
        proj.add_executable("app").sources("app.cpp").depends_on(core);
        REQUIRE(proj.build().has_value());
    }

    SUBCASE("CLI `./truss why` without target is a Config error") {
        std::vector<char*> argv {const_cast<char*>("truss"), const_cast<char*>("why")};
        Project proj {"demo", argv};
        proj.add_executable("app").sources("app.cpp");
        auto r = proj.build();
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().kind == Error::Kind::Config);
    }
}
