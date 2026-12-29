// Copyright 2026 Summon Software Labs
// SPDX-License-Identifier: Apache-2.0
//
// What README and CONTRIBUTING (invariant 3) promise about recovery.
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "crc32.hpp"
#include "store_cases.hpp"

#include <set>

using namespace storecase;

namespace {

void damage(const fs::path& file) {
    std::string bytes = bytes_of(file);
    bytes[bytes.size() / 2] = static_cast<char>(bytes[bytes.size() / 2] ^ 4);
    put(file, bytes);
}

}  // namespace

AR_TEST(contract, an_open_with_smaller_bounds_never_brings_back_an_older_inventory) {
    Folder folder("bounds");
    AR_REQUIRE_CHECK(fill(folder.path(), 6));
    const std::uint64_t oldest = fs::file_size(folder / generation_name(1));
    const std::uint64_t newest = fs::file_size(folder / generation_name(6));
    AR_REQUIRE_CHECK(oldest + 200 < newest);
    const auto before = files_of(folder.path());
    for (const std::uint64_t bound : {oldest + 100, (oldest + newest) / 2}) {
        StoreOpenOptions options;
        options.limits.max_document_bytes = bound;
        for (const StoreOpenMode mode : {StoreOpenMode::ReadOnly, StoreOpenMode::ReadWrite}) {
            const Opened opened = open(folder.path(), mode, options);
            AR_CHECK_MSG(opened.refusal == ErrorCode::StoreIntegrityFailed, opened.report.detail);
        }
    }
    AR_CHECK(files_of(folder.path()) == before);
}

