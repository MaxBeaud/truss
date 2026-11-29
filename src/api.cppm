/**
 * \file api.cppm
 * \brief truss public types partition (`import truss;` is all consumers need).
 *
 * Re-exported by the primary interface (src/truss.cppm), so consumers only
 * ever write `import truss;`. Kept as a partition because module units of
 * `truss` cannot import the primary interface of their own module.
 */
module;
#include <charconv>
#include <concepts>
#include <coroutine>
#include <cstddef>
#include <exception>
#include <expected>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

export module truss:api;

export namespace truss {

/**
 * \defgroup grp_api Public API
 * \brief Everything `import truss;` sees: the Project/Target builder model,
 *        Config, Error/Result, the enums, and the os/fs/log helper namespaces.
 *
 * Start at \ref truss::Project "Project" (the build script's entry point) and
 * \ref truss::Target "Target" (the options holder); the os/fs/log namespaces
 * cover what build scripts otherwise shell out for. The implementation lives
 * in the \ref grp_internals "Internals" group, invisible to `import truss;`.
 * \{
 */

inline constexpr std::string_view kVersion = "1.0.0";

/// Target operating system.
enum class Os {
    Unknown = 0, ///< not detected / not recognized
    Linux, Windows, MacOS, FreeBSD, Android, Emscripten, ///< supported platforms
};
/// Target instruction set.
enum class Arch {
    Unknown = 0, ///< not detected / not recognized
    X64, X86, Arm64, Arm32, Riscv64, Ppc64, S390x, Wasm32, ///< supported ISAs
};
/// Compiler driver dialect (flag syntax family).
enum class CompilerFamily {
    Unknown = 0,   ///< unrecognized driver (clear error at build time)
    Gcc, Clang,    ///< GNU and clang driver flag syntax
    Msvc,          ///< cl.exe / clang-cl syntax (validated with clang-cl)
    Tcc,           ///< detected but not supported by truss
};
/// Debug or release; `Default` option values resolve per mode.
enum class BuildMode { Debug, Release };

/// C++ standard (`Default` = C++23).
enum class CppStandard { Default = 0, Cpp11, Cpp14, Cpp17, Cpp20, Cpp23, Cpp26 };
/// C standard for a target's `.c` sources (`Default` = gnu17, today's default).
enum class CStandard {
    Default = 0, ///< `-std=gnu17` (GNU extensions on)
    C99,         ///< `-std=c99`
    C11,         ///< `-std=c11`
    C17,         ///< `-std=c17`
    C23,         ///< `-std=c23` (MSVC has no C23 mode)
};
/// Warning level (`Default` = -Wall -Wextra).
enum class Warnings {
    Default = 0, ///< -Wall -Wextra
    None,        ///< -w
    Minimal,     ///< -Wall
    All,         ///< -Wall -Wextra
    Pedantic,    ///< -Wall -Wextra -Wpedantic
};
/// Debug symbol level (`Default` resolves per mode).
enum class DebugInfo {
    Default = 0, ///< Full in debug, None in release
    None,        ///< -g0
    Minimal,     ///< -g1
    Medium,      ///< -g2
    Full,        ///< -g3 (MSVC: /Z7, embedded — no PDB races)
};
/// Optimization level.
enum class Optimization {
    Default = 0, ///< -O0 in debug, -O2 in release
    None,        ///< -O0
    O1, O2,      ///< -O1 / -O2
    Size,        ///< -Os
    O3,          ///< -O3 (MSVC: /O2)
};
/// Sanitizer set.
enum class Sanitizer {
    Default = 0, ///< off
    None,        ///< explicitly off
    Address,     ///< -fsanitize=address (+ -fno-omit-frame-pointer)
    Ub,          ///< -fsanitize=undefined
    All,         ///< address + undefined
};
/// Link-time optimization.
enum class Lto {
    Default = 0, ///< off
    None,        ///< explicitly off
    Full,        ///< -flto=full (MSVC: /GL + /LTCG)
    Thin,        ///< -flto=thin (no MSVC equivalent: maps to /GL)
};
/**
 * \brief Compiler/linker hardening tiers.
 * `Default` resolves to Light (truss's default hardening stack); None opts out.
 * See README "Hardening" for the per-tier flag tables.
 */
enum class Hardening {
    Default = 0, ///< resolves to Light
    None,        ///< no hardening flags
    Light,       ///< stack protector + hardened link (relro/full-bind/no-exec stack)
    Medium,      ///< Light + pattern-filled uninit locals, CFI, stack-clash (x86-64), libc++ hardened mode
    Max,         ///< Medium + libc++ debug mode + libstdc++ assertions
};

/**
 * \brief How .cppm sources in a user target get compiled and wired.
 * Auto (the default): BMI edges for every .cppm; consumers are wired from a
 * fast regex scan of each file's import declarations (heuristic: can miss
 * macro-generated imports; comments/strings/raw strings and header-unit
 * imports are correctly ignored).
 * Manual: same wiring but the import lists come from clang-scan-deps
 * (p1689) at configure time — authoritative, at ~10 ms per TU; clang only.
 */
enum class ModulesMode {
    Default = 0, ///< resolves to Auto
    Off,         ///< no BMI wiring (.cppm sources become a Config error)
    Auto,        ///< BMI edges + authoritative compiler scan (clang-scan-deps / GCC
                 ///< -fdeps-format) with the hand-rolled lexer as fallback
    Manual,      ///< import lists from clang-scan-deps / GCC -fdeps-format
                 ///< (authoritative, ~10 ms/TU; clang and GCC only — an error otherwise)
};

/// C++ standard library selection (emitted as -stdlib= on compile + link).
enum class StdLib {
    Default = 0, ///< compiler's default stdlib (no -stdlib= emitted)
    Libstdcxx,   ///< -stdlib=libstdc++ (clang only)
    Libcxx,      ///< -stdlib=libc++ (clang only; g++ + libc++ is a Config error)
};
/// Named toolchain bundles: expands to compiler + stdlib + archiver.
enum class Toolchain {
    Default = 0, ///< host defaults (no override)
    LLVM,        ///< clang++ + libc++ + llvm-ar
    GCC,         ///< g++ + libstdc++ + ar
    Zig,         ///< `zig c++` + zig's bundled libc++ + `zig ar` (clang flag dialect; cross-compiles via Config::target)
};

/**
 * \brief C++ runtime linked statically into an executable / shared library
 * (Target::static_stdlib). The C library stays dynamic except with Musl.
 */
enum class StaticStdlib {
    Default = 0, ///< no static runtime (driver default: everything dynamic)
    Gcc,         ///< libstdc++ + libgcc: -static-libstdc++ -static-libgcc (g++, or clang with libstdc++)
    Llvm,        ///< libc++ + libc++abi archives (clang with stdlib(Libcxx); always the case with zig)
    Musl,        ///< fully static binary (-static) against musl: zig + a *-musl target, or a musl-targeting driver
};

/**
 * \brief fetch() sources. Exactly one pair must be set:
 *  - git + tag   : shallow clone pinned to a tag/branch/commit
 *  - url + sha256: tarball (.tar.gz/.tar.xz) verified against the hash
 */
struct FetchOptions {
    std::string git;    ///< repository URL
    std::string tag;    ///< tag / branch / commit to pin
    std::string url;    ///< tarball URL
    std::string sha256; ///< expected tarball hash
    /// Wall-clock budget for the download in seconds (0 = no limit); below it,
    /// transfers are also aborted after 30 s at under 1 KiB/s (a stalled
    /// mirror must hang the build, and the lockfile, forever). Default 900 s.
    int timeout {900};
};

/// Options for foreign build-system dependencies (`cmake()`, `meson()`, `make()`).
struct ForeignBuildOptions {
    std::string name;                        ///< target name (default: directory basename)
    std::vector<std::string> configure_args; ///< extra args forwarded to cmake/meson/make
    std::vector<std::string> libs;           ///< explicit link library names (optional)
    std::vector<std::string> include_dirs;   ///< extra include directories (optional)
    std::string install_target {"install"};  ///< make install target (empty skips install)
};

/// A fetched dependency materialized under `build/\<mode\>/packages/\<name\>`.
struct Package {
    std::string name;           ///< package name as requested
    std::filesystem::path dir;  ///< materialized directory (feed to add_subdirectory)
};

/// Artifact kind of a Target.
enum class TargetKind {
    Executable,      ///< linked binary under build/{mode}/bin/
    StaticLibrary,   ///< .a / .lib under build/{mode}/lib/
    SharedLibrary,   ///< .so / .dll under build/{mode}/lib/
    Interface,       ///< header-only: usage requirements only, no artifact
    ImportedLibrary, ///< prebuilt artifact(s) on disk (import_library()): linked
                     ///< verbatim into dependents, never built by truss
    CustomCommand,   ///< runs a command at build time (add_custom_command());
                     ///< its outputs feed other targets as implicit inputs
};

/**
 * \brief A range whose elements can name a string (vector<string>,
 * initializer_list of const char*, spans...). Deliberately excludes a bare
 * char literal/array so `include_dirs("include")` picks the single-string
 * overload instead.
 */
template <class R>
concept StringRange = std::ranges::range<R> &&
                      std::convertible_to<std::ranges::range_value_t<R>, std::string_view>;

/// Error carried by every fallible truss operation (no exceptions).
struct Error {
    /// Error category.
    enum class Kind {
        Io,        ///< filesystem / stream failure
        Config,    ///< bad build-script input (bad name, unknown target, ...)
        Command,   ///< a spawned process failed
        Fetch,     ///< dependency download/verification failed
        Toolchain, ///< required tool missing or unsupported
        Internal,  ///< truss invariant violated (please report)
    };
    Kind kind {Kind::Internal};                   ///< category
    std::string message;                          ///< human-readable, multi-line OK
    std::optional<std::filesystem::path> path {}; ///< offending file/dir when known
};

/// Result of a fallible operation: a value or an Error.
template <class T>
using Result = std::expected<T, Error>;

/**
 * \brief Synchronous coroutine generator (range-for compatible).
 *
 * Shape adapted from cppcoro::generator (MIT, Lewis Baker). truss uses this
 * instead of std::generator because libc++ still lacks the `<generator>`
 * header (P2502R2, llvm/llvm-project#105226) while truss's own stdlib is
 * libc++; when libc++ ships it this becomes an alias for std::generator and
 * call sites are unchanged. Move-only; the coroutine produces values lazily
 * on iteration.
 */
template <class T>
class generator {
public:
    struct promise_type {
        std::optional<T> value;
        std::exception_ptr exception;
        generator get_return_object() { return generator {handle_t::from_promise(*this)}; }
        std::suspend_always initial_suspend() noexcept { return {}; }
        std::suspend_always final_suspend() noexcept { return {}; }
        std::suspend_always yield_value(T v) { value.emplace(std::move(v)); return {}; }
        void return_void() {}
        void unhandled_exception() { exception = std::current_exception(); }
    };
    using handle_t = std::coroutine_handle<promise_type>;

    /// Input iterator over the lazily produced values.
    class iterator {
    public:
        using iterator_category = std::input_iterator_tag;
        using value_type = T;
        using difference_type = std::ptrdiff_t;
        using reference = const T&;
        using pointer = const T*;

        iterator() = default;
        explicit iterator(handle_t h) : handle_(h) {}
        const T& operator*() const { return *handle_.promise().value; }
        const T* operator->() const { return &*handle_.promise().value; }
        iterator& operator++() {
            handle_.resume();
            if (handle_.done()) {
                if (handle_.promise().exception)
                    std::rethrow_exception(handle_.promise().exception);
                handle_ = {};
            }
            return *this;
        }
        void operator++(int) { ++*this; }
        friend bool operator==(const iterator& it, std::default_sentinel_t) {
            return !it.handle_ || it.handle_.done();
        }
        friend bool operator==(std::default_sentinel_t s, const iterator& it) { return it == s; }

    private:
        handle_t handle_ {};
    };

    explicit generator(handle_t h) : handle_(h) {}
    generator(const generator&) = delete;
    generator& operator=(const generator&) = delete;
    generator(generator&& other) noexcept
        : handle_(std::exchange(other.handle_, {})), started_(std::exchange(other.started_, false)) {}
    generator& operator=(generator&& other) noexcept {
        if (this != &other) {
            if (handle_) handle_.destroy();
            handle_ = std::exchange(other.handle_, {});
            started_ = std::exchange(other.started_, false);
        }
        return *this;
    }
    ~generator() {
        if (handle_) handle_.destroy();
    }

