#include "core/jc_error.hpp"

#include <catch2/catch_test_macros.hpp>

#include <string>

using namespace just_godot;

TEST_CASE("JCError formats source, offset, reason and code", "[error]") {
    JCError error;
    error.code = JCErrorCode::malformed;
    error.source = "pc.tab";
    error.offset = 0x1a;
    error.reason = "truncated record";

    REQUIRE(error.format() == "pc.tab@0x1a: truncated record (malformed)");
}

TEST_CASE("JCError format fills empty fields deterministically", "[error]") {
    JCError error;
    error.offset = 0;

    REQUIRE(error.format() == "<unknown>@0x0: unspecified error (unknown)");
}

TEST_CASE("JCErrorCode names round-trip and reject unknown text", "[error]") {
    const JCErrorCode codes[] = {
        JCErrorCode::invalid_argument, JCErrorCode::out_of_range, JCErrorCode::malformed,
        JCErrorCode::unsupported,      JCErrorCode::io,           JCErrorCode::unknown,
    };

    for (const JCErrorCode code : codes) {
        const auto parsed = jc_error_code_from_name(jc_error_code_name(code));
        REQUIRE(parsed.has_value());
        REQUIRE(*parsed == code);
    }

    REQUIRE_FALSE(jc_error_code_from_name("not_a_code").has_value());
    REQUIRE_FALSE(jc_error_code_from_name("MALFORMED").has_value());
}

TEST_CASE("JCResult carries either a value or a structured error", "[result]") {
    auto ok = JCResult<int>::ok(42);
    REQUIRE(ok.has_value());
    REQUIRE(static_cast<bool>(ok));
    REQUIRE(ok.value() == 42);

    JCError error;
    error.code = JCErrorCode::out_of_range;
    error.source = "pc01.arc";
    error.offset = 0x200;
    error.reason = "entry outside page";

    auto failed = JCResult<int>::err(error);
    REQUIRE_FALSE(failed.has_value());
    REQUIRE_FALSE(static_cast<bool>(failed));
    REQUIRE(failed.error().format() == "pc01.arc@0x200: entry outside page (out_of_range)");

    auto moved = std::move(ok);
    REQUIRE(moved.value() == 42);
}
