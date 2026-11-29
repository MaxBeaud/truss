// Unit tests for `./truss update [dep...]` lockfile refresh.
module;
#include <doctest/doctest.h>

#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <unistd.h>

module truss;
import :api;
import :impl;

using namespace truss;

namespace {

bool upd_contains(std::string_view hay, std::string_view needle) {
    return hay.find(needle) != std::string_view::npos;
}

struct UpdScratchDir {
    std::filesystem::path prev;
    std::filesystem::path dir;
    std::optional<std::string> prev_xdg;
    explicit UpdScratchDir(const std::string& name) {
        prev = std::filesystem::current_path();
        dir = std::filesystem::temp_directory_path() / ("truss-update-" + name);
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        if (const char* old = std::getenv("XDG_CACHE_HOME"))
            prev_xdg = old;
        const std::string cache_dir = (dir / "xdg-cache").generic_string();
        ::setenv("XDG_CACHE_HOME", cache_dir.c_str(), 1);
        REQUIRE(chdir(dir.c_str()) == 0);
    }
    ~UpdScratchDir() {
        chdir(prev.c_str());
        if (prev_xdg)
            ::setenv("XDG_CACHE_HOME", prev_xdg->c_str(), 1);
        else
            ::unsetenv("XDG_CACHE_HOME");
    }
};

void run_git(const std::filesystem::path& repo, std::vector<std::string> args) {
    std::vector<std::string> argv {"git", "-C", repo.generic_string()};
    argv.insert(argv.end(), args.begin(), args.end());
    auto r = detail::run_process(argv, true, 30);
    REQUIRE(r.has_value());
    INFO(r->output);
    REQUIRE(r->exit_code == 0);
}

} // namespace

TEST_CASE("update: refreshes floating git branch pin in truss.lock and rejects unknown dep") {
    if (!os::program_exists("git")) {
        MESSAGE("git not found; skipping update test");
        return;
    }
    UpdScratchDir scratch {"git-refresh"};

    // Create a local git repo with v1 commit on `main`
    const std::filesystem::path remote = scratch.dir / "remote_lib";
    REQUIRE(detail::make_dirs(remote / "src").has_value());
    REQUIRE(detail::write_file(remote / "src/val.cpp", "int lib_val() { return 1; }\n").has_value());
    run_git(remote, {"init", "-b", "main"});
    run_git(remote, {"config", "user.email", "test@example.com"});
    run_git(remote, {"config", "user.name", "Test"});
    run_git(remote, {"add", "."});
    run_git(remote, {"commit", "-m", "v1"});

    const std::filesystem::path work = scratch.dir / "proj";
    REQUIRE(detail::make_dirs(work).has_value());
    REQUIRE(chdir(work.c_str()) == 0);
    const std::string git_url = "file://" + remote.generic_string();

    // 1. Initial fetch pins v1
    {
        std::vector<char*> argv {const_cast<char*>("truss"), const_cast<char*>("-n")};
        Project proj {"demo", argv};
        auto pkg = proj.fetch("mylib", {.git = git_url, .tag = "main"});
        REQUIRE(pkg.has_value());
        auto txt = detail::read_file(pkg->dir / "src/val.cpp");
        REQUIRE(txt.has_value());
        CHECK(upd_contains(*txt, "return 1;"));
    }
    auto lock1 = detail::read_file(work / "truss.lock");
    REQUIRE(lock1.has_value());
    CHECK(upd_contains(*lock1, git_url + "@main#"));

    // 2. Push v2 to the local git repo
    REQUIRE(detail::write_file(remote / "src/val.cpp", "int lib_val() { return 2; }\n").has_value());
    run_git(remote, {"add", "."});
    run_git(remote, {"commit", "-m", "v2"});

    // 3. Normal run stays offline on pinned v1
    {
        std::vector<char*> argv {const_cast<char*>("truss"), const_cast<char*>("-n")};
        Project proj {"demo", argv};
        auto pkg = proj.fetch("mylib", {.git = git_url, .tag = "main"});
        REQUIRE(pkg.has_value());
        auto txt = detail::read_file(pkg->dir / "src/val.cpp");
        REQUIRE(txt.has_value());
        CHECK(upd_contains(*txt, "return 1;"));
    }

    // 4. `./truss update mylib` refreshes to v2 and updates truss.lock
    {
        std::vector<char*> argv {
            const_cast<char*>("truss"),
            const_cast<char*>("update"),
            const_cast<char*>("mylib"),
        };
        Project proj {"demo", argv};
        auto pkg = proj.fetch("mylib", {.git = git_url, .tag = "main"});
        REQUIRE(pkg.has_value());
        REQUIRE(proj.build().has_value());
        auto txt = detail::read_file(pkg->dir / "src/val.cpp");
        REQUIRE(txt.has_value());
        CHECK(upd_contains(*txt, "return 2;"));
    }
    auto lock2 = detail::read_file(work / "truss.lock");
    REQUIRE(lock2.has_value());
    CHECK(*lock2 != *lock1);

    // 5. `./truss update unknown_pkg` returns Config error
    {
        std::vector<char*> argv {
            const_cast<char*>("truss"),
            const_cast<char*>("update"),
            const_cast<char*>("no_such_dep"),
        };
        Project proj {"demo", argv};
        auto pkg = proj.fetch("mylib", {.git = git_url, .tag = "main"});
        REQUIRE(pkg.has_value());
        auto r = proj.build();
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().kind == Error::Kind::Config);
    }
}
