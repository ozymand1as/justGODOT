#include "core/provenance.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <string_view>
#include <utility>

using namespace just_godot;

TEST_CASE("JCProvenance labels round-trip through canonical names", "[provenance]") {
    constexpr std::array<std::pair<JCProvenance, std::string_view>, 5> kExpected{{
        {JCProvenance::decoded, "decoded"},
        {JCProvenance::oracle_measured, "oracle-measured"},
        {JCProvenance::native, "native"},
        {JCProvenance::fallback, "fallback"},
        {JCProvenance::unknown, "unknown"},
    }};

    for (const auto &[value, name] : kExpected) {
        REQUIRE(jc_provenance_name(value) == name);
        const auto parsed = jc_provenance_from_name(name);
        REQUIRE(parsed.has_value());
        REQUIRE(*parsed == value);
    }
}

TEST_CASE("JCProvenance parser rejects non-canonical text", "[provenance]") {
    REQUIRE_FALSE(jc_provenance_from_name("").has_value());
    REQUIRE_FALSE(jc_provenance_from_name("oracle_measured").has_value());
    REQUIRE_FALSE(jc_provenance_from_name("Decoded").has_value());
    REQUIRE_FALSE(jc_provenance_from_name("approximation").has_value());
}

TEST_CASE("JCProvenance formats log annotations", "[provenance]") {
    REQUIRE(jc_format_provenance(JCProvenance::decoded, "terrain.height") ==
            "terrain.height [decoded]");
    REQUIRE(jc_format_provenance(JCProvenance::oracle_measured, "camera.fov") ==
            "camera.fov [oracle-measured]");
    REQUIRE(jc_format_provenance(JCProvenance::fallback) == "[fallback]");
}

TEST_CASE("Only decoded provenance counts as decoded evidence", "[provenance]") {
    REQUIRE(jc_provenance_is_decoded(JCProvenance::decoded));
    REQUIRE_FALSE(jc_provenance_is_decoded(JCProvenance::oracle_measured));
    REQUIRE_FALSE(jc_provenance_is_decoded(JCProvenance::native));
    REQUIRE_FALSE(jc_provenance_is_decoded(JCProvenance::fallback));
    REQUIRE_FALSE(jc_provenance_is_decoded(JCProvenance::unknown));
}
