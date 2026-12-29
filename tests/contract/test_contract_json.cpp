// Copyright 2026 Summon Software Labs
// SPDX-License-Identifier: Apache-2.0
//
// Contract of the JSON writer and the JSON parser: one spelling per value, nothing lost on
// the way out and back, and a structured refusal that names the position of the fault.

#include <cstdint>
#include <exception>
#include <string>
#include <string_view>
#include <vector>

#include "asset_registry/text.hpp"
#include "json_encode.hpp"
#include "json_parse.hpp"
#include "test_harness.hpp"
#include "test_support.hpp"

using namespace asset_registry;
using namespace asset_test;

namespace {

using internal::JsonValue;

[[nodiscard]] Outcome<internal::JsonValuePtr> parse(std::string_view document, std::uint32_t depth = 32,
                                                    std::uint64_t values = 100000) {
    return internal::parse_json(document, depth, values);
}

[[nodiscard]] std::string encode_utf8(std::uint32_t point) {
    std::string text;
    if (point < 0x80U) {
        text.push_back(static_cast<char>(point));
    } else if (point < 0x800U) {
        text.push_back(static_cast<char>(0xC0U | (point >> 6U)));
        text.push_back(static_cast<char>(0x80U | (point & 0x3FU)));
    } else if (point < 0x10000U) {
        text.push_back(static_cast<char>(0xE0U | (point >> 12U)));
        text.push_back(static_cast<char>(0x80U | ((point >> 6U) & 0x3FU)));
        text.push_back(static_cast<char>(0x80U | (point & 0x3FU)));
    } else {
        text.push_back(static_cast<char>(0xF0U | (point >> 18U)));
        text.push_back(static_cast<char>(0x80U | ((point >> 12U) & 0x3FU)));
        text.push_back(static_cast<char>(0x80U | ((point >> 6U) & 0x3FU)));
        text.push_back(static_cast<char>(0x80U | (point & 0x3FU)));
    }
    return text;
}

[[nodiscard]] std::string hex4(std::uint32_t unit) {
    static constexpr char kDigits[] = "0123456789aBcDeF";
    std::string text = "\\u";
    for (const unsigned shift : {12U, 8U, 4U, 0U}) {
        text.push_back(kDigits[(unit >> shift) & 0x0FU]);
    }
    return text;
}

[[nodiscard]] std::string escape_of(std::uint32_t point) {
    if (point < 0x10000U) {
        return hex4(point);
    }
    const std::uint32_t offset = point - 0x10000U;
    return hex4(0xD800U + (offset >> 10U)) + hex4(0xDC00U + (offset & 0x3FFU));
}

[[nodiscard]] std::string sample_document() {
    internal::JsonWriter writer(1);
    writer.begin_object();
    writer.key("name");
    writer.value_string("a \"quoted\" \\ text \xE6\x9C\xBA \xF0\x9F\x9A\x80 end");
    writer.key("count");
    writer.value_unsigned(18446744073709551615ULL);
    writer.key("flags");
    writer.begin_array();
    writer.value_bool(true);
    writer.value_bool(false);
    writer.value_null();
    writer.begin_object();
    writer.end_object();
    writer.begin_array();
    writer.end_array();
    writer.end_array();
    writer.end_object();
    return writer.take();
}

}  // namespace

AR_TEST(contract, an_integer_has_exactly_one_accepted_spelling) {
    const char* refused[] = {"-0",  "-00", "-007", "-5",  "-1",  "-9223372036854775808", "-", "+1", "00", "01", "1.0",
                             "1e3", "1E3", "0x10", ".5", "1.", "18446744073709551616", "99999999999999999999999"};
    for (const char* text : refused) {
        for (const std::string& document : {std::string(text), "[" + std::string(text) + "]",
                                            "{\"n\": " + std::string(text) + "}"}) {
            const auto parsed = parse(document);
            AR_CHECK_MSG(!parsed.has_value(), document);
            if (!parsed.has_value()) {
                AR_CHECK(parsed.code() == ErrorCode::ImportRecordInvalid);
            }
        }
    }
    for (const std::uint64_t value : {std::uint64_t{0}, std::uint64_t{7}, std::uint64_t{9007199254740993ULL},
                                      std::uint64_t{9223372036854775808ULL}, std::uint64_t{18446744073709551615ULL}}) {
        internal::JsonWriter writer(0);
        writer.value_unsigned(value);
        AR_REQUIRE_OK(parsed, parse(writer.str()));
        AR_CHECK(parsed->kind == JsonValue::Kind::UInt);
        AR_CHECK(parsed->unsigned_value == value);
    }
}

AR_TEST(contract, a_refusal_names_the_byte_where_the_fault_begins) {
    struct Case {
        std::string document;
        std::size_t position;
    };
    const std::vector<Case> cases = {
        {"[1, x]", 4},
        {"[1, 2] x", 7},
        {"{\"a\": 1, \"b\" 2}", 13},
        {"{\"a\": 1, \"a\": 2}", 9},
        {"[\"abc\\q\"]", 5},
        {"[\"abc\\ud800x\"]", 5},
        {"[\"abc\\ud800\\u0041\"]", 5},
        {"[\"abc\\udc00\"]", 5},
        {"[0, 0017]", 4},
        {"[18446744073709551616]", 1},
        {"[0, \"" + std::string(500, 'x') + "\xFF" + "\", 0]", 4},
        {"[0, \"nul \\u0000 inside\", 0]", 4},
        {"[\"a\nb\"]", 3},
    };
    for (const Case& item : cases) {
        const auto parsed = parse(item.document);
        AR_CHECK_MSG(!parsed.has_value(), item.document);
        if (!parsed.has_value()) {
            const std::string expected = "at byte " + std::to_string(item.position) + ":";
            AR_CHECK_MSG(parsed.error().message().find(expected) != std::string::npos,
                         expected + " <- " + parsed.error().message());
        }
    }
}

