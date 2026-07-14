#pragma once

#include <string_view>

namespace memkv {

/** Compile-time metadata describing the current executable build. */
class BuildInfo final {
public:
    /** Returns the semantic project version. */
    [[nodiscard]] static constexpr std::string_view version() noexcept {
        return MEMKV_VERSION;
    }

    /** Returns the abbreviated source revision, or `unavailable` without a Git HEAD. */
    [[nodiscard]] static constexpr std::string_view git_commit() noexcept {
        return MEMKV_GIT_COMMIT;
    }

    /** Returns the compiler identity captured by CMake. */
    [[nodiscard]] static constexpr std::string_view compiler() noexcept {
        return MEMKV_COMPILER;
    }

    /** Returns the active CMake configuration name. */
    [[nodiscard]] static constexpr std::string_view build_type() noexcept {
        return MEMKV_BUILD_TYPE;
    }
};

}  // namespace memkv

