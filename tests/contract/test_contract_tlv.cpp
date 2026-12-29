// Copyright 2026 Summon Software Labs
// SPDX-License-Identifier: Apache-2.0
//
// Contract of the framed codec: every element is confined to the list that declares it,
// every value has one encoding, and no input moves the reader out of its buffer.

#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include "test_harness.hpp"
#include "test_support.hpp"

#include "asset_registry/asset_registry.hpp"
#include "tlv.hpp"

using namespace asset_registry::internal;
using namespace asset_test;

namespace {

constexpr std::uint64_t kList = 3;
constexpr std::uint64_t kScalar = 4;

#if defined(NDEBUG) && !defined(__SANITIZE_ADDRESS__)
constexpr std::uint64_t kRounds = 200000;
#else
constexpr std::uint64_t kRounds = 10000;
#endif

/// An outer list of an inner list (1, 2) and the scalar 3, then the top-level scalar 4.
[[nodiscard]] std::string nested_sample() {
    TlvWriter writer;
    writer.open_list(kList, 2);
    writer.open_list(kList, 2);
    writer.append_unsigned(kScalar, 1);
    writer.append_unsigned(kScalar, 2);
    writer.close_list();
    writer.append_unsigned(kScalar, 3);
    writer.close_list();
    writer.append_unsigned(kScalar, 4);
    return writer.take();
}

/// Reads whatever is there without knowing the tags. Returns the number of elements.
std::uint64_t walk(TlvReader& reader, SeededRandom& random) {
    std::uint64_t elements = 0;
    while (reader.next()) {
        ++elements;
        std::uint64_t number = 0;
        std::string text;
        std::vector<std::uint8_t> octets;
        bool flag = false;
        switch (random.below(8)) {
            case 0:
                (void)reader.read_unsigned(number);
                break;
            case 1:
                (void)reader.read_string(text);
                break;
            case 2:
                (void)reader.read_bytes(octets);
                break;
            case 3:
                (void)reader.read_bool(flag);
                break;
            case 4:
                reader.skip();
                break;
            case 5:
                reader.leave_list();
                break;
            default:
                (void)reader.read_list(std::numeric_limits<std::uint64_t>::max(), number);
                break;
        }
        AR_CHECK(text.size() <= reader.offset() && octets.size() <= reader.offset());
    }
    return elements;
}

}  // namespace

AR_TEST(contract, leaving_a_list_keeps_the_count_of_the_list_around_it) {
    std::string bytes = nested_sample();
    // The outer list declares its inner list only, so the scalar 3 belongs to nothing.
    AR_REQUIRE_CHECK(bytes.size() == 18 && bytes[2] == 2);
    bytes[2] = 1;
    TlvReader reader(bytes, 8);
    reader.begin();
    std::uint64_t count = 0;
    AR_REQUIRE_CHECK(reader.next() && reader.read_list(8, count) && count == 1);
    AR_REQUIRE_CHECK(reader.next() && reader.read_list(8, count) && count == 2);
    reader.leave_list();
    AR_CHECK(reader.depth() == 1);
    AR_CHECK_MSG(!reader.next(), "an element the outer list does not declare was handed out");
    AR_CHECK(!reader.ok());
}

AR_TEST(contract, skipping_an_element_keeps_the_count_of_the_list_around_it) {
    for (const bool enter : {false, true}) {
        std::string bytes = nested_sample();
        AR_REQUIRE_CHECK(bytes.size() == 18);
        bytes[2] = 1;
        TlvReader reader(bytes, 8);
        reader.begin();
        std::uint64_t count = 0;
        AR_REQUIRE_CHECK(reader.next() && reader.read_list(8, count) && reader.next());
        if (enter) {
            AR_REQUIRE_CHECK(reader.read_list(8, count));
        }
        reader.skip();
        AR_CHECK(reader.depth() == 1);
        AR_CHECK_MSG(!reader.next(), "an element the outer list does not declare was handed out");
        AR_CHECK(!reader.ok());
    }
}

AR_TEST(contract, leaving_and_skipping_go_on_with_the_next_sibling) {
    const std::string bytes = nested_sample();
    for (unsigned way = 0; way < 4; ++way) {
        TlvReader reader(bytes, 8);
        reader.begin();
        std::uint64_t count = 0;
        AR_REQUIRE_CHECK(reader.next() && reader.read_list(8, count) && reader.next());
        if (way != 0) {
            AR_REQUIRE_CHECK(reader.read_list(8, count));
        }
        if (way == 3) {
            AR_REQUIRE_CHECK(reader.next());
        }
        if (way >= 2) {
            reader.leave_list();
        } else {
            reader.skip();
        }
        std::uint64_t value = 0;
        AR_REQUIRE_CHECK(reader.next() && reader.read_unsigned(value));
        AR_CHECK_MSG(value == 3 && reader.depth() == 1, "way " + std::to_string(way));
        AR_REQUIRE_CHECK(reader.next() && reader.read_unsigned(value));
        AR_CHECK_MSG(value == 4 && reader.depth() == 0, "way " + std::to_string(way));
        AR_CHECK(!reader.next() && reader.complete());
    }
}

AR_TEST(contract, bytes_behind_the_declared_children_are_refused) {
    // The list declares one child of three bytes inside a payload that holds six more.
    const std::string bytes("\x03\x0A\x01\x04\x01\x01\x04\x01\x02\x04\x01\x03", 12);
    TlvReader reader(bytes, 8);
    reader.begin();
    std::uint64_t value = 0;
    AR_REQUIRE_CHECK(reader.next() && reader.read_list(8, value) && value == 1);
    AR_REQUIRE_CHECK(reader.next() && reader.read_unsigned(value) && value == 1);
    AR_CHECK(!reader.next());
    AR_CHECK_MSG(!reader.ok(), "six bytes of the list were stepped over");
    AR_CHECK(!reader.complete() && !reader.exhausted());
}

