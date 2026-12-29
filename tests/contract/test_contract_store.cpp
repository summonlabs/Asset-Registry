// Copyright 2026 Summon Software Labs
// SPDX-License-Identifier: Apache-2.0
//
// What README ("Durable store layout", "Recovery, fencing, and retention") and
// persistence.hpp promise about a store.
#include "store_cases.hpp"

#include <atomic>
#include <limits>
#include <thread>

using namespace storecase;

AR_TEST(contract, a_half_written_record_never_costs_the_store) {
    Folder origin("halves");
    AR_REQUIRE_CHECK(fill(origin.path(), 3));
    const std::string meta = bytes_of(origin / "meta");
    const std::string pointer = bytes_of(origin / "CURRENT");
    std::uint64_t epoch = 0;
    for (const std::string& half : {std::string(), meta.substr(0, 1), meta.substr(0, meta.size() / 2),
                                    meta.substr(0, meta.size() - 1), meta + "x"}) {
        put(origin / "meta", half);
        const Opened opened = open(origin.path());
        AR_REQUIRE_CHECK_MSG(opened.registry != nullptr, opened.report.detail);
        AR_CHECK(opened.registry->snapshot().size() == 3);
        AR_CHECK(opened.registry->published_sequence().value() == 3);
        AR_CHECK(!opened.report.content_rolled_back);
        AR_CHECK(opened.report.store_modified);
        AR_CHECK(opened.report.epoch.value() > 1);
        AR_CHECK(opened.registry->close().has_value());
        const Opened again = open(origin.path());
        AR_REQUIRE_CHECK(again.registry != nullptr);
        AR_CHECK(again.report.action == RecoveryAction::None);
        AR_CHECK(again.report.epoch.value() > opened.report.epoch.value());
        epoch = std::max(epoch, again.report.epoch.value());
        AR_CHECK(again.registry->close().has_value());
    }
    for (const std::string& half : {std::string(), pointer.substr(0, 5), pointer.substr(0, pointer.size() - 1),
                                    pointer + "sequence=1\n"}) {
        put(origin / "CURRENT", half);
        const Opened opened = open(origin.path());
        AR_REQUIRE_CHECK(opened.registry != nullptr);
        AR_CHECK(opened.registry->snapshot().size() == 3);
        AR_CHECK(opened.report.action == RecoveryAction::RolledBackToLastValid);
        AR_CHECK(!opened.report.content_rolled_back);
        AR_CHECK(opened.registry->close().has_value());
        AR_CHECK(bytes_of(origin / "CURRENT") == pointer);
    }
}

AR_TEST(contract, a_reader_beside_a_writer_always_sees_a_committed_state) {
    Folder folder("beside");
    RegistryLimits bounds = default_limits();
    bounds.max_retained_generations = 2;
    AR_REQUIRE_CHECK(fill(folder.path(), 1, bounds));
    StoreOpenOptions options;
    options.limits = bounds;
    std::atomic<bool> done{false};
    std::atomic<std::uint64_t> published{1};
    std::atomic<int> wrong{0};
    std::atomic<std::uint64_t> reads{0};
    std::string failure;
    std::thread reader([&] {
        std::uint64_t last = 0;
        while (!done.load() || reads.load() == 0) {
            const std::uint64_t before = published.load();
            const Opened opened = open(folder.path(), StoreOpenMode::ReadOnly, options);
            if (opened.registry == nullptr) {
                ++wrong;
                failure = opened.report.detail;
            } else {
                const std::uint64_t seen = opened.registry->published_sequence().value();
                if (seen < before || seen < last || opened.registry->snapshot().size() != seen ||
                    opened.report.action != RecoveryAction::None) {
                    ++wrong;
                    failure = "saw " + std::to_string(seen) + " after " + std::to_string(before) + ": " +
                              opened.report.detail;
                }
                last = seen;
            }
            ++reads;
        }
    });
    bool complete = true;
    {
        OpenRegistry context = open_registry(folder.path(), default_policy(), bounds);
        for (int index = 0; index < 60 && complete; ++index) {
            complete = add(context, "beside-" + std::to_string(index));
            if (complete) {
                published = context.registry->published_sequence().value();
            }
        }
        complete = context.registry->close().has_value() && complete;
    }
    done = true;
    reader.join();
    AR_CHECK(complete);
    AR_CHECK_MSG(wrong.load() == 0, failure);
}

AR_TEST(contract, a_commit_stands_when_only_its_bookkeeping_fails) {
    Folder folder("bookkeeping");
    AR_REQUIRE_CHECK(fill(folder.path(), 2));
    {
        OpenRegistry context = open_registry(folder.path());
        {
            // On Windows an open file cannot be replaced; elsewhere this is a plain commit.
            std::ifstream reader(folder / "meta", std::ios::binary);
            AR_CHECK(reader.good());
            AR_CHECK(add(context, "stands"));
        }
        AR_CHECK(context.registry->snapshot().size() == 3);
        AR_CHECK(add(context, "next"));
        AR_CHECK(context.registry->close().has_value());
    }
    StoreOpenOptions options;
    options.deep_verify_chain = true;
    const Opened opened = open(folder.path(), StoreOpenMode::ReadWrite, options);
    AR_REQUIRE_CHECK_MSG(opened.registry != nullptr, opened.report.detail);
    AR_CHECK(opened.report.action == RecoveryAction::None);
    AR_CHECK(opened.registry->snapshot().size() == 4);
}

