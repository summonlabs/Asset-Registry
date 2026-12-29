// Copyright 2026 Summon Software Labs
// SPDX-License-Identifier: Apache-2.0
//
// Contract of the typed values: one spelling per value, hostile text refused rather than
// normalised, and nothing accepted that the store could not read back.

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "asset_registry/text.hpp"
#include "test_harness.hpp"
#include "test_support.hpp"
#include "uuid.hpp"

using namespace asset_registry;
using namespace asset_test;

namespace {

constexpr std::int64_t kSecond = 1000000000;

[[nodiscard]] std::string repeat(std::string_view piece, std::size_t count) {
    std::string result;
    for (std::size_t index = 0; index < count; ++index) {
        result += piece;
    }
    return result;
}

/// Every text of one to three characters over the letters given.
[[nodiscard]] std::vector<std::string> short_texts(std::string_view letters) {
    std::vector<std::string> result;
    for (const char first : letters) {
        result.push_back(std::string(1, first));
        for (const char second : letters) {
            result.push_back(std::string{first, second});
            for (const char third : letters) {
                result.push_back(std::string{first, second, third});
            }
        }
    }
    return result;
}

template <typename Identity>
[[nodiscard]] std::optional<Identity> restored(std::string_view manufacturer, std::string_view serial,
                                               const std::optional<std::string>& model) {
    if constexpr (requires { Identity::restore(manufacturer, serial, model); }) {
        return Identity::restore(manufacturer, serial, model);
    } else {
        return std::nullopt;
    }
}

template <typename Policy>
[[nodiscard]] bool policy_is_refused(const Policy& policy) {
    if constexpr (requires { validate_policy(policy); }) {
        return validate_policy(policy).has_value();
    } else {
        return false;
    }
}

[[nodiscard]] std::string two_digits(unsigned value) {
    std::string result;
    result.push_back(static_cast<char>('0' + value / 10U % 10U));
    result.push_back(static_cast<char>('0' + value % 10U));
    return result;
}

[[nodiscard]] std::string date_text(unsigned year, unsigned month, unsigned day) {
    return two_digits(year / 100U) + two_digits(year % 100U) + "-" + two_digits(month) + "-" + two_digits(day);
}

}  // namespace

// ---------------------------------------------------------------------------
// Text
// ---------------------------------------------------------------------------

AR_TEST(contract, names_and_serials_carry_no_line_break_tab_or_joiner) {
    const std::array<std::string, 9> hidden = {
        "\t",                            // tab
        "\n",                            // line feed
        "\r",                            // carriage return
        "\xE2\x80\x8C",                  // zero width non-joiner
        "\xE2\x80\x8D",                  // zero width joiner
        "\xE2\x80\xA8",                  // line separator
        "\xE2\x81\xA3",                  // invisible separator
        "\xD8\x9C",                      // arabic letter mark
        "\xF3\xA0\x81\x81",              // tag letter
    };
    for (std::size_t index = 0; index < hidden.size(); ++index) {
        const std::string text = "SN" + hidden[index] + "1";
        const std::string which = "form " + std::to_string(index);
        AR_CHECK_MSG(!is_display_text(text, 192), which);
        AR_CHECK_MSG(!is_serial_number_text(text), which);
        AR_CHECK_MSG(!SerialNumber::create(text).has_value(), which);
        AR_CHECK_MSG(!ManufacturerIdentity::create(text).has_value(), which);
        AR_CHECK_MSG(!ModelIdentity::create(text).has_value(), which);
        AR_CHECK_MSG(!SerialIdentity::parse("Acme//" + text).has_value(), which);
    }
    // Free text may span lines and may carry the joiners some scripts and emoji need.
    AR_CHECK(validate_utf8("first\nsecond\tcolumn") == Utf8Status::Valid);
    AR_CHECK(validate_utf8("a\xE2\x80\x8D" "b") == Utf8Status::Valid);
}

AR_TEST(contract, a_display_name_with_a_line_break_is_refused_everywhere) {
    auto context = detached_registry();
    AssetRegistry& registry = *context.registry;
    RegisterAssetRequest request = make_request("two-lines", AssetClass::Server, "Acme", "TL-1");
    request.metadata.display_name = "first\nsecond";
    AR_REQUIRE_ERROR(refused, registry.register_asset(context.session, context.session.advance(), request),
                     ErrorCode::MalformedText);
    request.metadata.display_name = "first";
    AR_REQUIRE_OK(registered, registry.register_asset(context.session, context.session.advance(), request));
    MetadataPatch patch;
    patch.display_name = "first\tsecond";
    AR_REQUIRE_ERROR(patched,
                     registry.update_metadata(context.session, context.session.advance(), registered.id, std::nullopt,
                                              patch),
                     ErrorCode::MalformedText);
    // Notes are free text.
    MetadataPatch notes;
    notes.notes = "first\nsecond";
    AR_REQUIRE_OK(noted, registry.update_metadata(context.session, context.session.advance(), registered.id,
                                                  std::nullopt, notes));
}

AR_TEST(contract, comparison_keys_of_broken_text_keep_every_byte) {
    AR_CHECK(make_comparison_key("\xE0\x80\x80") != make_comparison_key("\xE0\x80\x81"));
    AR_CHECK(make_comparison_key("\xE0\x80\x80") == "\xE0\x80\x80");
    AR_CHECK(make_comparison_key("a \xFF") != make_comparison_key("a\xFF"));
    AR_CHECK(make_comparison_key("\xFF a") != make_comparison_key("\xFF" "a"));
}