    iterator begin() {
        if (!handle_ || handle_.done()) /* moved-from or exhausted: empty range */
            return iterator {};
        if (!started_) {
            started_ = true;
            handle_.resume();
            if (handle_.done()) {
                if (handle_.promise().exception)
                    std::rethrow_exception(handle_.promise().exception);
                return iterator {};
            }
        }
        return iterator {handle_};
    }
    std::default_sentinel_t end() { return {}; }

private:
    handle_t handle_ {};
    bool started_ {false};
};

/// A compiler target: host by default, cross-compilable by override.
struct TargetTriple {
    Os os {Os::Unknown};                        ///< target OS
    Arch arch {Arch::Unknown};                  ///< target ISA
    CompilerFamily family {CompilerFamily::Unknown}; ///< flag dialect
    std::string compiler;                       ///< compiler driver, e.g. "clang++"
    std::string ar;                             ///< archiver, e.g. "llvm-ar"
    std::string linker;                         ///< -fuse-ld= override ("" = driver default)
    StdLib stdlib {StdLib::Default};            ///< stdlib selection (Default = compiler default)
    /// Cross-compilation target triple, e.g. "aarch64-linux-musl" ("" = native).
    /// Emitted as `--target=` (clang/clang-cl) or `-target` (zig); GCC
    /// cross-compiles through a target-prefixed driver instead (Config error).
    std::string target;
    /// Cross-compilation sysroot directory ("" = none), emitted as `--sysroot=`
    /// on compile and link lines for Clang and GCC.
    std::string sysroot;
};

/// Triple of the machine truss itself runs on (compiler from $CXX when set).
/// \\return os/arch/family detected from predefined macros, plus default
///         driver and archiver (llvm-ar for clang when available).
TargetTriple host_triple();

/**
 * \brief Host introspection + program lookup for build scripts.
 *
 * The platform predicates are `consteval` (predefined macros): they describe
 * the machine the build script is compiled on — truss's distribution model
 * guarantees the same compiler builds the BMIs and the script — and work in
 * `if constexpr`. The rest are runtime facts (env, PATH, syscalls).
 */
namespace os {

/// OS of the host (compile-time, from predefined macros).
consteval Os host_os() {
#if defined(__EMSCRIPTEN__)
    return Os::Emscripten;
#elif defined(__ANDROID__)
    return Os::Android;
#elif defined(__linux__) || defined(__gnu_linux__)
    return Os::Linux;
#elif defined(_WIN32) || defined(__WIN32__)
    return Os::Windows;
#elif defined(__APPLE__) || defined(__MACH__)
    return Os::MacOS;
#elif defined(__FreeBSD__)
    return Os::FreeBSD;
#else
    return Os::Unknown;
#endif
}
/// ISA of the host (compile-time, from predefined macros).
consteval Arch host_arch() {
#if defined(__x86_64__) || defined(_M_X64)
    return Arch::X64;
#elif defined(__aarch64__) || defined(_M_ARM64)
    return Arch::Arm64;
#elif defined(__i386__) || defined(_M_IX86)
    return Arch::X86;
#elif defined(__arm__) || defined(_M_ARM)
    return Arch::Arm32;
#elif defined(__riscv) && (__riscv_xlen == 64)
    return Arch::Riscv64;
#elif defined(__powerpc64__) || defined(__ppc64__)
    return Arch::Ppc64;
#elif defined(__s390x__)
    return Arch::S390x;
#elif defined(__wasm32__)
    return Arch::Wasm32;
#else
    return Arch::Unknown;
#endif
}
/// Compiler family of the compiler compiling the script (compile-time).
consteval CompilerFamily host_family() {
#if defined(__clang__)
    return CompilerFamily::Clang;
#elif defined(__GNUC__)
    return CompilerFamily::Gcc;
#elif defined(_MSC_VER)
    return CompilerFamily::Msvc;
#else
    return CompilerFamily::Unknown;
#endif
}

/// Host predicates (compile-time; usable in `if constexpr`).
consteval bool is_linux()   { return host_os() == Os::Linux; }
/// \\copydoc is_linux
consteval bool is_windows() { return host_os() == Os::Windows; }
/// \\copydoc is_linux
consteval bool is_macos()   { return host_os() == Os::MacOS; }

/**
 * \brief Locate a program: fork-free $PATH walk + access(X_OK) (a name
 * containing '/' is checked directly). Results (including misses) are
 * memoized for the process lifetime.
 * \param name program name or path.
 * \return absolute path, or nullopt when not found / not executable.
 */
std::optional<std::filesystem::path> find_program(std::string_view name);
/// \brief find_program() for const char* (sugar overload for C-string literals).
inline std::optional<std::filesystem::path> find_program(const char* name) {
    return find_program(std::string_view(name));
}
/**
 * \brief find_program() for several candidates; first hit wins
 * (e.g. find_program({"clang++-19", "clang++"})).
 * \param names candidate names, tried in order.
 * \return the first program found, or nullopt if none is.
 */
std::optional<std::filesystem::path> find_program(std::initializer_list<std::string_view> names);
/// True when find_program(name) succeeds; memoized.
bool program_exists(std::string_view name);
/**
 * \brief Multi-program precondition checks over find_program (memoized).
 * \param names program names to check
 * \return all_programs: every name is installed; any_program: at least one is.
 */
bool all_programs(std::initializer_list<std::string_view> names);
/// \\copydoc all_programs
bool any_program(std::initializer_list<std::string_view> names);

/// Environment variable value; nullopt when unset or empty.
std::optional<std::string> env(std::string_view name);
/// \brief env() for const char* (sugar overload for C-string literals).
inline std::optional<std::string> env(const char* name) { return env(std::string_view(name)); }
/// Types env(name, def) can parse into.
template <class T>
concept EnvParsable = std::same_as<T, bool> || std::integral<T> || std::floating_point<T> ||
                      std::same_as<T, std::string>;

/**
 * \brief Environment variable parsed into T (type deduced from `def`).
 * Lenient by design: unset, empty, or unparseable values yield `def` — a
 * garbage JOBS=banana must not kill a build script. bool accepts
 * 1/true/on/yes/y and 0/false/off/no/n (case-insensitive); numbers use
 * std::from_chars and must consume the whole value.
 * \param name variable name
 * \param def default value; also selects the parsed type
 */
template <EnvParsable T>
T env(std::string_view name, T def) {
    const auto value = env(name);
    if (!value || value->empty())
        return def;
    if constexpr (std::same_as<T, bool>) {
        std::string lower;
        lower.reserve(value->size());
        for (const char c : *value)
            lower.push_back(c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c);
        if (lower == "1" || lower == "true" || lower == "on" || lower == "yes" || lower == "y")
            return true;
        if (lower == "0" || lower == "false" || lower == "off" || lower == "no" || lower == "n")
            return false;
        return def;
    } else if constexpr (std::same_as<T, std::string>) {
        return *value;
    } else {
        T parsed {};
        const auto [end, ec] = std::from_chars(value->data(), value->data() + value->size(), parsed);
        if (ec == std::errc {} && end == value->data() + value->size())
            return parsed;
        return def;
    }
}
/// Sugar so `env("CXX", "g++")` deduces std::string instead of char[N].
inline std::string env(std::string_view name, const char* def) { return env<std::string>(name, std::string(def)); }

// --- machine specs (runtime facts; unsupported probes -> nullopt / 0) ---
/// Logical CPU count (std::thread::hardware_concurrency; 0 if unknown).
unsigned cpu_count();
/// Physical RAM in bytes (0 when the probe is unsupported).
std::uint64_t memory_bytes();
/**
 * \brief Human-readable OS version: Linux PRETTY_NAME from /etc/os-release,
 * else "<sysname> <release>" from uname.
 */
std::optional<std::string> os_version();
/// Hostname (gethostname); nullopt on failure.
std::optional<std::string> hostname();
/// System temp directory ($TMPDIR else /tmp); query only, creates nothing.
std::filesystem::path temp_dir();
/**
 * \brief Search for truss module BMI files in standard installation paths.
 * Searches in order: TRUSS_INSTALL_PREFIX (if set), same directory as the truss
 * executable, .local/lib/truss (relative to cwd), ~/.local/lib/truss,
 * /usr/local/lib/truss, /usr/lib/truss.
 * \return vector of paths where truss BMIs were found, or empty if not found.
 */
std::vector<std::filesystem::path> find_truss_modules();
/**
 * \brief Locate the single-header amalgamated truss_all.hpp.
 * Searches in order: project_dir/truss_all.hpp, project_dir/vendor/truss_all.hpp,
 * TRUSS_INSTALL_PREFIX/share/truss/truss_all.hpp, sibling share/truss/ next to
 * the running truss executable, ~/.local/share/truss/truss_all.hpp,
 * /usr/local/share/truss/truss_all.hpp, /usr/share/truss/truss_all.hpp.
 * \param project_dir Project root to check for vendored truss_all.hpp first.
 * \return Canonical path to truss_all.hpp, or nullopt if not found.
 */
std::optional<std::filesystem::path> find_truss_amalgam(const std::filesystem::path& project_dir = ".");
// --- process (for task() bodies) ---
/// Outcome of a spawned process.
struct ProcessResult {
    int exit_code {0};   ///< waitpid status (128+signal on death by signal)
    std::string output;  ///< captured stdout+stderr (capture() only)
};
/// Where run()/capture() execute; empty cwd = inherit.
struct RunOptions {
    std::filesystem::path cwd {};
    /// Wall-clock budget for the child in seconds (0 = no limit). On expiry
    /// the child's whole process group is killed and a Command error is
    /// returned. Default 600 s: a hung child (or a grandchild inheriting the
    /// capture pipe) must not wedge the build forever. Negative values are
    /// rejected by run()/capture().
    int timeout {600};
};
/**
 * \brief Spawn argv (argv[0] searched on PATH); stdio passes through.
 * Spawn failure is an Error; a non-zero exit_code is a normal result.
 */
Result<ProcessResult> run(std::span<const std::string> argv, RunOptions = {});
/// \\copydoc run, with stdout+stderr captured into ProcessResult::output.
Result<ProcessResult> capture(std::span<const std::string> argv, RunOptions = {});
/// run() with a brace-enclosed argument list.
Result<ProcessResult> run(std::initializer_list<std::string> argv, RunOptions opts = {});
/// capture() with a brace-enclosed argument list.
Result<ProcessResult> capture(std::initializer_list<std::string> argv, RunOptions opts = {});
/**
 * \brief RAII unique temp directory (mkdtemp "truss-XXXXXX" under
 * temp_dir()): removed on destruction, move-only.
 * truss uses it internally for scratch work (scan-deps, fetch staging).
 */
class temp_scope {
public:
    temp_scope();  ///< dir creation failure leaves path() empty; check valid().
    temp_scope(const temp_scope&) = delete;
    temp_scope& operator=(const temp_scope&) = delete;
    temp_scope(temp_scope&&) noexcept;
    temp_scope& operator=(temp_scope&&) noexcept;
    ~temp_scope();  ///< removes the tree; never throws
    const std::filesystem::path& path() const;
    bool valid() const { return !dir_.empty(); }
    /// Keep the contents (skip cleanup) — e.g. to hand results to the caller.
    void release() { dir_.clear(); }
private:
    std::filesystem::path dir_;
};

} // namespace os

/**
 * \brief Filesystem helpers for build scripts: globbing, traversal, text I/O.
 *
 * Non-throwing throughout (error_code overloads internally); fallible
 * operations return Result, "not found" queries return nullopt.
 */
namespace fs {

/// glob(): single pattern. `*` within one path component, `**` across
/// components, `?` one char, `{a,b}` alternation. Hidden entries are skipped;
/// results are sorted, deduplicated, relative to the current directory.
Result<std::vector<std::filesystem::path>> glob(std::string_view pattern);
/// glob(): several patterns, one tree walk per distinct scan root.
Result<std::vector<std::filesystem::path>> glob(std::initializer_list<std::string_view> patterns);

/// walk() depth value for "no limit".
inline constexpr int walk_unlimited = -1;

/// Options for walk().
struct WalkOptions {
    int depth {walk_unlimited}; ///< 0 = dir's direct entries, 1 = one level down, ...
    bool skip_hidden {true};    ///< skip dot entries and never descend into hidden dirs
};

/**
 * \brief Lazy recursive traversal (C++26 generator; composes with std::ranges).
 * Forgiving like glob(): a missing root yields nothing, unreadable
 * directories are skipped.
 * \param dir directory to walk; entries are yielded as dir/entry paths
 * \param opts depth cap and hidden-entry policy
 */
generator<std::filesystem::path> walk(std::filesystem::path dir, WalkOptions opts = {});

/**
 * \brief Search for a file in from_dir and every parent (workspace-root /
 * .git-style discovery).
 * \param filename file to look for (e.g. ".git", "vcpkg.json")
 * \param from_dir starting directory
 * \return the first hit, or nullopt up to the filesystem root.
 */
std::optional<std::filesystem::path> find_upward(std::string_view filename, const std::filesystem::path& from_dir);
/// find_upward() starting at the current directory.
std::optional<std::filesystem::path> find_upward(std::string_view filename);

/// The first candidate that exists, in argument order; nullopt when none does.
std::optional<std::filesystem::path> first_existing(std::initializer_list<std::filesystem::path> candidates);

/**
 * \brief Locate a library file: lib{name}.a / .so / .dylib / {name}.lib,
 * searched directory-first (caller's dir priority wins). For "is the system
 * copy installed" gating only — real dependencies go through
 * fetch()/conan()/vcpkg(), and pkg-config via os::capture covers the
 * name≠file case (e.g. boost).
 * \param name library base name without lib prefix or extension
 * \param search_dirs directories to scan (e.g. -L dirs, build/{mode}/lib/)
 * \return the first match, or nullopt.
 */
std::optional<std::filesystem::path> find_library(std::string_view name,
                                                  std::span<const std::filesystem::path> search_dirs);
/**
 * \brief find_library() over the default system library paths:
 * $LD_LIBRARY_PATH / $DYLD_LIBRARY_PATH, /usr/local/lib, /usr/lib, the
 * host-arch multiarch dir (GNU/Linux), /lib, /opt/homebrew/lib (macOS).
 * Best-effort convenience — explicit dirs stay the reliable route.
 */
std::optional<std::filesystem::path> find_library(std::string_view name);

/// Read a whole file into a string.
Result<std::string> read_text(const std::filesystem::path&);
/// Write a whole file, creating parent directories as needed.
Result<void> write_text(const std::filesystem::path&, std::string_view);
/// Write only when the content differs (keeps mtimes stable for build inputs).
Result<void> write_text_if_changed(const std::filesystem::path&, std::string_view);
/**
 * \brief Iterate a file line by line (newline terminators stripped).
 * \return a generator over the lines, or an Error if the file cannot be
 *         opened; read errors mid-file simply end the iteration.
 */
Result<generator<std::string>> read_lines(const std::filesystem::path&);

/// Lowercase hex sha256 of a file (the same digest fetch() pinning uses).
Result<std::string> sha256_file(const std::filesystem::path&);
/// Current working directory (non-throwing pwd).
Result<std::filesystem::path> current_dir();

/// Materialize a directory tree with hardlinks (copy fallback across
/// filesystems); .git directories are skipped.
Result<void> copy_tree(const std::filesystem::path& from, const std::filesystem::path& to);

/// path -> std::string with generic (forward-slash) separators.
std::string generic_str(const std::filesystem::path&);

} // namespace fs

/**
 * \brief Colored logging on truss's own stderr channel (keeps stdout clean for
 * `truss run` and piped program output).
 * Use from task() bodies and build-script helpers for output consistent
 * with truss's own messages.
 */
namespace log {
/// Informational line (cyan).
void info(std::string_view msg);
/// Warning line (orange).
void warn(std::string_view msg);
/// Success line (green).
void success(std::string_view msg);
/// Error line (red).
void error(std::string_view msg);
/// Error line including err.path when set.
void error(const Error& err);
/**
 * \brief A build phase line: `▸ name  detail` (e.g. `▸ configure  4 ms ·
 * scan 287 hot / 2 cold / 3 skipped`).
 *
 * Printed only when the log level allows info messages; the name is padded so
 * consecutive phases align.
 */
void step(std::string_view name, std::string_view detail);
} // namespace log

/**
 * \brief Project-wide toolchain selection, applied with proj.configure(conf).
 *
 * compiler()/linker() take a program name or a path; the compiler family is
 * detected from the basename (clang++, g++, clang-cl, cl.exe, ...).
 * toolchain() expands to compiler + stdlib + archiver in one call; later
 * explicit calls override it (last call wins).
 */
class Config {
public:
    /// Compiler driver (name or path); family is re-detected from the basename.
    Config& compiler(std::string name_or_path) { compiler_ = std::move(name_or_path); return *this; }
    /// Link driver override, passed as -fuse-ld= (e.g. "mold", "lld-link").
    Config& linker(std::string name_or_path) { linker_ = std::move(name_or_path); return *this; }
    /// Archiver override (toolchain() normally picks it).
    Config& ar(std::string name_or_path) { ar_ = std::move(name_or_path); return *this; }
    /// C++ standard library: emitted as -stdlib= on compile + link.
    Config& stdlib(StdLib s) { stdlib_ = s; return *this; }
    /**
     * \brief Cross-compile every target for this triple ("" = native), e.g.
     * "aarch64-linux-gnu", "x86_64-windows-gnu", "x86_64-linux-musl".
     * os()/arch() of the resolved triple are derived from it, so outputs land in
     * their own build/{mode}/bin/\<arch\>-\<os\>-... directory. Best paired with
     * toolchain(Toolchain::Zig) (sysroots bundled); plain clang needs a sysroot
     * passed through flags("--sysroot=...").
     */
    Config& target(std::string triple) { target_ = std::move(triple); return *this; }