AR_TEST(contract, the_high_water_mark_follows_the_commits) {
    Folder folder("highwater");
    OpenRegistry context = open_registry(folder.path());
    const WriterId name = writer("test-writer");
    AR_CHECK(!context.registry->store()->writer_high_water(name).has_value());
    for (std::uint64_t count = 1; count <= 3; ++count) {
        AR_REQUIRE_CHECK(add(context, "mark-" + std::to_string(count)));
        AR_REQUIRE_PRESENT(mark, context.registry->store()->writer_high_water(name));
        AR_CHECK(mark.value() == count);
    }
    AR_CHECK(context.registry->close().has_value());
}

AR_TEST(contract, the_ancestry_of_a_compacted_store_verifies_and_shows_damage) {
    Folder folder("ancestry");
    RegistryLimits bounds = default_limits();
    bounds.max_retained_generations = 4;
    StoreOpenOptions options;
    options.limits = bounds;
    options.deep_verify_chain = true;
    AR_REQUIRE_CHECK(fill(folder.path(), 9, bounds));
    for (int round = 0; round < 3; ++round) {
        const Opened opened = open(folder.path(), StoreOpenMode::ReadWrite, options);
        AR_REQUIRE_CHECK_MSG(opened.registry != nullptr, opened.report.detail);
        AR_CHECK(opened.registry->close().has_value());
    }
    const fs::path oldest = folder / generation_name(6);
    AR_REQUIRE_CHECK(fs::exists(oldest) && !fs::exists(folder / generation_name(5)));
    const std::string intact = bytes_of(oldest);
    std::string damaged = intact;
    damaged[damaged.size() / 2] = static_cast<char>(damaged[damaged.size() / 2] ^ 1);
    put(oldest, damaged);
    AR_CHECK(open(folder.path(), StoreOpenMode::ReadWrite, options).refusal.has_value());
    put(oldest, intact);

    // The same for a store that was never compacted, opened a second time.
    Folder small("ancestry_small");
    AR_REQUIRE_CHECK(fill(small.path(), 3, bounds));
    AR_REQUIRE_CHECK(open(small.path(), StoreOpenMode::ReadWrite, options).registry != nullptr);
    put(small / generation_name(1), damaged);
    AR_CHECK(open(small.path(), StoreOpenMode::ReadWrite, options).refusal.has_value());
}

AR_TEST(contract, metadata_that_lags_one_commit_is_no_broken_ancestry) {
    Folder folder("lag");
    std::string lagging;
    {
        OpenRegistry context = open_registry(folder.path());
        AR_REQUIRE_CHECK(add(context, "first") && add(context, "second"));
        lagging = bytes_of(folder / "meta");
        AR_REQUIRE_CHECK(add(context, "third"));
        AR_CHECK(context.registry->close().has_value());
    }
    // What a writer leaves that dies between the pointer and the metadata.
    put(folder / "meta", lagging);
    StoreOpenOptions options;
    options.deep_verify_chain = true;
    const Opened opened = open(folder.path(), StoreOpenMode::ReadWrite, options);
    AR_REQUIRE_CHECK_MSG(opened.registry != nullptr, opened.report.detail);
    AR_CHECK(opened.report.action == RecoveryAction::None);
    AR_CHECK(opened.registry->snapshot().size() == 3);
}

AR_TEST(contract, only_create_if_missing_creates_a_store) {
    Folder folder("modes");
    for (const StoreOpenMode mode : {StoreOpenMode::ReadWrite, StoreOpenMode::ReadOnly}) {
        AR_CHECK(open(folder / "missing", mode).refusal == ErrorCode::StoreNotFound);
        AR_CHECK(!fs::exists(folder / "missing"));
        AR_CHECK(open(folder.path(), mode).refusal == ErrorCode::StoreNotFound);
        AR_CHECK(fs::is_empty(folder.path()));
    }
    AR_REQUIRE_CHECK(open(folder.path(), StoreOpenMode::CreateIfMissing).registry != nullptr);
    AR_CHECK(open(folder.path(), StoreOpenMode::ReadWrite).registry != nullptr);

    // Reading writes nothing, not even an empty folder.
    fs::remove(folder / "generations");
    fs::remove(folder / "tmp");
    fs::remove(folder / "lock");
    const auto before = files_of(folder.path());
    const Opened reader = open(folder.path(), StoreOpenMode::ReadOnly);
    AR_REQUIRE_CHECK_MSG(reader.registry != nullptr, reader.report.detail);
    AR_CHECK(reader.registry->snapshot().size() == 0);
    AR_CHECK(files_of(folder.path()) == before);
    AR_CHECK(!fs::exists(folder / "generations") && !fs::exists(folder / "lock"));
}