AR_TEST(contract, ascii_foldable_means_that_the_folded_key_is_ascii) {
    const std::array<std::string, 10> texts = {
        "SN-1",
        "\xEF\xBC\xA1",      // full-width A
        "a\xC2\xA0" "b",     // non-breaking space
        "a\xE3\x80\x80" "b", // ideographic space
        "a\xE2\x80\x8B" "b", // zero width space, dropped
        "a\xE2\x80\xAF" "b", // narrow non-breaking space
        "\xC3\xBC",          // u with diaeresis
        "\xEF\xBC\xA1\xC3\xBC",
        "a\xFF",
        "",
    };
    for (std::size_t index = 0; index < texts.size(); ++index) {
        const std::string key = make_comparison_key(texts[index]);
        const bool ascii = std::all_of(key.begin(), key.end(), [](char character) {
            return static_cast<unsigned char>(character) < 0x80U;
        });
        AR_CHECK_MSG(is_ascii_foldable(texts[index]) == ascii, "text " + std::to_string(index));
    }
}

AR_TEST(contract, every_code_point_is_decided_the_same_way_by_text_and_key) {
    // Control: the encoder of the key and the decoder agree on every valid code point outside the
    // folded forms, and a single code point always counts as one.
    for (std::uint32_t code_point = 0x20; code_point <= 0x10FFFF; code_point += code_point < 0x3100 ? 1U : 37U) {
        std::string text;
        if (code_point < 0x80) {
            text.push_back(static_cast<char>(code_point));
        } else if (code_point < 0x800) {
            text.push_back(static_cast<char>(0xC0U | (code_point >> 6U)));
            text.push_back(static_cast<char>(0x80U | (code_point & 0x3FU)));
        } else if (code_point < 0x10000) {
            text.push_back(static_cast<char>(0xE0U | (code_point >> 12U)));
            text.push_back(static_cast<char>(0x80U | ((code_point >> 6U) & 0x3FU)));
            text.push_back(static_cast<char>(0x80U | (code_point & 0x3FU)));
        } else {
            text.push_back(static_cast<char>(0xF0U | (code_point >> 18U)));
            text.push_back(static_cast<char>(0x80U | ((code_point >> 12U) & 0x3FU)));
            text.push_back(static_cast<char>(0x80U | ((code_point >> 6U) & 0x3FU)));
            text.push_back(static_cast<char>(0x80U | (code_point & 0x3FU)));
        }
        const Utf8Status status = validate_utf8(text);
        if (code_point >= 0xD800 && code_point <= 0xDFFF) {
            AR_CHECK(status == Utf8Status::SurrogateCodePoint);
            continue;
        }
        if (status != Utf8Status::Valid) {
            AR_CHECK(status == Utf8Status::DisallowedCodePoint);
            AR_CHECK(!is_display_text(text, 8));
            continue;
        }
        AR_CHECK(utf8_code_point_count(text) == 1);
        const bool folded = code_point < 0x80 || code_point == 0x2007 || code_point == 0x202F ||
                            (code_point >= 0xFF01 && code_point <= 0xFF5E);
        if (!folded) {
            AR_CHECK(make_comparison_key(text) == text);
        }
    }
}

AR_TEST(contract, syntax_predicates_hold_at_both_ends_of_every_length) {
    AR_CHECK(is_identity_namespace(repeat("a", 32)));
    AR_CHECK(!is_identity_namespace(repeat("a", 33)));
    AR_CHECK(is_dotted_identity_path(repeat("a", 64)));
    AR_CHECK(!is_dotted_identity_path(repeat("a", 65)));
    AR_CHECK(is_label_key(repeat("a", 63)));
    AR_CHECK(!is_label_key(repeat("a", 64)));
    AR_CHECK(is_display_text(repeat("a", 192), 192));
    AR_CHECK(!is_display_text(repeat("a", 193), 192));
    // Bytes count for the bytes and characters for the characters.
    AR_CHECK(SerialNumber::create(repeat("x", 64)).has_value());
    AR_CHECK(!SerialNumber::create(repeat("x", 65)).has_value());
    AR_CHECK(SerialNumber::create(repeat("\xC3\xBC", 64)).has_value());
    AR_CHECK(!SerialNumber::create(repeat("\xE6\x9C\xBA", 43)).has_value());
    AR_CHECK(OwnerId::create(repeat("a", 60) + "." + repeat("b", 60) + ".cccccc").has_value());
    AR_CHECK(!OwnerId::create(repeat("a", 60) + "." + repeat("b", 60) + ".ccccccc").has_value());
    AR_CHECK(WriterId::create(repeat("A", 128)).has_value());
    AR_CHECK(!WriterId::create(repeat("A", 129)).has_value());
    AR_CHECK(!WriterId::create(std::string_view("a\0b", 3)).has_value());
    AR_CHECK(!OwnerId::create(std::string_view("a\0b", 3)).has_value());
    AR_CHECK(!LocationId::create("a.b ").has_value());
    AR_CHECK(!RackId::create(" a.b").has_value());
}

// ---------------------------------------------------------------------------
// Serial identities
// ---------------------------------------------------------------------------