AR_TEST(contract, every_code_point_survives_the_writer_and_the_parser) {
    std::uint64_t accepted = 0;
    std::string run;
    std::string escaped;
    const auto flush = [&run, &escaped]() {
        internal::JsonWriter writer(0);
        writer.value_string(run);
        const auto direct = parse(writer.str());
        const auto spelled = parse("\"" + escaped + "\"");
        AR_CHECK(direct.has_value() && direct.value()->text == run);
        AR_CHECK(spelled.has_value() && spelled.value()->text == run);
        run.clear();
        escaped.clear();
    };
    for (std::uint32_t point = 0; point <= 0x10FFFFU; ++point) {
        if (point >= 0xD800U && point <= 0xDFFFU) {
            continue;
        }
        const std::string text = encode_utf8(point);
        if (validate_utf8(text, true) != Utf8Status::Valid) {
            // What the registry does not store is refused in both spellings.
            AR_CHECK(!parse("\"" + escape_of(point) + "\"").has_value());
            if (point >= 0x20U) {
                AR_CHECK(!parse("\"" + text + "\"").has_value());
            }
            continue;
        }
        ++accepted;
        run += text;
        escaped += escape_of(point);
        if (run.size() > 4096) {
            flush();
        }
    }
    flush();
    AR_CHECK(accepted > 1000000);
}

AR_TEST(contract, malformed_text_never_enters_through_a_string) {
    const std::string refused[] = {
        "\"\\ud800\"", "\"\\udfff\"", "\"\\ud800\\ud800\"", "\"\\u12\"", "\"\\u12g4\"", "\"\\x41\"", "\"\\\"",
        "\"abc", "\"a\tb\"", std::string("\"a\0b\"", 5), "\"\\u0000\"", "\"\x80\"", "\"\xC0\x80\"", "\"\xED\xA0\x80\"",
        "\"\xF4\x90\x80\x80\"", "\"\xE2\x82\"", "\xEF\xBB\xBF{}", "'a'", "\"\\uFEFF\""};
    for (const std::string& document : refused) {
        const auto parsed = parse(document);
        AR_CHECK_MSG(!parsed.has_value(), document);
    }
}

AR_TEST(contract, structure_is_exact) {
    const char* refused[] = {"", " ", "{", "}", "[", "]", "[1,]", "[,1]", "[1 2]", "{,}", "{\"a\"}", "{\"a\":}", "{\"a\":1,}",
                             "{a:1}", "{\"a\":1 \"b\":2}", "{1:2}", "tru", "TRUE", "nul", "nullx", "[true false]", "[] []",
                             "{} ,", "[1]]", "// c\n1", "NaN", "Infinity", "{\"a\":1,\"\\u0061\":2}", "\v1"};
    for (const char* document : refused) {
        const auto parsed = parse(document);
        AR_CHECK_MSG(!parsed.has_value(), document);
    }
    AR_REQUIRE_OK(root, parse(" \t\r\n{ \"b\" : [ ] , \"a\" : { } } \n"));
    AR_REQUIRE_CHECK(root->members.size() == 2);
    AR_CHECK(root->members[0].name == "b");
    AR_CHECK(root->members[1].name == "a");
}

AR_TEST(contract, depth_and_value_bounds_hold_exactly) {
    for (const std::uint32_t depth : {1U, 2U, 31U, 64U}) {
        const std::string fits = std::string(depth, '[') + "0" + std::string(depth, ']');
        const std::string exceeds = "[" + fits + "]";
        AR_CHECK(parse(fits, depth).has_value());
        AR_CHECK(!parse(exceeds, depth).has_value());
    }
    AR_CHECK(!parse(std::string(3000000, '['), 64).has_value());
    std::string many = "[0";
    for (int index = 0; index < 99; ++index) {
        many += ",0";
    }
    many += "]";
    AR_CHECK(parse(many, 4, 101).has_value());
    AR_CHECK(!parse(many, 4, 100).has_value());
}

AR_TEST(contract, damage_at_every_byte_ends_in_a_value_or_a_refusal) {
    const std::string document = sample_document();
    AR_REQUIRE_OK(intact, parse(document));
    AR_CHECK(intact->members.size() == 3);
    for (std::size_t length = 0; length < document.size(); ++length) {
        AR_CHECK_MSG(!parse(document.substr(0, length)).has_value(), std::to_string(length));
    }
    std::string damaged = document;
    for (std::size_t index = 0; index < document.size(); ++index) {
        for (unsigned value = 0; value < 256; ++value) {
            damaged[index] = static_cast<char>(static_cast<unsigned char>(value));
            try {
                const auto parsed = parse(damaged);
                if (!parsed.has_value()) {
                    AR_CHECK(parsed.code() == ErrorCode::ImportRecordInvalid);
                }
            } catch (const std::exception& error) {
                AR_CHECK_MSG(false, "byte " + std::to_string(index) + ": " + error.what());
            }
        }
        damaged[index] = document[index];
    }
}