    /// Cross-compilation sysroot directory, emitted as `--sysroot=` on compile
    /// and link lines for Clang and GCC (refused on Zig and MSVC).
    Config& sysroot(std::string path) { sysroot_ = std::move(path); return *this; }

    /// Compiler cache launcher (e.g. "ccache", "sccache") prefixed to compile
    /// commands; "" disables it. Default: auto-detect ccache then sccache on PATH.
    /// GCC/Clang families only (MSVC compile rules never use a launcher);
    /// module BMI rules are never launched (ccache's module support is unreliable).
    Config& launcher(std::string name) { launcher_ = std::move(name); launcher_set_ = true; return *this; }

    /**
     * \brief Command prefix used to EXECUTE cross-compiled test/run exes on the
     * host, e.g. "qemu-aarch64 -L /sysroot" or "wine" (split on spaces and
     * prepended before the exe). Without a runner, cross test exes are built but
     * skipped with a warning by `./truss test`, and `./truss run` on a cross exe
     * is a Config error. Must be non-empty and not start with '-' (a Config
     * error reported by build()).
     */
    Config& runner(std::string cmd) { runner_ = std::move(cmd); runner_set_ = true; return *this; }

    /// Expand a named bundle: LLVM = clang++ + libc++ + llvm-ar, GCC = g++ + libstdc++ + ar.
    Config& toolchain(Toolchain t) {
        switch (t) {
        case Toolchain::LLVM:
            compiler_ = "clang++"; ar_ = "llvm-ar"; stdlib_ = StdLib::Libcxx; break;
        case Toolchain::GCC:
            compiler_ = "g++"; ar_ = "ar"; stdlib_ = StdLib::Libstdcxx; break;
        case Toolchain::Zig: /* zig always links its own libc++: no -stdlib= */
            compiler_ = "zig c++"; ar_ = "zig ar"; stdlib_ = StdLib::Default; break;
        case Toolchain::Default: break;
        }
        return *this;
    }

    const std::string& compiler() const { return compiler_; }
    const std::string& linker() const { return linker_; }
    const std::string& ar() const { return ar_; }
    const std::string& launcher() const { return launcher_; }
    bool launcher_set() const { return launcher_set_; }
    StdLib stdlib() const { return stdlib_; }
    const std::string& target() const { return target_; }
    const std::string& sysroot() const { return sysroot_; }
    const std::string& runner() const { return runner_; }
    bool runner_set() const { return runner_set_; }

private:
    std::string compiler_, linker_, ar_, launcher_, target_, sysroot_, runner_;
    bool launcher_set_ {false};
    bool runner_set_ {false};
    StdLib stdlib_ {StdLib::Default};
};

/**
 * \brief Project-wide default target settings, configured via `proj.defaults()`.
 *
 * Targets created after `proj.defaults()` inherit any settings configured here
 * unless overridden per target.
 */
class TargetDefaults {
public:
    /// Default C++ standard for subsequent targets.
    TargetDefaults& cpp_standard(CppStandard s) { std_ = s; return *this; }
    /// Default C standard for subsequent targets.
    TargetDefaults& c_standard(CStandard s) { c_std_ = s; return *this; }
    /// Default warning level for subsequent targets.
    TargetDefaults& warnings(Warnings w) { warnings_ = w; return *this; }
    /// Default debug symbol level for subsequent targets.
    TargetDefaults& debug_info(DebugInfo d) { debug_ = d; return *this; }
    /// Default optimization level for subsequent targets.
    TargetDefaults& optimization(Optimization o) { optimization_ = o; return *this; }
    /// Default sanitizer set for subsequent targets.
    TargetDefaults& sanitizer(Sanitizer s) { sanitizer_ = s; return *this; }
    /// Default LTO mode for subsequent targets.
    TargetDefaults& lto(Lto l) { lto_ = l; return *this; }
    /// Default hardening tier for subsequent targets.
    TargetDefaults& harden(Hardening h) { hardening_ = h; return *this; }
    /// Default PIC setting for subsequent targets.
    TargetDefaults& pic(bool v) { pic_ = v; return *this; }
    /// Default symbol visibility for subsequent targets.
    TargetDefaults& symbols_hidden(bool v = true) { symbols_hidden_ = v; return *this; }
    /// Default C++ modules scanning mode for subsequent targets.
    TargetDefaults& modules_mode(ModulesMode m) { modules_ = m; return *this; }

    CppStandard cpp_standard() const { return std_; }
    CStandard c_standard() const { return c_std_; }
    Warnings warnings() const { return warnings_; }
    DebugInfo debug_info() const { return debug_; }
    Optimization optimization() const { return optimization_; }
    Sanitizer sanitizer() const { return sanitizer_; }
    Lto lto() const { return lto_; }
    Hardening hardening() const { return hardening_; }
    std::optional<bool> pic() const { return pic_; }
    std::optional<bool> symbols_hidden() const { return symbols_hidden_; }
    ModulesMode modules_mode() const { return modules_; }

private:
    CppStandard std_ {};
    CStandard c_std_ {};
    Warnings warnings_ {};
    DebugInfo debug_ {};
    Optimization optimization_ {};
    Sanitizer sanitizer_ {};
    Lto lto_ {};
    Hardening hardening_ {};
    std::optional<bool> pic_;
    std::optional<bool> symbols_hidden_;
    ModulesMode modules_ {};
};

/// Metadata for one user-configurable build option declared with `Options`.
struct OptionSpec {
    enum class Kind { Bool, Int, String, Choice };
    Kind kind {Kind::Bool};
    std::string name;
    std::string description;
    std::string default_str;
    std::vector<std::string> choices;
};

/**
 * \brief Type-safe builder for user-configurable build options (`bool`, `int`,
 *        `std::string`, or constrained `choice`).
 *
 * Chain `.option(...)` / `.choice(...)` and pass to `Project::options()`,
 * `Target::options()`, or `Target::passthrough_options()` to unpack via
 * structured bindings:
 * \code
 * auto opts = truss::Options{}
 *     .option("with_tests", true, "Build the test suite")
 *     .option("max_threads", 4, "Worker pool size")
 *     .choice("audio", {"pipewire", "alsa"}, "pipewire", "Audio driver");
 * auto [with_tests, max_threads, audio] = proj.options(opts);
 * \endcode
 */
template <class... Ts>
class Options {
public:
    Options() = default;

    /// Add a boolean option (constrained to exact `bool` so pointers/ints never decay).
    template <class Self, std::same_as<bool> B>
    auto option(this Self&& self, std::string_view name, B def, std::string_view desc = "") -> Options<Ts..., bool> {
        return std::forward<Self>(self).template push<bool>(
            {OptionSpec::Kind::Bool, std::string(name), std::string(desc), def ? "true" : "false", {}});
    }

    /// Add an integer option (`int`, `int64_t`, etc., excluding `bool`/character types).
    template <class Self, std::integral I>
        requires (!std::same_as<I, bool> && !std::same_as<I, char>)
    auto option(this Self&& self, std::string_view name, I def, std::string_view desc = "") -> Options<Ts..., I> {
        return std::forward<Self>(self).template push<I>(
            {OptionSpec::Kind::Int, std::string(name), std::string(desc), std::to_string(def), {}});
    }

    /// Add a string option (`std::string`, `std::string_view`, `const char*`).
    template <class Self, std::convertible_to<std::string_view> S>
    auto option(this Self&& self, std::string_view name, S&& def, std::string_view desc = "")
        -> Options<Ts..., std::string> {
        return std::forward<Self>(self).template push<std::string>(
            {OptionSpec::Kind::String, std::string(name), std::string(desc),
             std::string(std::string_view(std::forward<S>(def))), {}});
    }

    /// Add a constrained string choice option.
    template <class Self>
    auto choice(this Self&& self, std::string_view name, std::initializer_list<std::string_view> allowed,
                std::string_view def, std::string_view desc = "") -> Options<Ts..., std::string> {
        std::vector<std::string> list;
        list.reserve(allowed.size());
        for (const auto s : allowed)
            list.emplace_back(s);
        return std::forward<Self>(self).template push<std::string>(
            {OptionSpec::Kind::Choice, std::string(name), std::string(desc), std::string(def), std::move(list)});
    }

    const std::vector<OptionSpec>& specs() const { return specs_; }

private:
    template <class... Us>
    friend class Options;

    explicit Options(std::vector<OptionSpec> specs) : specs_(std::move(specs)) {}

    template <class Next, class Self>
    auto push(this Self&& self, OptionSpec spec) -> Options<Ts..., Next> {
        auto next_specs = std::forward_like<Self>(self.specs_);
        next_specs.push_back(std::move(spec));
        return Options<Ts..., Next>(std::move(next_specs));
    }

    std::vector<OptionSpec> specs_;
};

// Forward declaration for TargetRef (used in Target::depends_on below) and Project
class TargetRef;
class Project;
class DepChain;
class SystemLibBuilder;

/// Specification for probing a system-installed library (`proj.system_lib(...)`).
struct SystemLibSpec {
    std::string name;
    bool use_pkg_config {true};
    std::string min_version;
    std::vector<std::string> headers;
    std::vector<std::string> libs;
    std::vector<std::string> paths;
};

/**
 * \brief A build target: options holder built with method chaining.
 *
 * Every builder method is a deducing-`this` template returning the *derived*
 * type (`Executable&`, `StaticLib&`, `CustomCommand&`, ...), so derived-only
 * methods chain after base ones in any order
 * (`proj.add_custom_command("g").for_host().command({...})`). Called through a
 * `Target&`, they return `Target&` as before.
 */
class Target {
public:
    Target(std::string name, TargetKind kind) : name_(std::move(name)), kind_(kind) {}
    virtual ~Target() = default;

    Target(const Target&) = delete;
    Target& operator=(const Target&) = delete;