AR_TEST(contract, the_text_of_a_serial_identity_reads_back_as_the_same_identity) {
    const std::vector<std::string> parts = short_texts("A/b");
    std::vector<std::optional<std::string>> models;
    models.emplace_back(std::nullopt);
    models.emplace_back("M");
    models.emplace_back("/M");
    models.emplace_back("M/");
    std::size_t accepted = 0;
    std::set<std::string> texts;
    for (const std::string& manufacturer_text : parts) {
        const auto manufacturer = ManufacturerIdentity::create(manufacturer_text);
        for (const std::string& serial_text : parts) {
            const auto number = SerialNumber::create(serial_text);
            if (!manufacturer.has_value() || !number.has_value()) {
                continue;
            }
            for (const auto& model_text : models) {
                std::optional<ModelIdentity> model;
                if (model_text.has_value()) {
                    model = ModelIdentity::create(*model_text);
                    AR_REQUIRE_CHECK(model.has_value());
                }
                const auto identity = SerialIdentity::create(*manufacturer, *number, model);
                if (!identity.has_value()) {
                    continue;
                }
                ++accepted;
                const std::string text = identity->to_string();
                AR_CHECK_MSG(texts.insert(text).second, "two identities share the text " + text);
                const auto parsed = SerialIdentity::parse(text);
                const bool same = parsed.has_value() && parsed->manufacturer().name() == manufacturer_text &&
                                  parsed->serial().text() == serial_text &&
                                  parsed->model().has_value() == model.has_value() &&
                                  (!model.has_value() || parsed->model()->text() == *model_text) &&
                                  parsed->to_string() == text;
                AR_CHECK_MSG(same, "does not read back: " + text);
            }
        }
    }
    AR_CHECK(accepted > 1000);
}

AR_TEST(contract, two_physical_identities_never_share_one_key) {
    // The full-width solidus and the blanks fold, so they are part of the alphabet.
    const std::array<std::string, 9> parts = {"A", "A/B", "A/B/C", "B", "B/C", "C", "A \xEF\xBC\x8F" "B", "/A", "/ /B"};
    std::map<std::string, std::pair<std::string, std::string>> owners;
    for (const std::string& manufacturer_text : parts) {
        for (const std::string& serial_text : parts) {
            const SerialIdentity identity = serial(manufacturer_text, serial_text);
            const std::pair<std::string, std::string> halves(identity.manufacturer().comparison_key(),
                                                             identity.serial().comparison_key());
            const auto [position, inserted] = owners.emplace(identity.canonical_key(), halves);
            AR_CHECK_MSG(inserted || position->second == halves,
                         identity.to_string() + " shares its key with " + position->second.first + " and " +
                             position->second.second);
        }
    }
    auto context = detached_registry();
    AR_REQUIRE_OK(first, context.registry->register_asset(
                             context.session, context.session.advance(),
                             make_request("key-one", AssetClass::Server, "Acme/East", "7")));
    AR_REQUIRE_OK(second, context.registry->register_asset(
                              context.session, context.session.advance(),
                              make_request("key-two", AssetClass::Server, "Acme", "East/7")));
    const Snapshot snapshot = context.registry->snapshot();
    AR_CHECK(snapshot.size() == 2);
}

AR_TEST(contract, keys_without_a_separator_in_the_manufacturer_stay_as_released) {
    AR_CHECK(serial("Acme  Compute", "SN 1/2", "R2").canonical_key() == "acme compute/sn 1/2");
    AR_CHECK(serial("\xEF\xBC\xA1" "cme", "/x").canonical_key() == "acme//x");
}

AR_TEST(contract, the_longest_serial_identity_reads_back) {
    const std::string longest = repeat("\xC3\xBC", 64);
    const SerialIdentity identity = serial(longest, longest, longest);
    const auto parsed = SerialIdentity::parse(identity.to_string());
    AR_REQUIRE_PRESENT(value, parsed);
    AR_CHECK(value.to_string() == identity.to_string());
    AR_CHECK(!SerialIdentity::parse(identity.to_string() + "x").has_value());
}

AR_TEST(contract, spellings_the_released_version_stored_stay_readable) {
    const auto trailing = restored<SerialIdentity>("Acme/", "SN\t1/", std::string("R\n2"));
    AR_REQUIRE_PRESENT(value, trailing);
    AR_CHECK(value.manufacturer().name() == "Acme/");
    AR_CHECK(value.serial().text() == "SN\t1/");
    AR_CHECK(value.model()->text() == "R\n2");
    AR_CHECK(!value.canonical_key().empty());
    // Equal to what create() builds wherever create() accepts the parts.
    const auto plain = restored<SerialIdentity>("Acme", "SN-1", std::nullopt);
    AR_REQUIRE_PRESENT(same, plain);
    AR_CHECK(same == serial("Acme", "SN-1") && same.to_string() == "Acme//SN-1" && !same.model().has_value());
    // Damage is still damage.
    AR_CHECK(!restored<SerialIdentity>("", "1", std::nullopt).has_value());
    AR_CHECK(!restored<SerialIdentity>("A", "", std::nullopt).has_value());
    AR_CHECK(!restored<SerialIdentity>("A", "1", std::string()).has_value());
    AR_CHECK(!restored<SerialIdentity>("A//B", "1", std::nullopt).has_value());
    AR_CHECK(!restored<SerialIdentity>("A", "1\n", std::nullopt).has_value());
    AR_CHECK(!restored<SerialIdentity>("A", "\xFF", std::nullopt).has_value());
    AR_CHECK(!restored<SerialIdentity>("  ", "1", std::nullopt).has_value());
    AR_CHECK(!restored<SerialIdentity>("A", repeat("x", 65), std::nullopt).has_value());

    AssetRecord record;
    record.id = asset_id_for("released");
    record.asset_class = AssetClass::Server;
    record.generation = AssetGeneration(1);
    record.revision = AssetRevision(1);
    record.last_sequence = TransactionSequence(1);
    record.serial_identity = value;
    record.metadata.display_name = "first\tsecond";
    AR_CHECK(!validate_asset_record(record, default_limits()).has_value());
}

