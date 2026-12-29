// Copyright 2026 Summon Software Labs
// SPDX-License-Identifier: Apache-2.0
//
// Several processes on one store: what the README promises about the lock, about readers
// beside a writer, about epochs, and about a process that ends anywhere.

#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "run_program.hpp"
#include "test_harness.hpp"
#include "test_support.hpp"

using namespace asset_registry;
using contract::Place;
using contract::Program;
using contract::Ran;
using contract::text;

namespace {

Ran helper(const std::vector<std::string>& arguments) { return contract::run(AR_HELPER_PATH, arguments); }

struct Seen {
    std::uint64_t assets = 0;
    std::uint64_t sequence = 0;
    std::uint64_t epoch = 0;
};

bool open_for_writing(const std::filesystem::path& store, Seen& seen, std::string& problem) {
    RecoveryReport report;
    auto opened = AssetRegistry::open(store, StoreOpenMode::ReadWrite, StoreOpenOptions{}, report);
    if (!opened) {
        problem = opened.error().to_string();
        return false;
    }
    const Snapshot snapshot = opened.value()->snapshot();
    seen = Seen{snapshot.size(), snapshot.published_sequence().value(), snapshot.epoch().value()};
    if (!snapshot.audit_conflicts().clean()) {
        problem = "the audit is not clean";
        return false;
    }
    return opened.value()->close().has_value();
}

}  // namespace

AR_TEST(contract, writers_one_after_the_other_lose_nothing_and_each_has_its_epoch) {
    Place place;
    const std::string store = text(place / "store");
    std::uint64_t epoch = 0;
    for (int round = 0; round < 8; ++round) {
        const std::string prefix = "round-" + std::to_string(round);
        const Ran ran = helper({"register", store, "writer-" + std::to_string(round % 3), prefix, "3"});
        AR_CHECK_MSG(ran.code == 0, ran.told());
        Seen seen;
        std::string problem;
        AR_CHECK_MSG(open_for_writing(place / "store", seen, problem), problem);
        AR_CHECK_MSG(seen.assets == static_cast<std::uint64_t>(3 * (round + 1)), std::to_string(seen.assets));
        AR_CHECK_MSG(seen.epoch >= epoch + 2, "epoch " + std::to_string(seen.epoch) + " after " + std::to_string(epoch));
        epoch = seen.epoch;
    }
}

AR_TEST(contract, while_one_writer_holds_the_store_every_other_is_refused_at_once) {
    Place place;
    const std::string store = text(place / "store");
    Program holder(AR_HELPER_PATH, {"hold", store, "holder", "600000"});
    AR_REQUIRE_CHECK_MSG(holder.said("holding"), holder.errors());
    std::vector<std::unique_ptr<Program>> others;
    for (int index = 0; index < 6; ++index) {
        others.push_back(std::make_unique<Program>(
            AR_HELPER_PATH, std::vector<std::string>{"register", store, "other-" + std::to_string(index), "other", "1"}));
    }
    for (auto& other : others) {
        const int code = other->wait();
        AR_CHECK_MSG(code == 2, std::to_string(code) + other->errors());
    }
    AR_CHECK_MSG(holder.running(), "the others waited for the holder to end");
    holder.kill();
    (void)holder.wait();
    const Ran after = helper({"register", store, "other", "other", "1"});
    AR_CHECK_MSG(after.code == 0, after.told());
}