#ifdef _WIN32
AR_TEST(contract, a_generation_that_cannot_be_read_now_is_not_passed_over) {
    Folder folder("unreadable");
    AR_REQUIRE_CHECK(fill(folder.path(), 3));
    const auto before = files_of(folder.path());
    const HANDLE holder = ::CreateFileW((folder / generation_name(3)).c_str(), GENERIC_READ, FILE_SHARE_DELETE, nullptr,
                                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    AR_REQUIRE_CHECK(holder != INVALID_HANDLE_VALUE);
    const Opened refused = open(folder.path());
    ::CloseHandle(holder);
    AR_CHECK_MSG(refused.refusal == ErrorCode::StoreIoError, refused.report.detail);
    AR_CHECK(files_of(folder.path()) == before);
    const Opened opened = open(folder.path());
    AR_REQUIRE_CHECK(opened.registry != nullptr);
    AR_CHECK(opened.registry->snapshot().size() == 3);
}
#endif

AR_TEST(contract, a_generation_of_a_newer_build_is_not_passed_over) {
    Folder folder("newer");
    AR_REQUIRE_CHECK(fill(folder.path(), 3));
    const fs::path file = folder / generation_name(3);
    const std::string original = bytes_of(file);
    AR_REQUIRE_OK(header, internal::decode_generation_header(original));
    for (const bool format : {true, false}) {
        internal::GenerationHeader changed = header;
        (format ? changed.format_version : changed.schema_version) += 1;
        put(file, internal::encode_generation_header(changed) + original.substr(internal::kHeaderBytes));
        const auto before = files_of(folder.path());
        AR_CHECK(open(folder.path()).refusal == ErrorCode::StoreVersionUnsupported);
        AR_CHECK(files_of(folder.path()) == before);
    }
}

AR_TEST(contract, a_generation_under_another_name_is_damaged) {
    Folder folder("renamed");
    AR_REQUIRE_CHECK(fill(folder.path(), 3));
    fs::copy_file(folder / generation_name(1), folder / generation_name(9));
    const Opened opened = open(folder.path());
    AR_REQUIRE_CHECK(opened.registry != nullptr);
    AR_CHECK(opened.registry->published_sequence().value() == 3);
    AR_CHECK(opened.registry->snapshot().size() == 3);
    AR_CHECK(opened.report.action == RecoveryAction::DamagedGenerationQuarantined);
    AR_CHECK(!opened.report.content_rolled_back);
    AR_CHECK(opened.report.affected_files == std::vector<std::string>{generation_name(9).generic_string()});
}

AR_TEST(contract, a_store_that_lost_its_generations_is_refused) {
    Folder folder("lost");
    AR_REQUIRE_CHECK(fill(folder.path(), 3));
    fs::remove_all(folder / "generations");
    for (const StoreOpenMode mode : {StoreOpenMode::ReadOnly, StoreOpenMode::ReadWrite, StoreOpenMode::CreateIfMissing}) {
        AR_CHECK(open(folder.path(), mode).refusal == ErrorCode::StoreRecoveryImpossible);
    }
}

AR_TEST(contract, an_open_without_recovery_repairs_nothing) {
    Folder folder("disabled");
    AR_REQUIRE_CHECK(fill(folder.path(), 3));
    StoreOpenOptions options;
    options.allow_recovery = false;
    const std::string pointer = bytes_of(folder / "CURRENT");
    for (const std::string& unusable : {std::string("nothing"), std::string("asset-registry-current/1\nsequence=8\n")}) {
        put(folder / "CURRENT", unusable);
        const auto before = files_of(folder.path());
        AR_CHECK(open(folder.path(), StoreOpenMode::ReadWrite, options).refusal == ErrorCode::StoreIntegrityFailed);
        AR_CHECK(files_of(folder.path()) == before);
    }
    fs::remove(folder / "CURRENT");
    AR_CHECK(open(folder.path(), StoreOpenMode::ReadWrite, options).refusal == ErrorCode::StoreIntegrityFailed);
    AR_CHECK(!fs::exists(folder / "CURRENT"));
    put(folder / "CURRENT", pointer);
    AR_CHECK(open(folder.path(), StoreOpenMode::ReadWrite, options).registry != nullptr);
}

AR_TEST(contract, a_damaged_generation_stays_for_the_investigation) {
    Folder folder("evidence");
    AR_REQUIRE_CHECK(fill(folder.path(), 3));
    for (int round = 0; round < 2; ++round) {
        const fs::path newest = folder / generation_name(3);
        damage(newest);
        const std::string evidence = bytes_of(newest);
        AR_REQUIRE_CHECK(fill(folder.path(), 1, default_limits(), "again-" + std::to_string(round)));
        bool kept = false;
        for (const auto& [name, bytes] : files_of(folder / "generations")) {
            kept = kept || bytes == evidence;
        }
        AR_CHECK(kept);
        const Opened opened = open(folder.path());
        AR_REQUIRE_CHECK(opened.registry != nullptr);
        AR_CHECK(opened.report.action == RecoveryAction::None);
        AR_CHECK(opened.registry->published_sequence().value() == 3);
    }
}

AR_TEST(contract, a_missing_authoritative_generation_counts_as_rolled_back) {
    Folder folder("missing");
    AR_REQUIRE_CHECK(fill(folder.path(), 3));
    fs::remove(folder / generation_name(3));
    const Opened opened = open(folder.path());
    AR_REQUIRE_CHECK(opened.registry != nullptr);
    AR_CHECK(opened.registry->snapshot().size() == 2);
    AR_CHECK(opened.report.action == RecoveryAction::RolledBackToLastValid);
    AR_CHECK(opened.report.content_rolled_back);
    AR_CHECK(opened.report.previous_sequence.value() == 3);
    AR_CHECK(opened.report.current_sequence.value() == 2);
}

AR_TEST(contract, deep_verification_finds_bit_rot_in_every_retained_generation) {
    Folder folder("rot");
    AR_REQUIRE_CHECK(fill(folder.path(), 5));
    damage(folder / generation_name(2));
    StoreOpenOptions options;
    options.deep_verify_all_generations = true;
    const Opened opened = open(folder.path(), StoreOpenMode::ReadOnly, options);
    AR_REQUIRE_CHECK(opened.registry != nullptr);
    AR_CHECK(opened.registry->snapshot().size() == 5);
    AR_CHECK(opened.report.action == RecoveryAction::DamagedGenerationQuarantined);
    AR_CHECK(opened.report.affected_files == std::vector<std::string>{generation_name(2).generic_string()});
    AR_CHECK(open(folder.path(), StoreOpenMode::ReadOnly).report.action == RecoveryAction::None);
}

AR_TEST(contract, every_open_publishes_a_greater_epoch) {
    Folder folder("epoch");
    std::uint64_t last = 0;
    for (int round = 0; round < 6; ++round) {
        AR_REQUIRE_CHECK(fill(folder.path(), 1, default_limits(), "epoch-" + std::to_string(round)));
        if (round % 2 == 1) {
            fs::remove(folder / "meta");
        }
        const Opened opened = open(folder.path());
        AR_REQUIRE_CHECK(opened.registry != nullptr);
        AR_CHECK(opened.report.epoch.value() > last);
        last = opened.report.epoch.value();
    }
}

AR_TEST(contract, recovery_after_any_damage_ends_at_the_newest_intact_generation) {
    SeededRandom random(20261229);
    Folder origin("random_origin");
    AR_REQUIRE_CHECK(fill(origin.path(), 5));
#if defined(__SANITIZE_ADDRESS__) || !defined(NDEBUG)
    const int rounds = 15;
#else
    const int rounds = 60;
#endif
    for (int round = 0; round < rounds; ++round) {
        Folder folder("random");
        fs::remove(folder.path());
        fs::copy(origin.path(), folder.path(), fs::copy_options::recursive);
        std::set<std::uint64_t> intact = {1, 2, 3, 4, 5};
        std::set<std::uint64_t> damaged;
        for (std::uint64_t hits = random.below(5); hits > 0; --hits) {
            const std::uint64_t sequence = 1 + random.below(5);
            if (intact.erase(sequence) == 0) {
                continue;
            }
            const fs::path file = folder / generation_name(sequence);
            std::string bytes = bytes_of(file);
            switch (random.below(3)) {
                case 0:
                    fs::remove(file);
                    continue;
                case 1:
                    bytes.resize(static_cast<std::size_t>(random.below(bytes.size())));
                    break;
                default: {
                    char& hit = bytes[static_cast<std::size_t>(random.below(bytes.size()))];
                    hit = static_cast<char>(hit ^ (1 << random.below(8)));
                }
            }
            put(file, bytes);
            damaged.insert(sequence);
        }
        switch (random.below(5)) {
            case 0:
                fs::remove(folder / "CURRENT");
                break;
            case 1:
                put(folder / "CURRENT", "asset-registry-current/1\nsequen");
                break;
            case 2:
                fs::remove(folder / "meta");
                break;
            case 3:
                put(folder / "meta", "asset-registry-meta/1\nformat_ver");
                break;
            default:
                break;
        }
        const Opened opened = open(folder.path());
        if (intact.empty()) {
            AR_CHECK_MSG(opened.registry == nullptr, "round " + std::to_string(round));
            continue;
        }
        const std::uint64_t newest = *intact.rbegin();
        AR_REQUIRE_CHECK_MSG(opened.registry != nullptr, "round " + std::to_string(round) + ": " + opened.report.detail);
        AR_CHECK(opened.registry->published_sequence().value() == newest);
        AR_CHECK(opened.registry->snapshot().size() == newest);
        std::vector<std::string> passed_over;
        for (const std::uint64_t sequence : damaged) {
            if (sequence > newest) {
                passed_over.push_back(generation_name(sequence).generic_string());
            }
        }
        AR_CHECK(opened.report.affected_files == passed_over);
        AR_CHECK(opened.registry->close().has_value());
        AR_CHECK(fill(folder.path(), 1, default_limits(), "after"));
        const Opened again = open(folder.path());
        AR_REQUIRE_CHECK(again.registry != nullptr);
        AR_CHECK(again.registry->snapshot().size() == newest + 1);
    }
}