// ---------------------------------------------------------------------------
// Timestamps
// ---------------------------------------------------------------------------

AR_TEST(contract, instants_outside_the_representable_range_are_refused) {
    AR_CHECK(!Timestamp::parse_rfc3339("9999-12-31T23:59:59Z").has_value());
    AR_CHECK(!Timestamp::parse_rfc3339("0000-01-01T00:00:00Z").has_value());
    for (unsigned year = 0; year <= 9999; ++year) {
        const bool inside = year >= 1678 && year <= 2262;
        const auto parsed = Timestamp::parse_rfc3339(date_text(year, 1, 1) + "T00:00:00Z");
        AR_CHECK_MSG(parsed.has_value() == inside, "year " + std::to_string(year));
    }
    const auto lowest = Timestamp::parse_rfc3339("1677-09-21T00:12:43.145224192Z");
    AR_REQUIRE_PRESENT(low, lowest);
    AR_CHECK(low.unix_nanos() == Timestamp::kMinUnixNanos);
    AR_CHECK(low.to_rfc3339() == "1677-09-21T00:12:43.145224192Z");
    AR_CHECK(!Timestamp::parse_rfc3339("1677-09-21T00:12:43.145224191Z").has_value());
    AR_CHECK(!Timestamp::parse_rfc3339("1677-09-21T00:12:43Z").has_value());
    AR_CHECK(Timestamp::parse_rfc3339("1677-09-21T00:12:44Z").has_value());
    const auto highest = Timestamp::parse_rfc3339("2262-04-11T23:47:16.854775806Z");
    AR_REQUIRE_PRESENT(high, highest);
    AR_CHECK(high.unix_nanos() == Timestamp::kMaxUnixNanos);
    AR_CHECK(!Timestamp::parse_rfc3339("2262-04-11T23:47:16.854775807Z").has_value());
    AR_CHECK(!Timestamp::parse_rfc3339("2262-04-11T23:47:17Z").has_value());
}

AR_TEST(contract, a_whole_second_has_one_spelling) {
    AR_CHECK(Timestamp::parse_rfc3339("2026-01-02T03:04:05Z").has_value());
    AR_CHECK(!Timestamp::parse_rfc3339("2026-01-02T03:04:05.000000000Z").has_value());
    AR_CHECK(Timestamp::parse_rfc3339("2026-01-02T03:04:05.000000001Z").has_value());
}

AR_TEST(contract, every_day_of_the_range_has_its_own_text_and_reads_back) {
    static constexpr std::array<unsigned, 12> kDays = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    // 1678-01-01 is 106650 days before the epoch.
    std::int64_t day_number = -106650;
    for (unsigned year = 1678; year <= 2261; ++year) {
        const bool leap = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
        for (unsigned month = 1; month <= 12; ++month) {
            const unsigned length = kDays[month - 1] + (month == 2 && leap ? 1U : 0U);
            for (unsigned day = 1; day <= length; ++day) {
                const std::string text = date_text(year, month, day) + "T23:59:59Z";
                const auto parsed = Timestamp::parse_rfc3339(text);
                const std::int64_t expected = (day_number * 86400 + 86399) * kSecond;
                AR_REQUIRE_CHECK(parsed.has_value() && parsed->unix_nanos() == expected);
                AR_REQUIRE_CHECK(Timestamp(expected).to_rfc3339() == text);
                ++day_number;
            }
            AR_CHECK(!Timestamp::parse_rfc3339(date_text(year, month, length + 1) + "T00:00:00Z").has_value());
        }
    }
    AR_CHECK(Timestamp(0).to_rfc3339() == "1970-01-01T00:00:00Z");
    AR_CHECK(Timestamp(-1).to_rfc3339() == "1969-12-31T23:59:59.999999999Z");
    SeededRandom random(217);
    for (int round = 0; round < 20000; ++round) {
        const Timestamp instant(static_cast<std::int64_t>(random.next() >> 1U) * (random.coin() ? 1 : -1));
        const auto created = Timestamp::create(instant.unix_nanos());
        AR_REQUIRE_CHECK(created.has_value());
        const auto parsed = Timestamp::parse_rfc3339(instant.to_rfc3339());
        AR_REQUIRE_CHECK(parsed.has_value() && *parsed == instant);
    }
}

AR_TEST(contract, a_present_but_empty_part_is_refused) {
    const ManufacturerIdentity manufacturer = ManufacturerIdentity::create("Acme").value();
    const SerialNumber number = SerialNumber::create("P-1").value();
    AR_CHECK(!SerialIdentity::create(manufacturer, number, ModelIdentity{}).has_value());
    AssetRecord sound;
    sound.id = asset_id_for("parts");
    sound.asset_class = AssetClass::Server;
    sound.generation = AssetGeneration(1);
    sound.revision = AssetRevision(1);
    sound.last_sequence = TransactionSequence(1);
    sound.serial_identity = serial("Acme", "P-1");
    sound.metadata.display_name = "parts";
    ProvenanceStep step;
    step.sequence = TransactionSequence(1);
    step.revision = AssetRevision(1);
    step.recorded_at = Timestamp(Timestamp::kMaxUnixNanos);
    sound.provenance.push_back(step);
    AR_CHECK(!validate_asset_record(sound, default_limits()).has_value());
    AssetRecord record = sound;
    record.metadata.owner = OwnerId{};
    AR_CHECK(validate_asset_record(record, default_limits()).has_value());
    record = sound;
    record.metadata.site = LocationId{};
    AR_CHECK(validate_asset_record(record, default_limits()).has_value());
    // One nanosecond above the range create() and parse_rfc3339() accept.
    record = sound;
    record.provenance[0].recorded_at = Timestamp(std::numeric_limits<std::int64_t>::max());
    AR_CHECK(validate_asset_record(record, default_limits()).has_value());
}