AR_TEST(contract, an_initial_writer_that_could_not_be_read_back_is_refused) {
    for (const std::string& name : {std::string("two\nlines"), std::string("with blank"), std::string(400, 'w')}) {
        Folder folder("initial");
        StoreOpenOptions options;
        options.initial_writer = name;
        AR_CHECK(open(folder.path(), StoreOpenMode::CreateIfMissing, options).refusal == ErrorCode::MalformedWriterId);
        AR_CHECK(open(folder.path(), StoreOpenMode::CreateIfMissing).registry != nullptr);
    }
}

AR_TEST(contract, a_policy_that_could_not_be_read_back_is_refused) {
    Folder folder("policy");
    StoreOpenOptions options;
    options.policy.revision_check = static_cast<RevisionCheckPolicy>(7);
    AR_CHECK(open(folder.path(), StoreOpenMode::CreateIfMissing, options).refusal == ErrorCode::InvalidConfiguration);
    AR_CHECK(fs::is_empty(folder.path()));
    AR_REQUIRE_ERROR(refused, AssetRegistry::create_detached(options.policy, default_limits()),
                     ErrorCode::InvalidConfiguration);
}

AR_TEST(contract, an_authority_lifetime_beyond_the_clock_is_refused) {
    Folder folder("lifetime");
    OpenRegistry context = open_registry(folder.path());
    for (const std::int64_t lifetime : {std::numeric_limits<std::int64_t>::max(), std::int64_t{0}, std::int64_t{-1}}) {
        AuthorityOptions options;
        options.ttl_nanos = lifetime;
        AR_REQUIRE_ERROR(refused, context.registry->store()->grant(writer("someone"), options), ErrorCode::InvalidInput);
    }
    AuthorityOptions hour;
    hour.ttl_nanos = 3'600'000'000'000LL;
    AR_REQUIRE_OK(token, context.registry->store()->grant(writer("someone"), hour));
    AR_CHECK(context.registry->store()->is_token_live(token));
}

AR_TEST(contract, a_backlog_of_staging_files_stops_the_commits) {
    Folder folder("backlog");
    RegistryLimits bounds = default_limits();
    bounds.max_orphan_temporaries = 3;
    AR_REQUIRE_CHECK(fill(folder.path(), 1, bounds));
    StoreOpenOptions options;
    options.limits = bounds;
    options.clean_orphan_temporaries = false;
    for (int index = 0; index < 4; ++index) {
        put(folder / "tmp" / ("gen-stage." + std::to_string(index)), "half");
    }
    Opened opened = open(folder.path(), StoreOpenMode::ReadWrite, options);
    AR_REQUIRE_CHECK(opened.registry != nullptr);
    AR_REQUIRE_OK(session, opened.registry->open_writer(writer("backlog")));
    const auto refused = opened.registry->register_asset(session, session.advance(),
                                                         make_request("late", AssetClass::Server, "Acme", "SN-late"));
    AR_REQUIRE_CHECK(!refused);
    AR_CHECK(refused.error().code() == ErrorCode::CapacityExceeded);
    fs::remove(folder / "tmp" / "gen-stage.0");
    AR_CHECK(opened.registry
                 ->register_asset(session, session.advance(), make_request("late", AssetClass::Server, "Acme", "SN-late"))
                 .has_value());
    AR_CHECK(opened.registry->close().has_value());
    // An open that removes them says so.
    options.clean_orphan_temporaries = true;
    opened = open(folder.path(), StoreOpenMode::ReadWrite, options);
    AR_REQUIRE_CHECK(opened.registry != nullptr);
    AR_CHECK(opened.report.action == RecoveryAction::RemovedOrphanTemporaries);
    AR_CHECK(opened.report.store_modified);
    AR_CHECK(fs::is_empty(folder / "tmp"));
}

AR_TEST(contract, a_store_lives_below_a_path_of_every_script) {
    Folder folder("script");
    const fs::path root = folder / fs::path(u8"\u6771\u4eac \u0417\u0430\u043b");
    AR_REQUIRE_CHECK(fill(root, 2));
    const fs::path foreign(u8"\u30e1\u30e2.txt");
    put(root / "generations" / foreign, "a note");
    put(root / "tmp" / foreign, "half a file");
    const Opened opened = open(root);
    AR_REQUIRE_CHECK_MSG(opened.registry != nullptr, opened.report.detail);
    AR_CHECK(opened.registry->snapshot().size() == 2);
    AR_CHECK(open(root).refusal == ErrorCode::StoreLocked);
    AR_CHECK(bytes_of(root / "generations" / foreign) == "a note");
    AR_CHECK(open(root / foreign, StoreOpenMode::ReadOnly).refusal == ErrorCode::StoreNotFound);
}