    /// \brief Source glob patterns relative to the project root.
    /// `*` matches within one path component, `**` across components,
    /// `?` one char, `{a,b}` alternation. e.g. "src/**.cpp", "src/*.c".
    /// Overloads: single pattern, braced list, any range of strings.
    /// \param pattern glob, or literal path (which must exist).
    /// \return the target for chaining.
    template <class Self>
    Self& sources(this Self& self, std::string_view pattern) {
        self.source_patterns_.emplace_back(pattern);
        return self;
    }
    template <class Self>
    Self& sources(this Self& self, std::initializer_list<std::string_view> patterns) {
        append_strings(self.source_patterns_, patterns);
        return self;
    }
    template <class Self, StringRange R>
    Self& sources(this Self& self, R&& patterns) {
        append_strings(self.source_patterns_, std::forward<R>(patterns));
        return self;
    }
    /// Every compilable source under `dir`, recursively (`.cpp`, `.cc`, `.cxx`,
    /// `.c`, `.cppm`, `.ixx`). Headers are never compiled; see the README's
    /// file-format matrix.
    template <class Self>
    Self& sources_in(this Self& self, std::string_view dir) {
        std::string d(dir);
        while (!d.empty() && (d.back() == '/' || d.back() == '\\'))
            d.pop_back();
        if (d.empty()) /* "" or "/": contributing nothing beats globbing the
                        * whole tree; the target then fails validation with
                        * 'has no sources' */
            return self;
        /* one literal prefix + one trailing pattern per language (the
         * double-star patterns keep their leading slash out of comments:
         * doxygen's scanner counts a slash-star-star sequence as a nested
         * comment open) */
        for (const std::string_view suffix : {"**.cpp", "**.cc", "**.cxx", "**.c", "**.cppm", "**.ixx"})
            self.source_patterns_.push_back(d + "/" + suffix);
        return self;
    }
    /// Exclude a previously matched file (exact resolved path).
    template <class Self>
    Self& remove_source(this Self& self, std::string_view path) {
        self.removed_sources_.emplace_back(path);
        return self;
    }

    /* --- usage requirements --- */
    /// Add an include directory (-I). Overloads: single, braced list, range.
    template <class Self>
    Self& include_dirs(this Self& self, std::string_view dir) {
        self.include_dirs_.emplace_back(dir);
        return self;
    }
    template <class Self>
    Self& include_dirs(this Self& self, std::initializer_list<std::string_view> dirs) {
        append_strings(self.include_dirs_, dirs);
        return self;
    }
    template <class Self, StringRange R>
    Self& include_dirs(this Self& self, R&& dirs) {
        append_strings(self.include_dirs_, std::forward<R>(dirs));
        return self;
    }
    /**
     * \brief Add a system include directory (`-isystem`, MSVC `/external:I`):
     * warnings inside its headers are silenced. For third-party headers.
     * Propagates to every dependent like include_dirs(). Overloads: single,
     * braced list, range.
     */
    template <class Self>
    Self& system_include_dirs(this Self& self, std::string_view dir) {
        self.system_include_dirs_.emplace_back(dir);
        return self;
    }
    template <class Self>
    Self& system_include_dirs(this Self& self, std::initializer_list<std::string_view> dirs) {
        append_strings(self.system_include_dirs_, dirs);
        return self;
    }
    template <class Self, StringRange R>
    Self& system_include_dirs(this Self& self, R&& dirs) {
        append_strings(self.system_include_dirs_, std::forward<R>(dirs));
        return self;
    }
    /// Add preprocessor defines (-D). Overloads: single, braced list, range.
    /// Private to this target (Interface targets: passed to dependents); see public_defines().
    template <class Self>
    Self& defines(this Self& self, std::string_view def) {
        self.defines_.emplace_back(def);
        return self;
    }
    template <class Self>
    Self& defines(this Self& self, std::initializer_list<std::string_view> defs) {
        append_strings(self.defines_, defs);
        return self;
    }
    template <class Self, StringRange R>
    Self& defines(this Self& self, R&& defs) {
        append_strings(self.defines_, std::forward<R>(defs));
        return self;
    }
    /**
     * \brief Add defines used by this target *and* every dependent, transitively
     * (CMake's PUBLIC): for macros the library's headers need to agree on.
     * Overloads: single, braced list, range.
     */
    template <class Self>
    Self& public_defines(this Self& self, std::string_view def) {
        self.public_defines_.emplace_back(def);
        return self;
    }
    template <class Self>
    Self& public_defines(this Self& self, std::initializer_list<std::string_view> defs) {
        append_strings(self.public_defines_, defs);
        return self;
    }
    template <class Self, StringRange R>
    Self& public_defines(this Self& self, R&& defs) {
        append_strings(self.public_defines_, std::forward<R>(defs));
        return self;
    }
    /// Add libraries to link (-l). Overloads: single, braced list, range.
    template <class Self>
    Self& link_libs(this Self& self, std::string_view lib) {
        self.link_libs_.emplace_back(lib);
        return self;
    }
    template <class Self>
    Self& link_libs(this Self& self, std::initializer_list<std::string_view> libs) {
        append_strings(self.link_libs_, libs);
        return self;
    }
    template <class Self, StringRange R>
    Self& link_libs(this Self& self, R&& libs) {
        append_strings(self.link_libs_, std::forward<R>(libs));
        return self;
    }
    /// Add library search directories (-L). Overloads: single, braced list, range.
    template <class Self>
    Self& link_paths(this Self& self, std::string_view path) {
        self.link_paths_.emplace_back(path);
        return self;
    }
    template <class Self>
    Self& link_paths(this Self& self, std::initializer_list<std::string_view> paths) {
        append_strings(self.link_paths_, paths);
        return self;
    }
    template <class Self, StringRange R>
    Self& link_paths(this Self& self, R&& paths) {
        append_strings(self.link_paths_, std::forward<R>(paths));
        return self;
    }
    /// Apple-only: link a framework. Overloads: single, braced list, range.
    template <class Self>
    Self& link_frameworks(this Self& self, std::string_view fw) {
        self.frameworks_.emplace_back(fw);
        return self;
    }
    template <class Self>
    Self& link_frameworks(this Self& self, std::initializer_list<std::string_view> fw) {
        append_strings(self.frameworks_, fw);
        return self;
    }
    template <class Self, StringRange R>
    Self& link_frameworks(this Self& self, R&& fw) {
        append_strings(self.frameworks_, std::forward<R>(fw));
        return self;
    }
    /// Apple-only: framework search directories (-F). Overloads: single, braced list, range.
    template <class Self>
    Self& framework_paths(this Self& self, std::string_view path) {
        self.framework_paths_.emplace_back(path);
        return self;
    }
    template <class Self>
    Self& framework_paths(this Self& self, std::initializer_list<std::string_view> paths) {
        append_strings(self.framework_paths_, paths);
        return self;
    }
    template <class Self, StringRange R>
    Self& framework_paths(this Self& self, R&& paths) {
        append_strings(self.framework_paths_, std::forward<R>(paths));
        return self;
    }

    /* raw escape hatches (verbatim, compiler-specific) */
    /// Raw compiler flags, appended verbatim (repeat calls accumulate).
    template <class Self>
    Self& flags(this Self& self, std::string_view raw) {
        if (!self.flags_.empty() && !raw.empty())
            self.flags_ += ' ';
        self.flags_ += raw;
        return self;
    }
    /**
     * \brief Raw compile flags for this target's **C sources only** (appended
     * verbatim; repeat calls accumulate). `flags()` still applies to both
     * languages, so put C-specific options here (`-ffast-math`, `-std=` extras,
     * C-only defines).
     */
    template <class Self>
    Self& c_flags(this Self& self, std::string_view raw) {
        if (!self.c_flags_.empty() && !raw.empty())
            self.c_flags_ += ' ';
        self.c_flags_ += raw;
        return self;
    }
    /**
     * \brief Raw compile flags for this target *and* every dependent,
     * transitively (CMake's PUBLIC), e.g. `-pthread`, `-fno-rtti` for a library
     * whose ABI needs it. Appended verbatim; repeat calls accumulate.
     */
    template <class Self>
    Self& public_flags(this Self& self, std::string_view raw) {
        if (!raw.empty())
            self.public_flags_.emplace_back(raw);
        return self;
    }
    /// Raw linker flags, appended verbatim (repeat calls accumulate).
    template <class Self>
    Self& linker_flags(this Self& self, std::string_view raw) {
        if (!self.linker_flags_.empty() && !raw.empty())
            self.linker_flags_ += ' ';
        self.linker_flags_ += raw;
        return self;
    }

    /* --- options --- */
    /// C++ standard (Default = C++23).
    template <class Self>
    Self& cpp_standard(this Self& self, CppStandard s) { self.opts_.cpp_standard(s); return self; }
    /**
     * \brief C standard for this target's `.c` sources (Default = `gnu17`).
     * C++ sources are unaffected; MSVC has no C99/C23 mode (Config error) and
     * accepts `C11`/`C17` as `/std:c11` / `/std:c17`.
     */
    template <class Self>
    Self& c_standard(this Self& self, CStandard s) { self.opts_.c_standard(s); return self; }
    /// Warning level (Default = -Wall -Wextra).
    template <class Self>
    Self& warnings(this Self& self, Warnings w) { self.opts_.warnings(w); return self; }
    /// Debug symbol level (Default resolves per mode).
    template <class Self>
    Self& debug_info(this Self& self, DebugInfo d) { self.opts_.debug_info(d); return self; }
    /// Optimization level (Default resolves per mode).
    template <class Self>
    Self& optimization(this Self& self, Optimization o) { self.opts_.optimization(o); return self; }
    /// Sanitizer set (Default = off).
    template <class Self>
    Self& sanitizer(this Self& self, Sanitizer s) { self.opts_.sanitizer(s); return self; }
    /// Link-time optimization (Default = off).
    template <class Self>
    Self& lto(this Self& self, Lto l) { self.opts_.lto(l); return self; }
    /// Hardening tier (Default = Light: truss's default hardening stack).
    template <class Self>
    Self& harden(this Self& self, Hardening h) { self.opts_.harden(h); return self; }
    /**
     * \brief Precompiled header for this target's C++ sources.
     * clang: `-include-pch`; GCC: `.gch` + `-include`, with the PCH directory
     * searched ahead of every other -I so the `.gch` is found even when the
     * header's own directory is also an include dir. Output lives
     * under build/{mode}/pch/{target}/ and is dependency-tracked. Not yet
     * supported on MSVC targets (clear error); module BMI and C rules never use it.
     * \param path the header, relative to the project root.
     */
    template <class Self>
    Self& pch(this Self& self, std::string_view path) { self.pch_ = std::string(path); return self; }
    /**
     * \brief Unity build: concatenate this target's C/C++ sources into batch
     * TUs (16 per batch) under build/{mode}/unity/{target}/, compiled instead
     * of the originals. Module units (.cppm) are never batched. Faster clean
     * builds; coarser incremental rebuilds.
     * \param v true to enable (default when called with no argument).
     */
    template <class Self>
    Self& unity(this Self& self, bool v = true) { self.unity_ = v; return self; }
    /// .cppm handling mode (Default = Auto).
    template <class Self>
    Self& modules_mode(this Self& self, ModulesMode m) { self.opts_.modules_mode(m); return self; }
    /// Position-independent code (on by default for libraries).
    template <class Self>
    Self& pic(this Self& self, bool v) { self.opts_.pic(v); return self; }
    /**
     * \brief Link this dependency statically into whatever consumes it.
     * (`static` is a C++ keyword, hence the name.)
     * - Interface targets (conan()/vcpkg()/header+prebuilt packages): their
     *   link_libs are wrapped in `-Wl,-Bstatic ... -Wl,-Bdynamic` (the .a must exist).
     * - SharedLib targets: built as a static archive instead of a .so.
     * - Static libraries / executables: no effect (already static / not a dependency).
     * ELF targets only (Linux, FreeBSD, Android, MinGW); a Config error on macOS/MSVC.
     * \param v true to enable (default when called with no argument).
     */
    template <class Self>
    Self& static_link(this Self& self, bool v = true) {
        if (self.kind_ == TargetKind::SharedLibrary || self.demoted_shared_) {
            self.kind_ = v ? TargetKind::StaticLibrary : TargetKind::SharedLibrary;
            self.demoted_shared_ = v;
        }
        self.static_link_ = v;
        return self;
    }
    /**
     * \brief Build this library as a shared object (`true`) or a static archive
     * (`false`) — the counterpart of static_link()'s demotion, e.g. when a
     * config switch picks the artifact kind. Executables are a Config error.
     */
    template <class Self>
    Self& as_shared(this Self& self, bool v = true) {
        self.as_shared_called_ = true;
        if (self.kind_ == TargetKind::SharedLibrary || self.kind_ == TargetKind::StaticLibrary) {
            self.kind_ = v ? TargetKind::SharedLibrary : TargetKind::StaticLibrary;
            self.static_link_ = false;   /* an explicit kind wins over a demotion */
            self.demoted_shared_ = false;
        }
        return self;
    }
    /**
     * \brief Override the artifact's basename (default: the target name).
     * `output_name("net")` produces `libnet.so` / `net.exe` / `libnet.a`; the
     * target is still addressed by its own name in --target and depends_on().
     * Must be a bare name (no path separators); two targets writing the same
     * file is a Config error.
     */
    template <class Self>
    Self& output_name(this Self& self, std::string_view name) {
        self.output_name_ = std::string(name);
        return self;
    }
    /**
     * \brief Include this target in the implicit `all` build (default true).
     * `false` makes it opt-in: built by `--target NAME` or as a dependency,
     * never by a bare `./truss`. Useful for optional tools or libraries.
     */
    template <class Self>
    Self& build_by_default(this Self& self, bool v = true) {
        self.build_by_default_ = v;
        return self;
    }
    /**
     * \brief Make this executable the one `run` starts when no --target is
     * given (default: the first non-test executable). One per subgraph.
     */
    template <class Self>
    Self& default_target(this Self& self, bool v = true) {
        self.default_target_ = v;
        return self;
    }
    /**
     * \brief Hide every symbol except the explicitly exported ones:
     * `-fvisibility=hidden` (+ `-fvisibility-inlines-hidden` on C++), on every
     * compiled source of this target. No-op on MSVC targets, where exports are
     * the model (`__declspec(dllexport)` / .def).
     */
    template <class Self>
    Self& symbols_hidden(this Self& self, bool v = true) {
        self.opts_.symbols_hidden(v);
        return self;
    }
    /**
     * \brief Mark this shared library as loaded at runtime (dlopen /
     * LoadLibrary), not linked: `depends_on()` on it is a Config error with
     * that remedy. Implies nothing about `all`; combine with
     * build_by_default(false) to make it fully opt-in.
     */
    template <class Self>
    Self& not_linkable(this Self& self, bool v = true) {
        self.not_linkable_ = v;
        return self;
    }
    /**
     * \brief Link every dependency of this executable/shared library statically
     * (transitively): Interface link_libs and this target's own link_libs go
     * through `-Bstatic`, SharedLib deps are linked from a static twin archive
     * built from the same (PIC) objects. The C library family (c, m, pthread,
     * dl, rt, ...) and the C++ runtime stay dynamic — use static_stdlib() for the latter.
     * \param v true to enable (default when called with no argument).
     */
    template <class Self>
    Self& static_deps(this Self& self, bool v = true) { self.static_deps_ = v; return self; }
    /**
     * \brief Link the C++ runtime statically (see StaticStdlib). Validated at
     * build() against the project toolchain: Gcc needs libstdc++, Llvm needs
     * clang + stdlib(Libcxx) (or zig), Musl needs zig + a *-musl target or a
     * musl-targeting driver. Typical portable Linux binary:
     * `.static_deps().static_stdlib(truss::StaticStdlib::Gcc)` -> depends on glibc only.
     */
    template <class Self>
    Self& static_stdlib(this Self& self, StaticStdlib s) { self.static_stdlib_ = s; return self; }
    /**
     * \brief Full triple override for this target (cross-compiling); wins
     * over proj.configure() completely (it is not merged with the Config).
     */
    template <class Self>
    Self& cross_target(this Self& self, TargetTriple t) { self.triple_ = std::move(t); return self; }
    /**
     * \brief Pin this target to the build host, ignoring the project's cross
     * configuration (Config::target(...)). For the host-side tools of a cross
     * build — code generators, embedders, protoc plugins — which must run on
     * the build machine even while everything else targets the cross triple.
     * A depends_on() edge must stay on one side of the host/target boundary
     * (different ABI and C library): mixing them is a Config error.
     */
    template <class Self>
    Self& for_host(this Self& self) { self.for_host_ = true; return self; }
    /// \brief Import a prebuilt library file into this target (ImportedLibrary
    /// targets only, from import_library()): an absolute path, or relative to
    /// the project root. The file is linked verbatim into every dependent
    /// (after their objects, in GNU ld order along with depends_on artifacts);
    /// it must exist by build() time. Repeat calls accumulate.
    template <class Self>
    Self& import_archive(this Self& self, std::string_view path) {
        self.import_archives_.emplace_back(path);
        return self;
    }
    /**
     * \brief Depend on another target: links its artifact, inherits its
     * usage requirements (include dirs always; defines/link flags from
     * Interface targets). Order is tracked in the ninja graph.
     */
    template <class Self>
    Self& depends_on(this Self& self, const Target& dep) {
        self.deps_.push_back(&dep);
        return self;
    }
    /// \brief Depend on a target handle by value — no deref (`t.depends_on(ref)`).
    /// Exact-match overload: without it, a TargetRef converts equally well to
    /// `const Target&` and to `Result<TargetRef>` (ambiguous call).
    template <class Self>
    Self& depends_on(this Self& self, TargetRef dep);
    /// \brief Depend on a target from a Result — no deref
    /// (`t.depends_on(proj.conan({"zlib/1.3.1"}))`, `t.depends_on(proj.add_subdirectory(dir))`).
    /// An error Result is kept and reported by Project::build() (never dropped).
    template <class Self>
    Self& depends_on(this Self& self, Result<TargetRef> dep_result);
    /// Mark as a test executable (built and run by `./truss test`).
    template <class Self>
    Self& is_test(this Self& self, bool v = true) { self.test_ = v; return self; }
    /**
     * \brief Tag this test target for `truss test` filtering (`--tag`).
     * Repeat calls accumulate. Config error if called on a non-test target.
     */
    template <class Self>
    Self& tag(this Self& self, std::string_view t) {
        self.tags_.emplace_back(t);
        return self;
    }
    /// Add multiple test tags (braced list).
    template <class Self>
    Self& tag(this Self& self, std::initializer_list<std::string_view> tags) {
        append_strings(self.tags_, tags);
        return self;
    }
    /// Add multiple test tags from any range of strings.
    template <class Self, StringRange R>
    Self& tag(this Self& self, R&& tags) {
        append_strings(self.tags_, std::forward<R>(tags));
        return self;
    }