// ---------------------------------------------------------------------------
// Enumerations
// ---------------------------------------------------------------------------

AR_TEST(contract, a_value_outside_its_enumeration_never_reaches_the_store) {
    AR_CHECK(is_known(AssetClass::External));
    AR_CHECK(!is_known(static_cast<AssetClass>(24)));
    AR_CHECK(!is_known(static_cast<AssetClass>(0xFFFF)));

    const TempDirectory directory("enum-domain");
    {
        auto context = open_registry(directory.path());
        AssetRegistry& registry = *context.registry;
        WriterSession& session = context.session;
        AR_REQUIRE_OK(first, registry.register_asset(session, session.advance(),
                                                     make_request("enum-one", AssetClass::Server, "Acme", "E-1")));
        AR_REQUIRE_OK(second, registry.register_asset(session, session.advance(),
                                                      make_request("enum-two", AssetClass::Server, "Acme", "E-2")));

        RegisterAssetRequest strange_class = make_request("enum-class", AssetClass::Server, "Acme", "E-3");
        strange_class.asset_class = static_cast<AssetClass>(99);
        AR_CHECK(!registry.register_asset(session, session.advance(), strange_class).has_value());
        RegisterAssetRequest strange_state = make_request("enum-state", AssetClass::Server, "Acme", "E-4");
        strange_state.installation = static_cast<InstallationState>(99);
        AR_CHECK(!registry.register_asset(session, session.advance(), strange_state).has_value());
        AR_CHECK(!registry.reclassify_asset(session, session.advance(), first.id, std::nullopt,
                                            static_cast<AssetClass>(24))
                      .has_value());
        AR_CHECK(!registry.attach_reference(session, session.advance(), first.id, std::nullopt,
                                            Reference::location(location("a.b"), static_cast<ReferenceEvidence>(3)))
                      .has_value());
        AR_CHECK(registry.transition_lifecycle(session, session.advance(), first.id, std::nullopt,
                                               LifecycleState::Decommissioned)
                     .has_value());
        AR_CHECK(!registry.link_replacement(session, session.advance(), second.id, std::nullopt, first.id,
                                            static_cast<ReplacementCause>(8))
                      .has_value());
        AR_CHECK(registry.snapshot().size() == 2);
        AR_CHECK(registry.close().has_value());
    }
    StoreOpenOptions options;
    RecoveryReport report;
    AR_REQUIRE_OK(reopened, AssetRegistry::open(directory.path(), StoreOpenMode::ReadOnly, options, report));
    const Snapshot snapshot = reopened->snapshot();
    AR_CHECK(snapshot.size() == 2);
    // The commits after the refused ones are still there: a generation the decoder refuses would
    // have been given up for an older one.
    AR_CHECK_MSG(report.action == RecoveryAction::None, std::string(to_string(report.action)));
    const auto ended = snapshot.find(asset_id_for("enum-one"));
    AR_CHECK(ended.has_value() && ended->state.lifecycle == LifecycleState::Decommissioned);
}

AR_TEST(contract, a_refused_registration_leaves_a_fresh_store_readable) {
    const TempDirectory directory("fresh-domain");
    {
        auto context = open_registry(directory.path());
        RegisterAssetRequest request = make_request("only", AssetClass::Server, "Acme", "F-1");
        request.asset_class = static_cast<AssetClass>(99);
        auto registered = context.registry->register_asset(context.session, context.session.advance(), request);
        AR_CHECK_MSG(!registered.has_value(), "class 99 registered");
        AR_CHECK(context.registry->close().has_value());
    }
    StoreOpenOptions options;
    RecoveryReport report;
    auto again = AssetRegistry::open(directory.path(), StoreOpenMode::ReadOnly, options, report);
    AR_CHECK_MSG(again.has_value(), again.error().to_string());
}

AR_TEST(contract, a_policy_value_outside_its_domain_is_named) {
    AR_CHECK(!policy_is_refused(default_policy()));
    RegistryPolicy largest;
    largest.serial_collision = SerialCollisionPolicy::AllowReplacementOfTerminal;
    largest.identity_reuse = IdentityReusePolicy::AllowAfterTerminal;
    largest.model_conflict = ModelConflictPolicy::Reject;
    largest.revision_check = RevisionCheckPolicy::RecordOnly;
    AR_CHECK(!policy_is_refused(largest));
    RegistryPolicy policy;
    policy.serial_collision = static_cast<SerialCollisionPolicy>(2);
    AR_CHECK(policy_is_refused(policy));
    policy = RegistryPolicy{};
    policy.identity_reuse = static_cast<IdentityReusePolicy>(2);
    AR_CHECK(policy_is_refused(policy));
    policy = RegistryPolicy{};
    policy.model_conflict = static_cast<ModelConflictPolicy>(2);
    AR_CHECK(policy_is_refused(policy));
    policy = RegistryPolicy{};
    policy.revision_check = static_cast<RevisionCheckPolicy>(2);
    AR_CHECK(policy_is_refused(policy));
}