AR_TEST(contract, what_simultaneous_writers_report_is_what_the_store_holds) {
    Place place;
    const std::string store = text(place / "store");
    AR_REQUIRE_CHECK(helper({"register", store, "seed", "seed", "1"}).code == 0);
    std::uint64_t expected = 1;
    for (int round = 0; round < 4; ++round) {
        std::vector<std::unique_ptr<Program>> writers;
        for (int index = 0; index < 4; ++index) {
            const std::string name = "w" + std::to_string(round) + "-" + std::to_string(index);
            writers.push_back(
                std::make_unique<Program>(AR_HELPER_PATH, std::vector<std::string>{"register", store, name, name, "4"}));
        }
        int served = 0;
        for (auto& writer : writers) {
            const int code = writer->wait();
            AR_CHECK_MSG(code == 0 || code == 2, std::to_string(code) + writer->errors());
            served += code == 0 ? 1 : 0;
        }
        AR_CHECK_MSG(served >= 1, "nobody was served");
        expected += static_cast<std::uint64_t>(4 * served);
    }
    Seen seen;
    std::string problem;
    AR_CHECK_MSG(open_for_writing(place / "store", seen, problem), problem);
    AR_CHECK_MSG(seen.assets == expected, std::to_string(seen.assets) + " of " + std::to_string(expected));
}