    /// Header directory installation specification (set via `Target::install_headers()`).
    struct HeaderInstall {
        std::string dir;    ///< source header directory relative to project root
        std::string subdir; ///< optional subdirectory under `<prefix>/include/`
    };
    /**
     * \brief Mark this target (Executable, StaticLib, or SharedLib) to be
     * installed by `truss install`. Config error on other target kinds.
     */
    template <class Self>
    Self& install(this Self& self, bool v = true) {
        self.install_ = v;
        return self;
    }
    /**
     * \brief Install public headers from `dir` into `<prefix>/include/<subdir>`
     * when `truss install` runs. Repeat calls accumulate.
     */
    template <class Self>
    Self& install_headers(this Self& self, std::string_view dir, std::string_view subdir = "") {
        self.install_headers_.push_back({std::string(dir), std::string(subdir)});
        return self;
    }
    /**
     * \brief Override the install subdirectory under `<prefix>` (defaults: `bin`
     * for executables, `lib` for static/shared libraries).
     */
    template <class Self>
    Self& install_dir(this Self& self, std::string_view subdir) {
        self.install_dir_ = std::string(subdir);
        return self;
    }
    /**
     * \brief Combine another static library's archive into this one.
     *
     * This target and every merged library must be static libraries; the
     * result is itself a static library (consumable via depends_on). Members
     * are merged exactly as listed — their own transitive dependencies are not
     * pulled in, so depends_on() those separately if a consumer needs them.
     * Emitted via an `ar -M` MRI script (GNU ar / llvm-ar / zig ar); MSVC is a
     * Config error. A merged library needs no sources of its own.
     * Accepts a target, a TargetRef handle, or a Result<TargetRef> — all by
     * value, no deref at the call site.
     */
    template <class Self>
    Self& merge(this Self& self, const Target& lib) { self.merge_.push_back(&lib); return self; }
    /// \brief merge() a target handle by value — no deref (`merge(subdir_ref)`).
    /// Exact-match overload (same ambiguity guard as depends_on(TargetRef)).
    template <class Self>
    Self& merge(this Self& self, TargetRef lib);
    /// \brief merge() a target from a Result — no deref
    /// (`merge(proj.add_subdirectory(dir))`). An error Result is kept and
    /// reported by Project::build() (never dropped).
    template <class Self>
    Self& merge(this Self& self, Result<TargetRef> lib_result);

    /* --- read access (used by the build engine) --- */
    const std::string& name() const { return name_; }
    TargetKind kind() const { return kind_; }
    const std::vector<std::string>& source_patterns() const { return source_patterns_; }
    const std::vector<std::string>& removed_sources() const { return removed_sources_; }
    const std::vector<std::string>& include_dirs() const { return include_dirs_; }
    const std::vector<std::string>& system_include_dirs() const { return system_include_dirs_; }
    const std::vector<std::string>& public_defines() const { return public_defines_; }
    const std::vector<std::string>& public_flags() const { return public_flags_; }
    const std::vector<std::string>& defines() const { return defines_; }
    const std::vector<std::string>& link_libs() const { return link_libs_; }
    const std::vector<std::string>& link_paths() const { return link_paths_; }
    const std::vector<std::string>& frameworks() const { return frameworks_; }
    const std::vector<std::string>& framework_paths() const { return framework_paths_; }
    const std::string& flags() const { return flags_; }
    const std::string& c_flags() const { return c_flags_; }
    const std::string& linker_flags() const { return linker_flags_; }
    CppStandard cpp_standard() const { return opts_.cpp_standard(); }
    CStandard c_standard() const { return opts_.c_standard(); }
    Warnings warnings() const { return opts_.warnings(); }
    DebugInfo debug_info() const { return opts_.debug_info(); }
    Optimization optimization() const { return opts_.optimization(); }
    Sanitizer sanitizer() const { return opts_.sanitizer(); }
    Lto lto() const { return opts_.lto(); }
    Hardening hardening() const { return opts_.hardening(); }
    const std::string& pch() const { return pch_; }
    bool unity() const { return unity_; }
    ModulesMode modules_mode() const { return opts_.modules_mode(); }
    bool pic() const { return opts_.pic().value_or(false); }
    /// static_link() / static_deps() state (named apart: the setters default their bool).
    bool static_link_enabled() const { return static_link_; }
    /// True when as_shared() was called on this target (for build()-time validation).
    bool as_shared_called() const { return as_shared_called_; }
    const std::string& output_name() const { return output_name_; }
    bool is_built_by_default() const { return build_by_default_; }
    bool is_default_target() const { return default_target_; }
    bool symbols_hidden() const { return opts_.symbols_hidden().value_or(false); }
    /// false when not_linkable() marked the target as a runtime-loaded plugin.
    bool linkable() const { return !not_linkable_; }
    bool static_deps_enabled() const { return static_deps_; }
    StaticStdlib static_stdlib() const { return static_stdlib_; }
    /// First error handed to depends_on(Result) (reported by build()).
    const std::optional<Error>& deferred_error() const { return deferred_error_; }
    const std::optional<TargetTriple>& triple_override() const { return triple_; }
    /// for_host() state: pinned to the build host by the build engine.
    bool is_for_host() const { return for_host_; }
    /// Prebuilt library files named with import_archive() (ImportedLibrary targets).
    const std::vector<std::string>& import_archives() const { return import_archives_; }
    const std::vector<const Target*>& deps() const { return deps_; }
    const std::vector<const Target*>& merged_libraries() const { return merge_; }
    bool is_test_target() const { return test_; }
    const std::vector<std::string>& tags() const { return tags_; }
    bool is_installed() const { return install_; }
    const std::string& install_subdir() const { return install_dir_; }
    const std::vector<HeaderInstall>& installed_headers() const { return install_headers_; }

    /**
     * \brief Resolve a set of user options scoped under this target's name
     * (e.g. `-D<target>.<name>=<val>` or unscoped `-D<name>=<val>`).
     */
    template <class... Ts>
    std::tuple<Ts...> options(const class Options<Ts...>& opts);

    /**
     * \brief Resolve options under this target's name and automatically emit
     * private `-D` / `/D` preprocessor defines onto this target's compile edges.
     * Config error on Interface or ImportedLibrary targets.
     */
    template <class Self, class... Ts>
    Self& passthrough_options(this Self& self, const Options<Ts...>& opts);

    /**
     * \brief Resolve options under this target's name and automatically emit
     * `public_defines()` (propagated to dependents) onto this target.
     * Config error on Interface or ImportedLibrary targets.
     */
    template <class Self, class... Ts>
    Self& public_passthrough_options(this Self& self, const Options<Ts...>& opts);

protected:
    /// Record a failed-result error from depends_on(Result)/uses(Result)
    /// (first one wins; reported by Project::build()).
    void defer_error(Error e) {
        if (!deferred_error_)
            deferred_error_ = std::move(e);
    }

private:
    friend class Project;

    void apply_passthrough_options(std::span<const OptionSpec> specs, bool is_public, std::string_view fn_name);

    /// Shared append loop behind the braced-list/range builder overloads.
    template <class R>
    static void append_strings(std::vector<std::string>& v, R&& range) {
        for (const auto& s : range)
            v.emplace_back(std::string_view(s));
    }