AR_TEST(contract, the_canonical_policy_text_names_every_field) {
    std::vector<RegistryPolicy> variants(10);
    variants[1].serial_collision = SerialCollisionPolicy::AllowReplacementOfTerminal;
    variants[2].identity_reuse = IdentityReusePolicy::AllowAfterTerminal;
    variants[3].model_conflict = ModelConflictPolicy::Reject;
    variants[4].revision_check = RevisionCheckPolicy::RecordOnly;
    variants[5].consistency.require_installed_for_active = false;
    variants[6].consistency.require_installed_for_maintenance = false;
    variants[7].consistency.require_staged_for_provisioned = false;
    variants[8].consistency.require_terminal_for_superseded = false;
    variants[9].require_terminal_before_supersede = false;
    std::set<std::string> texts;
    for (std::size_t index = 0; index < variants.size(); ++index) {
        AR_CHECK(texts.insert(variants[index].to_canonical_string()).second);
        AR_CHECK((variants[index] == variants[0]) == (index == 0));
    }
}

AR_TEST(contract, every_token_reads_back_and_no_other_spelling_does) {
    std::vector<std::string> tokens;
    const auto add = [&tokens](std::string_view token) { tokens.emplace_back(token); };
    for (std::uint16_t raw = 0; raw <= 23; ++raw) {
        const auto value = static_cast<AssetClass>(raw);
        add(to_string(value));
        AR_CHECK(asset_class_from_token(to_string(value)) == value);
        AR_CHECK(raw == 0 || known_asset_classes()[raw - 1U] == value);
    }
    for (std::uint8_t raw = 0; raw <= 14; ++raw) {
        const auto value = static_cast<ProvenanceAction>(raw);
        add(to_string(value));
        AR_CHECK(provenance_action_from_token(to_string(value)) == value);
    }
    for (std::uint8_t raw = 0; raw <= 7; ++raw) {
        const auto value = static_cast<ReplacementCause>(raw);
        add(to_string(value));
        AR_CHECK(replacement_cause_from_token(to_string(value)) == value);
    }
    for (std::uint8_t raw = 0; raw <= 3; ++raw) {
        const auto value = static_cast<ProvenanceOrigin>(raw);
        add(to_string(value));
        AR_CHECK(provenance_origin_from_token(to_string(value)) == value);
    }
    for (std::uint8_t raw = 0; raw <= 2; ++raw) {
        AR_CHECK(reference_evidence_from_token(to_string(static_cast<ReferenceEvidence>(raw))) ==
                 static_cast<ReferenceEvidence>(raw));
        AR_CHECK(asset_id_mode_from_token(to_string(static_cast<AssetIdMode>(raw))) == static_cast<AssetIdMode>(raw));
        add(to_string(static_cast<ReferenceEvidence>(raw)));
        add(to_string(static_cast<AssetIdMode>(raw)));
    }
    for (const std::string& token : tokens) {
        std::vector<std::string> others = {token + " ", " " + token, token + std::string(1, '\0'), token + "\n"};
        std::string upper = token;
        upper.front() = static_cast<char>(upper.front() - 'a' + 'A');
        others.push_back(upper);
        for (const std::string& other : others) {
            AR_CHECK(!asset_class_from_token(other).has_value());
            AR_CHECK(!provenance_action_from_token(other).has_value());
            AR_CHECK(!provenance_origin_from_token(other).has_value());
            AR_CHECK(!replacement_cause_from_token(other).has_value());
            AR_CHECK(!reference_evidence_from_token(other).has_value());
            AR_CHECK(!asset_id_mode_from_token(other).has_value());
        }
    }
}

AR_TEST(contract, every_error_code_has_one_name) {
    std::set<std::string_view> names;
    for (std::uint16_t raw = 0; raw <= 65; ++raw) {
        const auto code = static_cast<ErrorCode>(raw);
        const std::string_view name = error_code_name(code);
        AR_CHECK(names.insert(name).second);
        AR_CHECK(name != "unknown_error_code");
        AR_CHECK(error_code_from_name(name) == code);
        const int categories = (is_staleness_error(code) ? 1 : 0) + (is_input_error(code) ? 1 : 0) +
                               (is_storage_error(code) ? 1 : 0);
        AR_CHECK(categories <= 1);
        AR_CHECK(is_storage_error(code) == (name.rfind("store_", 0) == 0));
    }
    AR_CHECK(error_code_name(static_cast<ErrorCode>(66)) == "unknown_error_code");
    AR_CHECK(!error_code_from_name("unknown_error_code").has_value());
}

// ---------------------------------------------------------------------------
// Identities
// ---------------------------------------------------------------------------

AR_TEST(contract, a_generated_writer_identity_is_valid_and_unique_or_empty) {
    const std::array<std::string, 9> prefixes = {
        "", "cli", "bad prefix", "line\nbreak", "-dash", "\xC3\xBC", repeat("p", 95), repeat("p", 96), repeat("p", 200)};
    for (const std::string& prefix : prefixes) {
        const WriterId one = WriterId::generate(prefix);
        const WriterId two = WriterId::generate(prefix);
        const auto accepted = WriterId::create(one.text());
        AR_CHECK_MSG(one.empty() || accepted.has_value(), "not writer text: " + one.text());
        AR_CHECK_MSG(one.empty() || one != two, "generated twice: " + one.text());
    }
    AR_CHECK(WriterId::generate("").text().rfind("writer-", 0) == 0);
    AR_CHECK(WriterId::generate("cli").text().size() == 36);
    AR_CHECK(WriterId::generate(repeat("p", 95)).text().size() == 128);
}

