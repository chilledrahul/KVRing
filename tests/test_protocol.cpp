#include <random>

#include "protocol.h"
#include "test_framework.h"

using namespace protocol;

TEST(protocol_escape_roundtrips_special_bytes) {
    const std::vector<std::string> samples = {
        "", "plain", "a|b", "back\\slash", "line1\nline2", "cr\rlf", std::string("nul\0byte", 8),
        "\xff\xfe\x01", "||", "\\|\\n", "trailing\\", "\r\n"};
    for (const auto& s : samples) {
        const std::string wire = escape(s);
        CHECK(wire.find('\n') == std::string::npos);  // a value can never break the line framing
        CHECK(wire.find('\r') == std::string::npos);
        auto parts = split(wire);
        REQUIRE(parts.has_value());
        CHECK_EQ(parts->size(), size_t{1});
        CHECK_EQ((*parts)[0], s);
    }
}

TEST(protocol_split_basic_shapes) {
    CHECK_EQ(split("")->size(), size_t{1});  // one empty field
    CHECK_EQ((*split("A||B"))[1], std::string(""));
    CHECK_EQ(split("A||B")->size(), size_t{3});
    CHECK_EQ(split("|")->size(), size_t{2});
    CHECK_EQ((*split("a\\|b"))[0], std::string("a|b"));
    CHECK_EQ((*split("x\\ny"))[0], std::string("x\ny"));
}

TEST(protocol_split_rejects_malformed_escapes) {
    CHECK(!split("dangling\\").has_value());
    CHECK(!split("unknown\\x").has_value());
    CHECK(!split("SET|k|v\\").has_value());
    CHECK(!split("\\").has_value());
}

TEST(protocol_parse_u64_is_strict) {
    CHECK_EQ(parse_u64("0").value_or(99), uint64_t{0});
    CHECK_EQ(parse_u64("18446744073709551615").value_or(0), UINT64_MAX);
    CHECK(!parse_u64("18446744073709551616").has_value());  // overflow
    CHECK(!parse_u64("").has_value());
    CHECK(!parse_u64("-1").has_value());
    CHECK(!parse_u64("+1").has_value());
    CHECK(!parse_u64(" 1").has_value());
    CHECK(!parse_u64("1 ").has_value());
    CHECK(!parse_u64("0x10").has_value());
    CHECK(!parse_u64("999999999999999999999999").has_value());
}

TEST(protocol_join_split_fuzz_roundtrip) {
    std::mt19937 rng(1);
    const std::string alphabet = "ab|\\\n\r\xff";
    for (int iter = 0; iter < 5000; ++iter) {
        std::vector<std::string> fields(1 + rng() % 5);
        for (auto& f : fields) {
            const size_t len = rng() % 12;
            for (size_t i = 0; i < len; ++i) f.push_back(alphabet[rng() % alphabet.size()]);
        }
        auto back = split(join(fields));
        REQUIRE(back.has_value());
        CHECK(*back == fields);
    }
}

TEST(protocol_command_builders_produce_parseable_lines) {
    auto put = split(make_put("k", "v|w\nx", 42));
    REQUIRE(put.has_value());
    CHECK((*put == std::vector<std::string>{"PUT", "k", "v|w\nx", "42"}));
    auto tomb = split(make_tomb("k", 7));
    REQUIRE(tomb.has_value());
    CHECK((*tomb == std::vector<std::string>{"TOMB", "k", "7"}));
    CHECK((*split(make_getv("a|b")) == std::vector<std::string>{"GETV", "a|b"}));
    CHECK((*split(make_set("k", "")) == std::vector<std::string>{"SET", "k", ""}));
    CHECK_EQ(make_ping(), std::string("PING"));
}