    Project* owner_ {nullptr};
    std::string name_;
    TargetKind kind_;
    std::vector<std::string> source_patterns_;
    std::vector<std::string> removed_sources_;
    std::vector<std::string> include_dirs_, defines_, link_libs_, link_paths_;
    std::vector<std::string> system_include_dirs_, public_defines_, public_flags_;
    std::vector<std::string> frameworks_, framework_paths_;
    std::string flags_, c_flags_, linker_flags_;
    TargetDefaults opts_;
    std::string pch_;
    bool unity_ {false};
    bool test_ {false};
    std::vector<std::string> tags_;
    bool install_ {false};
    std::string install_dir_;
    std::vector<HeaderInstall> install_headers_;
    bool static_link_ {false};
    std::string output_name_;
    bool build_by_default_ {true};
    bool default_target_ {false};
    bool not_linkable_ {false};
    /* SharedLib turned into a static archive by static_link(): remembers the
     * original kind so static_link(false) can restore it. Only read from the
     * deducing-this template below, so the module interface TU (where the
     * template is never instantiated) would flag it as unused. */
    [[maybe_unused]] bool demoted_shared_ {false};
    bool as_shared_called_ {false};
    bool static_deps_ {false};
    StaticStdlib static_stdlib_ {};
    bool for_host_ {false};
    std::vector<std::string> import_archives_; /* ImportedLibrary: prebuilt files to link */
    std::optional<Error> deferred_error_;
    std::optional<TargetTriple> triple_;
    std::vector<const Target*> deps_;
    std::vector<const Target*> merge_; /* static libraries combined into this archive */
};

/// A linkable executable target.
class Executable : public Target {
public:
    explicit Executable(std::string name) : Target(std::move(name), TargetKind::Executable) {}
};
/// A static library target (.a / .lib).
class StaticLib : public Target {
public:
    explicit StaticLib(std::string name) : Target(std::move(name), TargetKind::StaticLibrary) {}
};
/// A shared library target (.so / .dll).
class SharedLib : public Target {
public:
    explicit SharedLib(std::string name) : Target(std::move(name), TargetKind::SharedLibrary) {}
};
/**
 * \brief Header-only target: no compiled artifact, only usage requirements
 * (include dirs, defines) propagated to targets that depends_on() it.
 */
class Interface : public Target {
public:
    explicit Interface(std::string name) : Target(std::move(name), TargetKind::Interface) {}
};
/**
 * \brief A prebuilt library consumed without being built (import_library()).
 * Name its files with import_archive() (.a/.so/.dyfoo.lib), give it the
 * headers' include_dirs()/system_include_dirs() and any extra link_libs() —
 * consumers receive the usage requirements through depends_on() exactly as
 * with an Interface target, plus the archive files on their link line.
 * The build() engine never compiles or archives it; the files must exist.
 */
class ImportedLib : public Target {
public:
    explicit ImportedLib(std::string name) : Target(std::move(name), TargetKind::ImportedLibrary) {}
};

/**
 * \brief A command run during the build — usually a for_host() tool — whose
 * outputs feed other targets (the codegen pattern):
 * \code
 * auto& gen = proj.add_executable("gen").sources("tools/gen.cpp").for_host();
 * auto& out = proj.add_custom_command("generated")
 *                 .command({"$tool", "-o", "$out", "input.txt"})
 *                 .uses(gen)
 *                 .outputs({"build/gen/out.h"});
 * app.depends_on(out); // compile edges get out.h as an implicit input and
 *                      // its directory as an include dir (-I)
 * \endcode
 *
 * - `.command({...})` tokens are joined with spaces and run through the shell
 *   like every other rule. The placeholders `$tool`, `$out` and `$in` are
 *   expanded when the manifest is emitted: `$tool` = the path of the `.uses()`
 *   executable, `$out` = the outputs (space-joined), `$in` = the file inputs
 *   from `.depends_on()` (space-joined). Any other `$` reaches the shell
 *   verbatim (ninja value escaping handles it).
 * - `.uses(tool)` makes the tool an explicit input of the command edge, so it
 *   is built first and the command re-runs when the tool changes. The tool
 *   must be an Executable and must be runnable on the build host (in a cross
 *   project mark it `.for_host()`); the command itself always executes on the
 *   host, even in a cross build.
 * - `.outputs({...})` names the files the command produces (relative to the
 *   project root, path-safe). Default when omitted: a single file
 *   `build/<mode>/gen/<name>/output`.
 * - `.depends_on(...)` names file inputs: another custom command contributes
 *   its outputs; any other artifact-producing target contributes its artifact.
 * - Cross hygiene: like any artifact target, a custom command follows the
 *   project triple unless `.for_host()` pins it to the host, and a consumer
 *   built for a different triple may not `depends_on()` it (Config error).
 */
class CustomCommand : public Target {
public:
    explicit CustomCommand(std::string name) : Target(std::move(name), TargetKind::CustomCommand) {}

    /// Add one command token (joined with spaces at emit time; `$tool`/`$out`/`$in`
    /// placeholders are expanded then). Overloads: single, braced list, range.
    template <class Self>
    Self& command(this Self& self, std::string_view token) {
        self.command_tokens_.emplace_back(token);
        return self;
    }
    /// \brief Add several command tokens (braced list).
    template <class Self>
    Self& command(this Self& self, std::initializer_list<std::string_view> tokens) {
        for (const auto& t : tokens)
            self.command_tokens_.emplace_back(t);
        return self;
    }
    /// \brief Add command tokens from any range of strings.
    template <class Self, StringRange R>
    Self& command(this Self& self, R&& tokens) {
        for (const auto& t : tokens)
            self.command_tokens_.emplace_back(std::string_view(t));
        return self;
    }
    /**
     * \brief The tool this command runs: an Executable target whose path
     * expands `$tool` and which is an explicit input of the command edge
     * (built first; the command re-runs when the tool is rebuilt).
     * In a cross project the tool must be `.for_host()` (the command executes
     * on the build host). Overloads: target, TargetRef handle, Result.
     */
    template <class Self>
    Self& uses(this Self& self, const Target& tool) {
        self.used_tool_ = &tool;
        return self;
    }
    /// \brief uses() with a TargetRef handle — no deref at the call site.
    template <class Self>
    Self& uses(this Self& self, TargetRef tool);
    /// \brief uses() with a Result — an error Result is kept and reported by
    /// Project::build() (never dropped).
    template <class Self>
    Self& uses(this Self& self, Result<TargetRef> tool_result);
    /**
     * \brief Name an output file the command produces (relative to the project
     * root). Default when never called: `build/<mode>/gen/<name>/output`.
     * Overloads: single, braced list, range.
     */
    template <class Self>
    Self& outputs(this Self& self, std::string_view path) {
        self.outputs_.emplace_back(path);
        return self;
    }
    /// \brief Name several output files (braced list).
    template <class Self>
    Self& outputs(this Self& self, std::initializer_list<std::string_view> paths) {
        for (const auto& p : paths)
            self.outputs_.emplace_back(p);
        return self;
    }
    /// \brief Name output files from any range of strings.
    template <class Self, StringRange R>
    Self& outputs(this Self& self, R&& paths) {
        for (const auto& p : paths)
            self.outputs_.emplace_back(std::string_view(p));
        return self;
    }

    /// The command tokens as given to command().
    const std::vector<std::string>& command_tokens() const { return command_tokens_; }
    /// The tool named with uses(), or nullptr when none was set.
    const Target* used_tool() const { return used_tool_; }
    /// The outputs as given to outputs() (empty = the default output is used).
    const std::vector<std::string>& outputs() const { return outputs_; }

private:
    std::vector<std::string> command_tokens_;
    std::vector<std::string> outputs_;
    const Target* used_tool_ {nullptr};
};

/**
 * \brief Non-owning handle to a target created by add_subdirectory()/conan()/vcpkg().
 * std::expected cannot hold T&, so this is the reference-shaped stand-in:
 * never null, converts implicitly to Target&, and is accepted by value by
 * depends_on()/merge() — `depends_on(proj.conan({"zlib/1.3.1"}))` just works,
 * no deref at the call site.
 */
class TargetRef {
public:
    explicit TargetRef(Target& t) : ref_(t) {}
    Target& get() const { return ref_; }
    Target& operator*() const { return ref_; }
    Target* operator->() const { return &ref_.get(); }
    operator Target&() const { return ref_; }

private:
    std::reference_wrapper<Target> ref_;
};

// Inline implementations of the TargetRef/Result builder overloads — TargetRef
// must be complete. Deducing this keeps the derived return type of the chain.
template <class Self>
Self& Target::depends_on(this Self& self, TargetRef dep) {
    self.deps_.push_back(&dep.get());
    return self;
}

template <class Self>
Self& Target::depends_on(this Self& self, Result<TargetRef> dep_result) {
    if (dep_result) {
        self.deps_.push_back(&dep_result->get());
        return self;
    }
    /* keep the first failure: build() reports it instead of linking without the dep */
    self.defer_error(std::move(dep_result.error()));
    return self;
}

template <class Self>
Self& Target::merge(this Self& self, TargetRef lib) {
    self.merge_.push_back(&lib.get());
    return self;
}

template <class Self>
Self& Target::merge(this Self& self, Result<TargetRef> lib_result) {
    if (lib_result) {
        self.merge_.push_back(&lib_result->get());
        return self;
    }
    /* keep the first failure: build() reports it instead of merging nothing */
    self.defer_error(std::move(lib_result.error()));
    return self;
}

// CustomCommand::uses overloads - TargetRef must be complete
template <class Self>
Self& CustomCommand::uses(this Self& self, TargetRef tool) {
    self.used_tool_ = &tool.get();
    return self;
}

template <class Self>
Self& CustomCommand::uses(this Self& self, Result<TargetRef> tool_result) {
    if (tool_result) {
        self.used_tool_ = &tool_result->get();
        return self;
    }
    /* keep the first failure: build() reports it instead of running without the tool */
    self.defer_error(std::move(tool_result.error()));
    return self;
}

/// Context handed to tasks and build hooks (the ./truss NAME dispatch).
/// Built-in tasks: test, run, clean, compdb.
struct TaskContext {
    std::string project;                      ///< project name
    BuildMode mode {BuildMode::Debug};        ///< debug or release
    std::filesystem::path build_dir;          ///< `\<root\>/build/\<mode\>` (or override)
    std::filesystem::path cwd;                ///< project root
    int jobs {0};                             ///< parallelism (-j, 0 = auto)
    bool verbose {false};                     ///< -v flag
};
/// Signature of tasks and build hooks. (std::move_only_function is the
/// intended type once libc++ ships it: hooks capturing move-only state would
/// then be accepted too.)
using TaskFn = std::function<Result<void>(const TaskContext&)>;

/**
 * \brief The build script's entry point: owns targets, parses the CLI,
 * generates the ninja manifest, runs samurai, then the requested tasks.
 *
 * Typical shape: `truss::Project proj("Name", argc, argv); ... ; return proj.build() ? 0 : 1;`
 */
class Project {
public:
    /**
     * \brief Parse truss's CLI from argv (span form).
     * \param name project name (used in messages and generated vcpkg.json)
     * \param argv full process argv; truss parses `debug|release`, built-in
     *             tasks, `task NAME` / `task list`,
     *             `-j`, `-v`, `-n`, `--explain`, `--target`, `--for`,
     *             `--build-dir`, `-h`/`--help`, and `--` (rest forwarded to `run`)
     *             (see README "Tasks & flags"); unknown options become a
     *             Config error reported by build().
     */
    Project(std::string name, std::span<char* const> argv);
    /**
     * \brief Parse truss's CLI from argc/argv (classic main() form).
     * \param name project name (used in messages and generated vcpkg.json)
     * \param argc argument count
     * \param argv argument array, passed straight to the span form.
     */
    Project(std::string name, int argc, char** argv);

    /**
     * \brief Create a new executable target owned by the project.
     * \param name bare target name (no path, no platform extension)
     * \return reference for builder chaining; the target lives as long as the Project.
     */
    Executable& add_executable(std::string name) { return add_target<Executable>(std::move(name)); }
    /// \copydoc add_executable
    StaticLib& add_static_library(std::string name) { return add_target<StaticLib>(std::move(name)); }
    /// \copydoc add_executable
    SharedLib& add_shared_library(std::string name) { return add_target<SharedLib>(std::move(name)); }
    /// \copydoc add_executable
    Interface& add_interface_library(std::string name) { return add_target<Interface>(std::move(name)); }
    /**
     * \brief Create an ImportedLibrary target: a prebuilt library (`zlib.a`,
     * `libfoo.so`, an SDK's `foo.lib`) that truss links but never builds.
     * Chain `.import_archive("path")` for each prebuilt file, plus
     * include_dirs()/system_include_dirs() for its headers and link_libs()
     * for system libraries it needs. Consumers via depends_on() get the
     * usage requirements and the archive files on their link line; a shared
     * object (.so/.dylib) also adds an rpath to its directory (ELF/macOS).
     * \param name bare target name (no path, no platform extension)
     */
    ImportedLib& import_library(std::string name) { return add_target<ImportedLib>(std::move(name)); }
    /**
     * \brief Create a CustomCommand target: run a command during the build
     * (usually a for_host() tool via .uses()) and feed its outputs to other
     * targets. See the CustomCommand docs for the full semantics:
     * `.command({...})` with `$tool`/`$out`/`$in` placeholders, `.uses(tool)`,
     * `.outputs({...})` (default `build/<mode>/gen/<name>/output`),
     * `.depends_on(...)` for file inputs. A target that depends_on() a custom
     * command gets its outputs as implicit inputs of its compile edges and
     * each output's directory as an include dir.
     * \param name bare target name (no path, no platform extension)
     * \return reference for builder chaining; the target lives as long as the Project.
     */
    CustomCommand& add_custom_command(std::string name) { return add_target<CustomCommand>(std::move(name)); }
    /**
     * \brief Register a named task: run via ./truss task NAME (builds first,
     * then runs fn). `./truss task list` prints every task with its
     * description. Task names live apart from the built-ins (`task test` is
     * fine); `list` is reserved and duplicates are a Config error reported
     * by build().
     * \param name task name, as typed after `./truss task`
     * \param description one line shown by `./truss task list`
     * \param fn the task body
     */
    void task(std::string name, std::string description, TaskFn fn);
    /// \brief task() without a description (empty line in `task list`).
    void task(std::string name, TaskFn fn) { task(std::move(name), {}, std::move(fn)); }

    /**
     * \brief Build hooks, run in registration order: pre_build fires once before
     * the first compile step, post_build once after the first successful compile
     * step (before test/run binaries execute). A failing hook aborts the
     * build. clean/compdb never fire hooks, and neither does a dry run (-n).
     * Hooks also fire for partial builds (`./truss test`, `--target`): a hook
     * that reads artifacts outside the requested graph must tolerate them
     * being absent (e.g. skip with a warning until a full build produced them).
     */
    Project& pre_build(TaskFn fn) { pre_build_.push_back(std::move(fn)); return *this; }
    /// \copydoc pre_build
    Project& post_build(TaskFn fn) { post_build_.push_back(std::move(fn)); return *this; }