AR_TEST(contract, a_store_written_by_a_generated_writer_opens_again) {
    const TempDirectory directory("generated-writer");
    {
        auto context = open_registry(directory.path());
        auto session = context.registry->open_writer(WriterId::generate("bad prefix"));
        if (session) {
            auto registered = context.registry->register_asset(
                session.value(), session.value().advance(), make_request("gen", AssetClass::Server, "Acme", "G-1"));
            AR_CHECK(registered.has_value());
        } else {
            AR_CHECK(session.error().code() == ErrorCode::MalformedWriterId);
        }
        AR_CHECK(context.registry->close().has_value());
    }
    StoreOpenOptions options;
    RecoveryReport report;
    AR_REQUIRE_OK(reopened, AssetRegistry::open(directory.path(), StoreOpenMode::ReadOnly, options, report));
}

AR_TEST(contract, asset_identities_accept_one_spelling_only) {
    SeededRandom random(2170);
    for (int round = 0; round < 2000; ++round) {
        AssetId::bytes_type bytes{};
        for (std::uint8_t& byte : bytes) {
            byte = static_cast<std::uint8_t>(random.below(256));
        }
        const AssetId identifier = AssetId::from_bytes(bytes);
        const std::string text = identifier.to_string();
        const auto parsed = AssetId::parse(text);
        AR_REQUIRE_CHECK(parsed.has_value() && *parsed == identifier);
        // Any single changed character is another identity or none, never the same one.
        std::string changed = text;
        const std::size_t position = static_cast<std::size_t>(random.below(changed.size()));
        const char replacement = static_cast<char>(random.below(256));
        changed[position] = replacement;
        const auto other = AssetId::parse(changed);
        AR_CHECK(!other.has_value() || other->to_string() == changed);
        std::swap(changed[7], changed[8]);
        AR_CHECK(!AssetId::parse(changed).has_value() || changed == text);
    }
    AR_CHECK(AssetId::parse("00000000-0000-0000-0000-000000000000").value().is_nil());
    AR_CHECK(!AssetId::parse("0000000-00000-0000-0000-000000000000").has_value());
    AR_CHECK(!AssetId::parse("------------------------------------").has_value());
}