AR_TEST(contract, an_integer_has_one_width) {
    std::vector<std::uint64_t> values = {0, std::numeric_limits<std::uint64_t>::max()};
    for (unsigned bit = 0; bit < 64; ++bit) {
        values.push_back(std::uint64_t{1} << bit);
        values.push_back((std::uint64_t{1} << bit) - 1U);
    }
    for (const std::uint64_t value : values) {
        // As a value, as a tag, and once in every other width.
        TlvWriter writer;
        writer.append_unsigned(value, value);
        const std::string bytes = writer.take();
        TlvReader reader(bytes, 1);
        reader.begin();
        std::uint64_t again = 0;
        AR_REQUIRE_CHECK(reader.next());
        AR_CHECK(reader.tag() == value && reader.read_unsigned(again) && again == value);
        AR_CHECK(!reader.next() && reader.complete());
        AR_CHECK(reader.offset() == bytes.size());
        std::size_t accepted = 0;
        for (std::size_t width = 0; width <= 9; ++width) {
            std::string forged(1, '\x01');
            forged.push_back(static_cast<char>(static_cast<std::uint8_t>(width)));
            for (std::size_t index = width; index > 0; --index) {
                forged.push_back(index > 8 ? '\0' : static_cast<char>(static_cast<std::uint8_t>(value >> ((index - 1) * 8U))));
            }
            TlvReader forged_reader(forged, 1);
            forged_reader.begin();
            AR_REQUIRE_CHECK(forged_reader.next());
            if (forged_reader.read_unsigned(again) && again == value) {
                ++accepted;
            }
        }
        AR_CHECK_MSG(accepted == 1, std::to_string(value) + " is accepted in " + std::to_string(accepted) + " widths");
    }
}

AR_TEST(contract, lengths_and_counts_near_the_end_of_the_range_are_refused) {
    for (const std::uint64_t huge : {std::numeric_limits<std::uint64_t>::max(), std::numeric_limits<std::uint64_t>::max() - 1U,
                                     std::numeric_limits<std::uint64_t>::max() - 12U, static_cast<std::uint64_t>(std::uint64_t{1} << 63U), static_cast<std::uint64_t>(std::uint64_t{1} << 32U)}) {
        TlvWriter writer;
        writer.append_unsigned(huge, 0);
        const std::string number = writer.take().substr(0, varint_size(huge));
        // As the length of an element, at the top and inside a list.
        for (const std::string& prefix : {std::string("\x04", 1), std::string("\x04\x01\x07\x04", 4)}) {
            const std::string bytes = prefix + number + "abc";
            TlvReader reader(bytes, 8);
            reader.begin();
            while (reader.next()) {
            }
            AR_CHECK(reader.status() == TlvStatus::LengthOverflow);
        }
        // As the count of a list, with every bound the caller may pass.
        std::string list(1, '\x03');
        list.push_back(static_cast<char>(static_cast<std::uint8_t>(number.size() + 3)));
        list += number + std::string("\x04\x01\x07", 3);
        TlvReader reader(list, 8);
        reader.begin();
        std::uint64_t count = 0;
        AR_REQUIRE_CHECK(reader.next());
        AR_CHECK(!reader.read_list(std::numeric_limits<std::uint64_t>::max(), count));
        AR_CHECK(reader.status() == TlvStatus::CountExceeded && count == 0);
    }
    // Eleven continuation bytes, and a tenth byte that carries more than the last bit.
    for (const std::string& bytes : {std::string(11, '\xFF'), std::string(9, '\xFF') + "\x02"}) {
        TlvReader reader(bytes, 8);
        reader.begin();
        AR_CHECK(!reader.next() && reader.status() == TlvStatus::IntegerOverflow);
    }
}

AR_TEST(contract, the_depth_is_bounded_and_not_taken_from_the_input) {
    constexpr std::uint32_t kDepth = 200;
    TlvWriter writer;
    for (std::uint32_t level = 0; level < kDepth; ++level) {
        writer.open_list(kList, 1);
    }
    for (std::uint32_t level = 0; level < kDepth; ++level) {
        writer.close_list();
    }
    const std::string bytes = writer.take();
    for (const std::uint32_t bound : {1U, 7U, kDepth - 1U, kDepth}) {
        TlvReader reader(bytes, bound);
        reader.begin();
        std::uint32_t entered = 0;
        std::uint64_t count = 0;
        while (reader.next() && reader.read_list(1, count)) {
            ++entered;
        }
        AR_CHECK(entered == bound);
        AR_CHECK(bound == kDepth ? reader.complete() : reader.status() == TlvStatus::DepthExceeded);
    }
}

AR_TEST(contract, no_input_moves_the_reader_out_of_its_buffer) {
    SeededRandom random(217217);
    for (std::uint64_t round = 0; round < kRounds; ++round) {
        // Small tags, lengths and counts, so that many elements nest.
        std::vector<char> bytes(static_cast<std::size_t>(random.below(40)));
        for (char& octet : bytes) {
            octet = static_cast<char>(static_cast<std::uint8_t>(random.below(16) == 0 ? random.below(256) : random.below(9)));
        }
        TlvReader reader(std::string_view(bytes.data(), bytes.size()), 1U + static_cast<std::uint32_t>(random.below(6)));
        reader.begin();
        const std::uint64_t elements = walk(reader, random);
        AR_CHECK(elements <= bytes.size());
        AR_CHECK(reader.offset() <= bytes.size());
    }
}