    /**
     * \brief Project-wide toolchain selection (compiler/linker/stdlib/archiver).
     * Per-target cross_target() still overrides it completely. Mutually
     * exclusive with targets(): using both is a Config error.
     */
    Project& configure(const Config& conf) { config_ = conf; configured_ = true; return *this; }
    /// The active Config.
    const Config& config() const { return config_; }

    /**
     * \brief Project-wide target defaults. Targets created after calling
     * `proj.defaults()` inherit these settings unless overridden per target.
     */
    TargetDefaults& defaults() { return defaults_; }
    /// Read-only access to the project's target defaults.
    const TargetDefaults& defaults() const { return defaults_; }

    /**
     * \brief Register a named preset carrying a `Config` and `key=val` option
     * overrides (selectable via `--preset`).
     */
    Project& preset(std::string name, Config config, std::initializer_list<std::string_view> options = {}) {
        return preset(std::move(name), std::move(config), std::span<const std::string_view>(options));
    }
    /// Register a named preset carrying `key=val` option overrides only.
    Project& preset(std::string name, std::initializer_list<std::string_view> options) {
        return preset(std::move(name), std::span<const std::string_view>(options));
    }
    /// Register a named preset carrying a `Config` and a range of `key=val` overrides.
    template <StringRange R>
    Project& preset(std::string name, Config config, R&& options) {
        return add_preset_range(std::move(name), std::move(config), std::forward<R>(options));
    }
    /// Register a named preset carrying a range of `key=val` overrides only.
    template <StringRange R>
    Project& preset(std::string name, R&& options) {
        return add_preset_range(std::move(name), std::nullopt, std::forward<R>(options));
    }
    /**
     * \brief Per-triple subgraphs: build the WHOLE graph once per named
     * configuration — one manifest, per-triple output dirs, one invocation:
     * \code
     * proj.targets({
     *     {"linux", Config{}.toolchain(Toolchain::LLVM)},
     *     {"win",   Config{}.toolchain(Toolchain::Zig).target("x86_64-w64-mingw32")},
     * });
     * \endcode
     * Every target is built for every subgraph (outputs land in their
     * per-triple directories); `./truss test` runs each subgraph's tests with
     * that subgraph's runner; `--for NAME` narrows tasks to one subgraph and
     * `--target SUBGRAPH:NAME` (or a bare target name = every subgraph that has
     * it) selects build targets. Mutually exclusive with configure() (a Config
     * error when both are used). Subgraph names follow target-name rules and
     * must be unique; two subgraphs may not share a triple (their outputs
     * would collide).
     * \param subgraphs (name, config) pairs, in declaration order; the first
     *                  is the default for `run`
     * \return *this for chaining.
     */
    Project& targets(std::vector<std::pair<std::string, Config>> subgraphs) {
        subgraphs_ = std::move(subgraphs);
        subgraphs_set_ = true;
        return *this;
    }
    /// The declared subgraphs (empty until targets() is called).
    const std::vector<std::pair<std::string, Config>>& subgraphs() const { return subgraphs_; }

    /**
     * \brief fetch(): git (shallow clone pinned to tag) or tarball
     * (sha256-verified), cached in ~/.cache/truss, materialized into
     * build/{mode}/packages/{name}, pinned in ./truss.lock. Call before build().
     * \param name package name (letters, digits, '-', '_', '.'; names the
     *             materialized directory and the truss.lock entry)
     * \param opts exactly one source: git+tag or url+sha256 (see FetchOptions)
     * \return the materialized Package, or a Config/Fetch/Io Error.
     *         Already-pinned + present packages return without touching the network.
     */
    Result<Package> fetch(std::string_view name, const FetchOptions& opts);

    /**
     * \brief fetch_all(): fetch several packages concurrently (the network-
     * bound work overlaps). Same pinning/caching as fetch(); results come
     * back in request order and the first error aborts the build script.
     * \param requests (name, options) pairs; duplicate names are a Config error
     * \return the materialized Packages in request order, or the first Error.
     */
    Result<std::vector<Package>> fetch_all(std::vector<std::pair<std::string, FetchOptions>> requests);

    /**
     * \brief add_subdirectory(): convention-based vendored project — a static
     * library named after the directory, sources from its src/ tree, includes
     * from its include/ dir when present.
     * \param dir directory (relative to the project root or absolute)
     * \return a handle to the created target for depends_on(), or a Config
     *         Error (missing directory, name clash with a non-subdirectory target).
     */
    Result<TargetRef> add_subdirectory(const std::filesystem::path& dir);
    /**
     * \brief add_subdirectory() for a fetched Package: uses the package's
     * materialized directory (build/{mode}/packages/{name}).
     * \param pkg a Package returned by fetch()/fetch_all().
     * \return a handle to the created target for depends_on(), or a Config
     *         Error (missing directory, name clash with a non-subdirectory target).
     */
    Result<TargetRef> add_subdirectory(const Package& pkg) { return add_subdirectory(pkg.dir); }

    /// Build a CMake project under `dir` (cached by manifest + mode + triple)
    /// and import its installed libraries and headers as a `TargetRef`.
    Result<TargetRef> cmake(const std::filesystem::path& dir, ForeignBuildOptions opts = {});
    /// Build a Meson project under `dir` (cached by manifest + mode + triple)
    /// and import its installed libraries and headers as a `TargetRef`.
    Result<TargetRef> meson(const std::filesystem::path& dir, ForeignBuildOptions opts = {});
    /// Build a Makefile project under `dir` (cached by manifest + mode + triple)
    /// and import its installed libraries and headers as a `TargetRef`.
    Result<TargetRef> make(const std::filesystem::path& dir, ForeignBuildOptions opts = {});

    /**
     * \brief conan 2: runs `conan install` on the conanfile (path to
     * conanfile.txt/.py or its directory), or generates one from versioned
     * refs — conan({"zlib/1.3.1", "fmt/11.0.2"}).
     * \param conanfile path to a conanfile or its directory ("." = project root)
     * \return one Interface target ("conan") carrying the whole graph's
     *         includes/libs/defines — depends_on() it; or a Toolchain/Fetch Error.
     *         Idempotent: a second call returns the same target. An unchanged
     *         conanfile fingerprint skips the tool invocation entirely.
     */
    Result<TargetRef> conan(std::string_view conanfile = ".");
    /**
     * \brief conan() with a generated conanfile: writes the versioned refs
     * into build/{mode}/packages/conan_generated/conanfile.txt and runs the
     * path overload on it.
     * \param refs conan references, each versioned ("fmt/11.0.2"); an
     *             unversioned ref is a Config error.
     * \return the "conan" Interface target, same as the path overload.
     */
    Result<TargetRef> conan(std::initializer_list<std::string_view> refs);

    /**
     * \brief vcpkg manifest mode: uses the project's vcpkg.json, or generates
     * one from `packages`. Installs under build/{mode}/vcpkg_installed and
     * returns an Interface target for depends_on().
     * \param packages vcpkg names (unversioned); empty = use the existing
     *                 vcpkg.json in the project root
     * \return the "vcpkg" Interface target, or a Toolchain/Config Error.
     *         Idempotent; an unchanged vcpkg.json skips the install.
     */
    Result<TargetRef> vcpkg(std::vector<std::string> packages);

    /**
     * \brief Probe a system-installed library (via `pkg-config` by default, or
     * manual `.headers()`/`.libs()`/`.paths()`). Returns a chainable builder
     * supporting `.fallback(...)`, `.required()`, `explicit operator bool()`,
     * and implicit conversion to `Result<TargetRef>` for `depends_on()`.
     */
    SystemLibBuilder system_lib(std::string_view name);

    /**
     * \brief Start a dependency fallback chain (`DepChain`) from any dependency
     * (`Result<TargetRef>`, `TargetRef`, `const Target&`, `DepChain`, or
     * `SystemLibBuilder`). Named `require` because `requires` is a C++20 keyword.
     */
    DepChain require(Result<TargetRef> primary);
    /// \copydoc require
    DepChain require(const Target& primary);
    /// \copydoc require
    DepChain require(TargetRef primary);
    /// \copydoc require
    DepChain require(const DepChain& primary);
    /// \copydoc require
    DepChain require(const SystemLibBuilder& primary);

    /// Generates the ninja manifest, runs samurai, then the requested tasks.
    /// \return success, or the first Error (also logged). Errors are logged.
    Result<void> build();
    /**
     * \brief Generate compile_commands.json for the project.
     * This invokes samurai's compdb tool to generate a compilation database.
     * \param path Optional output path (defaults to project root's compile_commands.json).
     */
    Result<void> compile_commands(const std::filesystem::path& path = ".");

    /// Project name (as given to the constructor; used in messages).
    const std::string& name() const { return name_; }
    /// The mode this run builds in (debug by default; `./truss release`).
    BuildMode mode() const { return mode_; }
    /// Project root (the script's cwd at construction).
    const std::filesystem::path& cwd() const { return cwd_; }
    /// Build root for the current mode: `<root>/build/<mode>` (or --build-dir override).
    std::filesystem::path build_dir() const; /* build root + mode subdir */
    /// Parallelism (-j; 0 = auto).
    int jobs() const { return jobs_; }
    /// Whether -v was passed (verbose command lines).
    bool verbose() const { return verbose_; }
    /// Targets selected with --target (empty = all).
    const std::vector<std::string>& only_targets() const { return only_targets_; }
    /// Subgraph selected with --for (empty = all); used by build/test/run.
    const std::string& for_selector() const { return for_selector_; }
    /// Get the auto-discovered truss module paths (probed lazily on first call).
    const std::vector<std::filesystem::path>& truss_module_paths() const;

    /**
     * \brief Register and resolve a set of options under the project's default
     * scope, returning their resolved values as a tuple.
     */
    template <class... Ts>
    std::tuple<Ts...> options(const Options<Ts...>& opts) {
        return options(name_, opts);
    }

    /**
     * \brief Register and resolve a set of options under an explicit `scope`
     * (e.g. `"audio"` for `-Daudio.<key>=<val>`), returning a tuple.
     */
    template <class... Ts>
    std::tuple<Ts...> options(std::string_view scope, const Options<Ts...>& opts) {
        return resolve_options_tuple(scope, opts, std::index_sequence_for<Ts...> {});
    }

    /**
     * \brief Look up a previously registered option's resolved value by name
     * (unscoped, or `"scope.name"`). Returns `T{}` if not registered.
     */
    template <class T>
    T get(std::string_view name) const {
        return get<T>(std::string_view {}, name);
    }

    /// Look up a previously registered option's resolved value by `(scope, name)`.
    /// Records a Config error (surfaced by `build()`) on unknown, ambiguous, or
    /// type-mismatched lookups.
    template <class T>
    T get(std::string_view scope, std::string_view name) const {
        constexpr OptionSpec::Kind expected = [] {
            if constexpr (std::same_as<T, bool>) return OptionSpec::Kind::Bool;
            else if constexpr (std::integral<T>) return OptionSpec::Kind::Int;
            else return OptionSpec::Kind::String;
        }();
        const auto val = lookup_option_value(scope, name, expected);
        if (!val)
            return T {};
        return parse_option_value<T>(*val, name);
    }

private:
    friend class Target;
    friend class DepChain;
    friend class SystemLibBuilder;

    Result<TargetRef> resolve_system_lib(const SystemLibSpec& spec);
    Result<TargetRef> add_truss_subproject(const std::filesystem::path& abs, const std::string& name);
    void record_dep_error(Error e) {
        if (!dep_error_)
            dep_error_ = std::move(e);
    }

    template <class T>
    T& add_target(std::string name) {
        auto t = std::make_unique<T>(std::move(name));
        t->owner_ = this;
        t->opts_ = defaults_;
        auto& ref = *t;
        targets_.push_back(std::move(t));
        return ref;
    }

    template <class T>
    T parse_option_value(std::string_view s, std::string_view opt_name) const {
        if constexpr (std::same_as<T, bool>) {
            return s == "true" || s == "1" || s == "on" || s == "yes" || s == "y";
        } else if constexpr (std::integral<T>) {
            T out {};
            const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
            if (ec != std::errc {} || ptr != s.data() + s.size()) {
                if (!options_error_)
                    options_error_ = Error {
                        Error::Kind::Config,
                        "option '" + std::string(opt_name) + "' value '" + std::string(s)
                            + "' is out of range for its integer type",
                    };
                return T {};
            }
            return out;
        } else {
            return std::string(s);
        }
    }

    template <class... Ts, std::size_t... Is>
    std::tuple<Ts...> resolve_options_tuple(std::string_view scope, const Options<Ts...>& opts,
                                            std::index_sequence<Is...>) {
        const auto& specs = opts.specs();
        std::vector<std::string> resolved;
        resolved.reserve(specs.size());
        for (const auto& s : specs)
            resolved.push_back(register_option_value(scope, s));
        return std::tuple<Ts...>(parse_option_value<Ts>(resolved[Is], specs[Is].name)...);
    }

    std::string register_option_value(std::string_view scope, const OptionSpec& spec);
    std::optional<std::string> lookup_option_value(std::string_view scope, std::string_view name,
                                                   OptionSpec::Kind expected) const;
    void load_options_cache();
    Result<void> validate_options() const;
    Result<void> save_options_cache() const;
    void print_options() const;
    Result<void> reset_options_cache() const;
    Result<void> run_options_tui();
    void register_preset(std::string name, std::optional<Config> config, std::vector<std::string> options);
    template <class R>
    Project& add_preset_range(std::string name, std::optional<Config> config, R&& options) {
        std::vector<std::string> opts;
        for (const auto& s : options)
            opts.emplace_back(std::string_view(s));
        register_preset(std::move(name), std::move(config), std::move(opts));
        return *this;
    }
    void print_presets() const;