AR_TEST(contract, readers_beside_a_writer_see_committed_states_in_order_and_never_a_fault) {
    Place place;
    const std::string store = text(place / "store");
    AR_REQUIRE_CHECK(helper({"register", store, "seed", "seed", "1"}).code == 0);
    // More commits than the store retains, so generations are retired under the readers.
    Program writer(AR_HELPER_PATH, {"register", store, "busy", "busy", "150"});
    std::uint64_t last = 0;
    std::uint64_t looks = 0;
    std::uint64_t faults = 0;
    std::string fault;
    while (writer.running()) {
        ++looks;
        RecoveryReport report;
        auto opened = AssetRegistry::open(place / "store", StoreOpenMode::ReadOnly, StoreOpenOptions{}, report);
        std::string problem;
        if (!opened) {
            problem = opened.error().to_string();
        } else {
            const Snapshot snapshot = opened.value()->snapshot();
            const std::uint64_t sequence = snapshot.published_sequence().value();
            // Every commit of these writers adds one asset.
            if (snapshot.size() != sequence) {
                problem = "sequence " + std::to_string(sequence) + " with " + std::to_string(snapshot.size()) + " assets";
            } else if (sequence < last) {
                problem = "sequence " + std::to_string(sequence) + " after " + std::to_string(last);
            } else if (report.action != RecoveryAction::None || report.content_rolled_back) {
                problem = "a sound store was reported as recovered: " + report.detail;
            }
            last = sequence;
        }
        if (!problem.empty()) {
            ++faults;
            fault = problem;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const int code = writer.wait();
    AR_CHECK_MSG(code == 0, "the readers disturbed the writer: " + writer.errors());
    AR_CHECK_MSG(faults == 0, std::to_string(faults) + " of " + std::to_string(looks) + " looks: " + fault);
    Seen seen;
    std::string problem;
    AR_CHECK_MSG(open_for_writing(place / "store", seen, problem), problem);
    AR_CHECK(seen.assets == 151);
}

AR_TEST(contract, a_writer_killed_at_any_moment_leaves_what_it_had_committed) {
    Place place;
    const std::string store = text(place / "store");
    AR_REQUIRE_CHECK(helper({"register", store, "seed", "seed", "1"}).code == 0);
    asset_test::SeededRandom random(217);
    Seen before;
    std::string problem;
    AR_REQUIRE_CHECK_MSG(open_for_writing(place / "store", before, problem), problem);
#if defined(__SANITIZE_ADDRESS__) || !defined(NDEBUG)
    constexpr int kRounds = 8;
#else
    constexpr int kRounds = 30;
#endif
    for (int round = 0; round < kRounds; ++round) {
        std::uint64_t committed = before.assets;
        {
            Program writer(AR_HELPER_PATH, {"register", store, "victim", "k" + std::to_string(round), "100000"});
            // The kill comes after the first commit another process has seen.
            while (writer.running() && committed == before.assets) {
                RecoveryReport report;
                auto opened = AssetRegistry::open(place / "store", StoreOpenMode::ReadOnly, StoreOpenOptions{}, report);
                if (opened) {
                    committed = opened.value()->snapshot().size();
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            std::this_thread::sleep_for(std::chrono::microseconds(random.below(12000)));
            writer.kill();
            (void)writer.wait();
        }
        Seen after;
        AR_REQUIRE_CHECK_MSG(open_for_writing(place / "store", after, problem),
                             "round " + std::to_string(round) + ": " + problem);
        AR_CHECK_MSG(after.assets >= committed && committed > before.assets,
                     std::to_string(after.assets) + " assets, " + std::to_string(committed) + " had been seen");
        AR_CHECK_MSG(after.assets == after.sequence, "a commit is missing or incomplete");
        AR_CHECK(after.epoch > before.epoch);
        before = after;
    }
}

AR_TEST(contract, a_session_from_before_another_process_wrote_is_fenced) {
    Place place;
    const std::string store = text(place / "store");
    auto first = asset_test::open_registry(place / "store");
    WriterSession old_session = first.session;
    AR_CHECK(first.registry->close().has_value());
    AR_REQUIRE_CHECK(helper({"register", store, "test-writer", "between", "1"}).code == 0);
    auto second = asset_test::open_registry(place / "store");
    AR_CHECK(second.registry->epoch().value() == first.report.epoch.value() + 2);
    auto refused = second.registry->register_asset(old_session, old_session.advance(),
                                                   asset_test::make_request("late", AssetClass::Server, "Acme", "L-1"));
    AR_REQUIRE_ERROR(error, refused, ErrorCode::StaleAuthorityEpoch);
    AR_CHECK(second.registry->snapshot().size() == 1);
    AR_CHECK(second.registry->close().has_value());
}

AR_TEST(contract, test_programs_that_run_together_have_folders_of_their_own) {
    const asset_test::TempDirectory folder("shared-label");
    AR_CHECK_MSG(text(folder.path()).find("-" + contract::process_number() + "-") != std::string::npos,
                 text(folder.path()));
}

#if defined(AR_CLI_PATH)

AR_TEST(contract, a_command_repeated_after_a_crash_is_applied_exactly_once) {
    Place place;
    const std::string store = text(place / "store");
    AR_REQUIRE_CHECK(helper({"register", store, "seed", "seed", "1"}).code == 0);
    std::string id;
    {
        RecoveryReport report;
        auto opened = AssetRegistry::open(place / "store", StoreOpenMode::ReadOnly, StoreOpenOptions{}, report);
        AR_REQUIRE_OK(registry, opened);
        id = registry->snapshot().ids().front().to_string();
    }
    asset_test::SeededRandom random(218);
#if defined(__SANITIZE_ADDRESS__) || !defined(NDEBUG)
    constexpr int kRounds = 6;
#else
    constexpr int kRounds = 20;
#endif
    for (int round = 1; round <= kRounds; ++round) {
        const std::string number = std::to_string(round);
        const std::vector<std::string> command = {"set-metadata", store,    id,  "--name", "name " + number, "--writer",
                                                  "operator",     "--idempotency-key", "change-" + number};
        {
            Program killed(AR_CLI_PATH, command);
            std::this_thread::sleep_for(std::chrono::microseconds(random.below(60000)));
            killed.kill();
            (void)killed.wait();
        }
        const Ran repeated = contract::run(AR_CLI_PATH, command);
        AR_CHECK_MSG(repeated.code == 0, "round " + number + ": " + repeated.told());
        const std::string revision = "revision=" + std::to_string(round + 1);
        AR_CHECK_MSG(repeated.out.find(revision) != std::string::npos, "round " + number + ": " + repeated.told());
    }
}

AR_TEST(contract, verify_beside_a_writer_reports_no_damage) {
    Place place;
    const std::string store = text(place / "store");
    AR_REQUIRE_CHECK(helper({"register", store, "seed", "seed", "1"}).code == 0);
    Program writer(AR_HELPER_PATH, {"register", store, "busy", "busy", "120"});
    while (writer.running()) {
        const Ran ran = contract::run(AR_CLI_PATH, {"verify", store});
        AR_CHECK_MSG(ran.code == 0, ran.told());
    }
    AR_CHECK_MSG(writer.wait() == 0, writer.errors());
}

#endif