AR_TEST(contract, identities_generated_by_many_threads_are_distinct) {
    constexpr std::size_t kThreads = 8;
    constexpr std::size_t kEach = 2000;
    std::array<std::vector<AssetId>, kThreads> produced;
    std::vector<std::thread> threads;
    for (std::size_t index = 0; index < kThreads; ++index) {
        threads.emplace_back([&produced, index] {
            for (std::size_t count = 0; count < kEach; ++count) {
                const auto generated = AssetId::generate();
                if (generated.has_value()) {
                    produced[index].push_back(generated.value());
                }
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    std::set<AssetId> distinct;
    for (const std::vector<AssetId>& list : produced) {
        for (const AssetId& identifier : list) {
            distinct.insert(identifier);
            AR_CHECK((identifier.bytes()[6] & 0xF0U) == 0x40U && (identifier.bytes()[8] & 0xC0U) == 0x80U);
        }
    }
    AR_CHECK(distinct.size() == kThreads * kEach);
}

AR_TEST(contract, derived_identities_follow_the_published_vectors) {
    // Digests of every length around the block boundaries, digested once more. The value comes
    // from another implementation of SHA-1.
    std::string digests;
    for (std::size_t length = 0; length < 300; ++length) {
        std::string message;
        for (std::size_t index = 0; index < length; ++index) {
            message.push_back(static_cast<char>(static_cast<unsigned char>((index * 7 + length) & 0xFFU)));
        }
        for (const std::uint8_t byte : internal::sha1(message)) {
            digests.push_back(static_cast<char>(byte));
        }
    }
    std::string text;
    for (const std::uint8_t byte : internal::sha1(digests)) {
        static constexpr char kHex[] = "0123456789abcdef";
        text.push_back(kHex[byte >> 4U]);
        text.push_back(kHex[byte & 0x0FU]);
    }
    AR_CHECK_MSG(text == "dfc942b5ddc5fe6421ccada9be50fa42e873926c", text);
    const auto name_space = AssetId::parse("6ba7b810-9dad-11d1-80b4-00c04fd430c8");
    AR_REQUIRE_PRESENT(dns, name_space);
    AR_CHECK(internal::uuid_v5(dns.bytes(), "python.org").to_string() == "886313e1-3b8a-5372-9b90-0c9aee199e5d");
    AR_CHECK(internal::uuid_v5(internal::asset_namespace_uuid(), "server|acme/sn-1").to_string() == "7b461b49-89ff-5f18-a8ca-5e4d72ff3c39");
}

// ---------------------------------------------------------------------------
// References, spans, counters, limits, estimates
// ---------------------------------------------------------------------------

AR_TEST(contract, unit_spans_hold_at_both_ends) {
    for (std::uint32_t low = 0; low <= UnitSpan::kMaxRackUnit + 2; ++low) {
        for (const std::uint32_t high : {low, low + 1, UnitSpan::kMaxRackUnit + 1, UnitSpan::kMaxRackUnit + 2}) {
            const auto span = UnitSpan::create(low, high);
            const bool legal = low >= 1 && low < high && high <= UnitSpan::kMaxRackUnit + 1;
            AR_CHECK(span.has_value() == legal);
            if (span.has_value()) {
                const auto parsed = UnitSpan::parse(span->to_string());
                AR_CHECK(parsed.has_value() && *parsed == *span && !span->empty());
            }
        }
    }
    AR_CHECK(UnitSpan::parse("512").value() == UnitSpan::create(512, 513).value());
    AR_CHECK(!UnitSpan::parse("513").has_value());
    AR_CHECK(!UnitSpan::parse("01-2").has_value());
    AR_CHECK(!UnitSpan::parse("1-02").has_value());
    AR_CHECK(!UnitSpan::parse("1--2").has_value());
    AR_CHECK(!UnitSpan::parse("1-2-3").has_value());
    AR_CHECK(!UnitSpan::parse("1 -2").has_value());
    AR_CHECK(!UnitSpan::parse("4294967297-4294967298").has_value());
    AR_CHECK(!UnitSpan::parse("").has_value());
}

AR_TEST(contract, reference_order_is_by_unsigned_bytes_and_agrees_with_equality) {
    std::vector<Reference> references;
    for (const std::string_view id : {"a", "z", "\xC3\xBC", "\xF0\x9F\x9A\x80", "A", "a/b", "a:b"}) {
        for (const std::string_view kind : {"a", "ab", "a-b"}) {
            references.push_back(Reference::external_object(ExternalObjectReference::create(kind, id).value(),
                                                            ReferenceEvidence::Verified));
        }
    }
    references.push_back(capability_ref("a:b"));
    references.push_back(Reference::location(location("a"), ReferenceEvidence::Stale));
    references.push_back(Reference::rack(rack("a"), ReferenceEvidence::Stale));
    for (const Reference& left : references) {
        for (const Reference& right : references) {
            const bool less = std::lexicographical_compare(
                left.canonical().begin(), left.canonical().end(), right.canonical().begin(), right.canonical().end(),
                [](char one, char two) { return static_cast<unsigned char>(one) < static_cast<unsigned char>(two); });
            AR_CHECK((left < right) == less);
            AR_CHECK((left == right) == (&left == &right));
            AR_CHECK((left == right) == (!(left < right) && !(right < left)));
        }
    }
}

AR_TEST(contract, a_limit_of_zero_is_refused_for_every_bound_the_store_needs) {
    AR_CHECK(!validate_limits(default_limits()).has_value());
    const auto refused = [](auto change) {
        RegistryLimits limits = default_limits();
        change(limits);
        return validate_limits(limits).has_value();
    };
    AR_CHECK(refused([](RegistryLimits& limits) { limits.max_assets = 0; }));
    AR_CHECK(refused([](RegistryLimits& limits) { limits.max_references_per_asset = 0; }));
    AR_CHECK(refused([](RegistryLimits& limits) { limits.max_labels_per_asset = 0; }));
    AR_CHECK(refused([](RegistryLimits& limits) { limits.max_label_value_bytes = 0; }));
    AR_CHECK(refused([](RegistryLimits& limits) { limits.max_provenance_per_asset = 0; }));
    AR_CHECK(refused([](RegistryLimits& limits) { limits.max_generations_per_asset = 0; }));
    AR_CHECK(refused([](RegistryLimits& limits) { limits.max_display_name_bytes = 0; }));
    AR_CHECK(refused([](RegistryLimits& limits) { limits.max_document_bytes = 0; }));
    AR_CHECK(refused([](RegistryLimits& limits) { limits.max_document_bytes = kAbsoluteMaxDocumentBytes + 1; }));
    AR_CHECK(!refused([](RegistryLimits& limits) { limits.max_document_bytes = kAbsoluteMaxDocumentBytes; }));
    AR_CHECK(refused([](RegistryLimits& limits) { limits.max_import_records = 0; }));
    AR_CHECK(refused([](RegistryLimits& limits) { limits.max_export_records = 0; }));
    AR_CHECK(refused([](RegistryLimits& limits) { limits.max_assets = 5'000'001; }));
    AR_CHECK(!refused([](RegistryLimits& limits) { limits.max_assets = 5'000'000; }));
    AR_CHECK(refused([](RegistryLimits& limits) { limits.max_registry_bytes = 0; }));
    AR_CHECK(refused([](RegistryLimits& limits) { limits.max_idempotency_records_per_writer = 0; }));
    AR_CHECK(refused([](RegistryLimits& limits) { limits.max_tracked_writers = 0; }));
    AR_CHECK(refused([](RegistryLimits& limits) { limits.max_retained_generations = 1; }));
    AR_CHECK(!refused([](RegistryLimits& limits) { limits.max_retained_generations = 2; }));
    AR_CHECK(refused([](RegistryLimits& limits) { limits.max_traversal_depth = 0; }));
}

AR_TEST(contract, equal_records_have_equal_estimates) {
    AssetRecord plain;
    plain.metadata.display_name = "compute-1";
    plain.metadata.notes = "a note that does not fit into the string object itself";
    plain.metadata.labels.emplace_back("rack", "row-4");
    AssetRecord grown = plain;
    grown.metadata.display_name.reserve(4096);
    grown.metadata.notes.reserve(4096);
    grown.metadata.labels.front().second.reserve(4096);
    AR_CHECK(plain.metadata == grown.metadata);
    AR_CHECK(plain.estimated_bytes() == grown.estimated_bytes());
    AssetRecord longer = plain;
    longer.metadata.notes += '!';
    AR_CHECK(longer.estimated_bytes() == plain.estimated_bytes() + 1);
}