    std::string name_;
    std::filesystem::path cwd_;
    std::vector<std::unique_ptr<Target>> targets_;
    struct UserTask {
        std::string name, description;
        TaskFn fn;
    };
    std::vector<UserTask> user_tasks_;
    std::vector<TaskFn> pre_build_, post_build_;
    Config config_;
    bool configured_ {false};                                /* configure() was called */
    TargetDefaults defaults_;                                /* proj.defaults() */
    struct PresetDef {
        std::string name;
        std::optional<Config> config;
        std::vector<std::string> options;
    };
    std::vector<PresetDef> presets_;
    std::string selected_preset_;                            /* --preset NAME */
    bool preset_matched_ {false};
    std::optional<Config> active_preset_config_;
    std::vector<std::pair<std::string, Config>> subgraphs_;  /* targets(): per-triple graphs */
    bool subgraphs_set_ {false};
    std::string for_selector_;                               /* --for NAME: task-level subgraph */

    /* parsed CLI state */
    BuildMode mode_ {BuildMode::Debug};
    int jobs_ {0};
    bool verbose_ {false};
    bool dry_run_ {false};
    bool explain_ {false};
    bool list_tasks_ {false};                   /* `task list` / bare `task` */
    std::vector<std::string> requested_tasks_;  /* user tasks as "task:<name>" */
    std::vector<std::string> only_targets_;
    std::vector<std::string> test_tags_;        /* --tag filters for `test` */
    std::optional<std::filesystem::path> install_prefix_; /* --prefix PATH for `install` */
    bool install_strip_ {false};                /* --strip for `install` */
    std::string why_target_;                    /* `why <target>` query */
    bool update_mode_ {false};                  /* `update [dep...]` */
    std::vector<std::string> update_targets_;   /* empty = all floating deps */
    std::vector<std::string> fetched_packages_; /* package names passed to fetch/fetch_all */
    std::size_t updated_count_ {0};             /* packages refreshed during `update` */
    std::optional<std::filesystem::path> export_graph_path_; /* internal --export-graph for subprojects */
    std::vector<std::string> run_args_; /* after `--`, forwarded by run */
    std::optional<std::filesystem::path> build_root_;
    std::optional<Error> cli_error_;
    std::optional<Error> dep_error_;
    std::vector<std::string> subdir_target_names_; /* created by add_subdirectory */
    mutable std::vector<std::filesystem::path> truss_module_paths_; /* lazily discovered truss module paths */
    mutable bool truss_module_paths_loaded_ {false};

    /* user options state (-D overrides + options.cache + registered schema) */
    struct CliOption {
        std::string key;
        std::string value;
        bool bare {false};
    };
    struct RegisteredOption {
        std::string scope;
        OptionSpec spec;
        std::string value;
        bool from_cli {false};
        bool from_cache {false};
        bool from_preset {false};
    };
    std::vector<CliOption> cli_options_;
    std::vector<CliOption> preset_options_;
    std::vector<std::pair<std::string, std::string>> cached_options_;
    std::vector<RegisteredOption> registered_options_;
    mutable std::optional<Error> options_error_;
    bool cache_loaded_ {false};
    bool reset_options_ {false};
};

// Out-of-line Target option templates (Project is complete here).
template <class... Ts>
std::tuple<Ts...> Target::options(const Options<Ts...>& opts) {
    if (!owner_) {
        defer_error(Error {Error::Kind::Config, "target '" + name_ + "' has no owning Project for options()"});
        return {};
    }
    return owner_->options(name_, opts);
}

template <class Self, class... Ts>
Self& Target::passthrough_options(this Self& self, const Options<Ts...>& opts) {
    self.apply_passthrough_options(opts.specs(), false, "passthrough_options()");
    return self;
}

template <class Self, class... Ts>
Self& Target::public_passthrough_options(this Self& self, const Options<Ts...>& opts) {
    self.apply_passthrough_options(opts.specs(), true, "public_passthrough_options()");
    return self;
}

/**
 * \brief Chainable dependency resolution result supporting direct & lazy
 * `.fallback(...)`, `.required()`, `explicit operator bool()`, and implicit
 * conversion to `Result<TargetRef>` for `Target::depends_on()`.
 */
class DepChain {
public:
    DepChain(Project* owner, Result<TargetRef> primary, std::string step_label = "primary")
        : owner_(owner), result_(std::move(primary)) {
        if (!result_)
            tried_.push_back(std::move(step_label) + ": " + result_.error().message);
    }

    /// True if the primary or one of the fallbacks succeeded.
    bool has_value() const { return result_.has_value(); }
    /// Truthy when resolved, enabling `if (auto z = proj.system_lib("zlib"))`.
    explicit operator bool() const { return has_value(); }

    /// Resolved dependency result (or a combined Config error listing tried steps).
    Result<TargetRef> result() const {
        if (result_)
            return result_;
        if (required_ || tried_.size() > 1)
            return std::unexpected(make_combined_error());
        return result_;
    }

    /// Implicit conversion so `target.depends_on(chain)` works without unwrapping.
    operator Result<TargetRef>() const { return result(); }

    /// Direct fallback from an already-evaluated `Result<TargetRef>`.
    DepChain& fallback(Result<TargetRef> res) {
        if (result_)
            return *this;
        if (res) {
            result_ = std::move(res);
        } else {
            tried_.push_back("fallback #" + std::to_string(tried_.size()) + ": " + res.error().message);
            result_ = std::move(res);
        }
        return *this;
    }

    /// Direct fallback from a `TargetRef`.
    DepChain& fallback(TargetRef target) {
        if (!result_)
            result_ = target;
        return *this;
    }

    /// Direct fallback from an existing `Target`.
    DepChain& fallback(const Target& target) {
        if (!result_)
            result_ = TargetRef(const_cast<Target&>(target));
        return *this;
    }
    DepChain& fallback(const Target&&) = delete;

    /// Direct fallback from another `DepChain`.
    DepChain& fallback(const DepChain& other) {
        if (result_)
            return *this;
        if (other.result_) {
            result_ = other.result_;
        } else {
            for (const auto& step : other.tried_)
                tried_.push_back(step);
            result_ = other.result_;
        }
        return *this;
    }

    /// Direct fallback from a `SystemLibBuilder` (defined after `SystemLibBuilder`).
    DepChain& fallback(const SystemLibBuilder& other);

    /// Lazy fallback: `fn` is only invoked if all earlier steps failed.
    /// Accepts callables returning `Result<TargetRef>`, `TargetRef`, `Target&`,
    /// `const Target&`, `DepChain`, or `SystemLibBuilder`.
    template <std::invocable Fn>
    DepChain& fallback(Fn&& fn);

    /// Mark the chain as mandatory: if all steps failed, turns the error into a
    /// `Config` error listing every tried step and records it on the owning Project.
    DepChain& required() {
        required_ = true;
        if (!result_) {
            Error err = make_combined_error();
            result_ = std::unexpected(err);
            if (owner_)
                owner_->record_dep_error(std::move(err));
        }
        return *this;
    }

    const std::vector<std::string>& tried_steps() const { return tried_; }

private:
    Error make_combined_error() const {
        std::string msg = required_
            ? "required dependency failed after trying:"
            : "dependency resolution failed after trying:";
        for (const auto& step : tried_)
            msg += "\n  - " + step;
        return Error {Error::Kind::Config, std::move(msg)};
    }

    Project* owner_ {nullptr};
    Result<TargetRef> result_;
    std::vector<std::string> tried_;
    bool required_ {false};
};

/**
 * \brief Fluent builder returned by `proj.system_lib(name)`.
 *
 * Probes `pkg-config` by default (tweakable with `.pkg_config(false)`,
 * `.min_version(...)`, `.headers(...)`, `.libs(...)`, `.paths(...)`). Probing
 * runs lazily on first evaluation (`operator bool()`, `.has_value()`,
 * `.fallback(...)`, `.required()`, or passing to `depends_on()`) and is cached.
 */
class SystemLibBuilder {
public:
    SystemLibBuilder(Project* owner, std::string name)
        : owner_(owner), spec_ {std::move(name), true, {}, {}, {}, {}} {}

    /// Enable or disable `pkg-config` probing (enabled by default).
    SystemLibBuilder& pkg_config(bool v) { spec_.use_pkg_config = v; cached_.reset(); return *this; }
    /// Require at least this `pkg-config` version (e.g. `"1.2.11"`).
    SystemLibBuilder& min_version(std::string_view v) { spec_.min_version = std::string(v); cached_.reset(); return *this; }

    /// Required header file(s) for manual probing (single, braced list, or range).
    SystemLibBuilder& headers(std::string_view h) { return append_sv(spec_.headers, h); }
    SystemLibBuilder& headers(std::initializer_list<std::string_view> hs) { return append_range(spec_.headers, hs); }
    template <StringRange R>
    SystemLibBuilder& headers(R&& hs) { return append_range(spec_.headers, std::forward<R>(hs)); }

    /// Library name(s) to link for manual probing (single, braced list, or range).
    SystemLibBuilder& libs(std::string_view l) { return append_sv(spec_.libs, l); }
    SystemLibBuilder& libs(std::initializer_list<std::string_view> ls) { return append_range(spec_.libs, ls); }
    template <StringRange R>
    SystemLibBuilder& libs(R&& ls) { return append_range(spec_.libs, std::forward<R>(ls)); }

    /// Extra search prefix/directory paths for manual probing (single, braced list, or range).
    SystemLibBuilder& paths(std::string_view p) { return append_sv(spec_.paths, p); }
    SystemLibBuilder& paths(std::initializer_list<std::string_view> ps) { return append_range(spec_.paths, ps); }
    template <StringRange R>
    SystemLibBuilder& paths(R&& ps) { return append_range(spec_.paths, std::forward<R>(ps)); }

    /// Probe (once, cached) and return the resulting `Result<TargetRef>`.
    Result<TargetRef> result() const {
        if (!cached_) {
            if (!owner_)
                cached_ = std::unexpected(Error {Error::Kind::Config, "system_lib() has no owning Project"});
            else
                cached_ = owner_->resolve_system_lib(spec_);
        }
        return *cached_;
    }

    /// True if the system library was found.
    bool has_value() const { return result().has_value(); }
    /// Truthy when found, enabling `if (auto z = proj.system_lib("zlib"))`.
    explicit operator bool() const { return has_value(); }
    /// Implicit conversion so `target.depends_on(proj.system_lib("zlib"))` works directly.
    operator Result<TargetRef>() const { return result(); }

    /// Convert to a `DepChain` for chaining fallbacks or marking required.
    DepChain to_chain() const {
        return DepChain(owner_, result(), "system_lib('" + spec_.name + "')");
    }

    /// Chain a direct or lazy fallback onto this system library probe.
    template <class Arg>
    DepChain fallback(Arg&& arg) const {
        DepChain chain = to_chain();
        chain.fallback(std::forward<Arg>(arg));
        return chain;
    }

    /// Mark this system library as mandatory (surfaces a Config error if missing).
    DepChain required() const {
        DepChain chain = to_chain();
        chain.required();
        return chain;
    }

private:
    SystemLibBuilder& append_sv(std::vector<std::string>& dst, std::string_view s) {
        dst.emplace_back(s);
        cached_.reset();
        return *this;
    }
    template <class R>
    SystemLibBuilder& append_range(std::vector<std::string>& dst, R&& r) {
        for (const auto& s : r)
            dst.emplace_back(std::string_view(s));
        cached_.reset();
        return *this;
    }

    Project* owner_ {nullptr};
    SystemLibSpec spec_;
    mutable std::optional<Result<TargetRef>> cached_;
};

inline DepChain& DepChain::fallback(const SystemLibBuilder& other) {
    if (result_)
        return *this;
    return fallback(other.to_chain());
}

template <std::invocable Fn>
DepChain& DepChain::fallback(Fn&& fn) {
    if (result_)
        return *this;
    using R = std::remove_cvref_t<std::invoke_result_t<Fn>>;
    if constexpr (std::same_as<R, Result<TargetRef>>) {
        return fallback(std::invoke(std::forward<Fn>(fn)));
    } else if constexpr (std::same_as<R, TargetRef>) {
        return fallback(TargetRef(std::invoke(std::forward<Fn>(fn))));
    } else if constexpr (std::derived_from<R, Target>) {
        return fallback(static_cast<const Target&>(std::invoke(std::forward<Fn>(fn))));
    } else if constexpr (std::same_as<R, DepChain>) {
        return fallback(std::invoke(std::forward<Fn>(fn)));
    } else if constexpr (std::same_as<R, SystemLibBuilder>) {
        return fallback(std::invoke(std::forward<Fn>(fn)).to_chain());
    } else {
        static_assert(std::same_as<R, Result<TargetRef>>,
                      "fallback() callable must return Result<TargetRef>, TargetRef, Target&, DepChain, or SystemLibBuilder");
        return *this;
    }
}

inline SystemLibBuilder Project::system_lib(std::string_view name) {
    return SystemLibBuilder(this, std::string(name));
}

inline DepChain Project::require(Result<TargetRef> primary) {
    return DepChain(this, std::move(primary), "primary");
}

inline DepChain Project::require(const Target& primary) {
    return DepChain(this, TargetRef(const_cast<Target&>(primary)), "target('" + primary.name() + "')");
}

inline DepChain Project::require(TargetRef primary) {
    return DepChain(this, primary, "target('" + primary.get().name() + "')");
}

inline DepChain Project::require(const DepChain& primary) {
    return primary;
}

inline DepChain Project::require(const SystemLibBuilder& primary) {
    return primary.to_chain();
}

/** \} */ // grp_api

} // namespace truss
