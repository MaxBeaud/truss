// installed — example: truss as an installed tool.
//
// This fixture has NO vendored truss source. Run it with the installed `truss`
// CLI (`./setup.sh install`, compiler- and stdlib-agnostic):
//
//   truss test
//
// `truss` locates share/truss/truss_all.hpp next to its install prefix, caches
// a per-toolchain -O3 libtruss.a under ~/.cache/truss/lib/, and compiles
// truss.cpp -> build/truss on demand.
#include "truss_all.hpp"

#include <cstdio>

int main(int argc, char** argv) {
    truss::Project proj("installed", argc, argv);

    auto& core = proj.add_static_library("core")
                     .sources_in("src");

    proj.add_executable("app")
        .sources_in("app")
        .depends_on(core);

    proj.add_executable("test_app")
        .sources_in("tests")
        .depends_on(core)
        .is_test();

    auto result = proj.build();
    if (!result)
        std::fprintf(stderr, "truss: %s\n", result.error().message.c_str());
    return result ? 0 : 1;
}
