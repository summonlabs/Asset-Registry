// Copyright 2026 Summon Software Labs
// SPDX-License-Identifier: Apache-2.0
//
// Contract of writer sessions: who may mutate, which sequence comes next, what a revoked, copied,
// foreign, or expired session is answered, and what a closed registry answers.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <limits>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "asset_registry/asset_registry.hpp"
#include "test_harness.hpp"
#include "test_support.hpp"

using namespace asset_registry;
using namespace asset_test;

namespace {

[[nodiscard]] MetadataPatch note_patch(const std::string& text) {
    MetadataPatch patch;
    patch.notes = text;
    return patch;
}

[[nodiscard]] MutationEnvelope envelope_at(std::uint64_t sequence, std::optional<std::string> key = std::nullopt) {
    MutationEnvelope envelope;
    envelope.sequence = MutationSequence(sequence);
    envelope.idempotency_key = std::move(key);
    return envelope;
}

[[nodiscard]] AssetId register_named(OpenRegistry& context, const std::string& label) {
    auto registered = context.registry->register_asset(context.session, context.session.advance(),
                                                       make_request(label, AssetClass::Server, "Acme", "SN-" + label));
    AR_CHECK_MSG(registered.has_value(), registered.error().to_string());
    return asset_id_for(label);
}

/// Runs a check on a detached registry and on a durable one.
void on_both(std::string_view label, const std::function<void(OpenRegistry&)>& check) {
    auto detached = detached_registry(default_policy(), default_limits(), "test-writer");
    check(detached);
    TempDirectory directory(label);
    auto durable = open_registry(directory.path());
    check(durable);
    (void)durable.registry->close();
}

template <typename Registry>
[[nodiscard]] std::vector<MutationSequence> sequences_of(const Registry& registry, const WriterId& id,
                                                         std::string_view key, bool& available) {
    available = false;
    if constexpr (requires { registry.recorded_sequences(id, key); }) {
        available = true;
        return registry.recorded_sequences(id, key);
    } else {
        (void)registry;
        (void)id;
        (void)key;
        return {};
    }
}

}  // namespace

AR_TEST(contract, a_session_without_authority_moves_nobodys_sequence) {
    on_both("session-unarmed", [](OpenRegistry& context) {
        const AssetId id = register_named(context, "guarded");
        const TransactionSequence before = context.registry->published_sequence();

        // Knowing a writer's name is not authority over its sequence.
        WriterSession forged = WriterSession::create(context.session.writer());
        auto refused = context.registry->update_metadata(forged, envelope_at(1000, "forged"), id, std::nullopt,
                                                         note_patch("forged"));
        AR_REQUIRE_ERROR(error, refused, ErrorCode::AuthorityRevoked);
        AR_CHECK(context.registry->published_sequence() == before);

        auto owned = context.registry->update_metadata(context.session, context.session.advance(), id, std::nullopt,
                                                       note_patch("owned"));
        AR_CHECK_MSG(owned.has_value(), owned.error().to_string());
    });
}

AR_TEST(contract, a_revoked_session_records_nothing) {
    on_both("session-revoked", [](OpenRegistry& context) {
        const AssetId id = register_named(context, "revoked");
        WriterSession copy = context.session;
        AR_CHECK(context.registry->close_writer(context.session).has_value());
        const TransactionSequence before = context.registry->published_sequence();
        auto refused = context.registry->update_metadata(copy, envelope_at(500, "late"), id, std::nullopt,
                                                         note_patch("late"));
        // The grant was withdrawn; the epoch is still the current one.
        AR_REQUIRE_ERROR(error, refused, ErrorCode::AuthorityRevoked);
        AR_CHECK(context.registry->published_sequence() == before);
        AR_CHECK(context.registry->snapshot().find(id)->metadata.notes.empty());

        auto again = context.registry->open_writer(copy.writer());
        AR_REQUIRE_OK(session, again);
        AR_CHECK(session.next_sequence() == MutationSequence(2));
        // Revoking twice changes nothing for the new grant.
        AR_CHECK(context.registry->close_writer(copy).has_value());
        AR_CHECK(context.registry->update_metadata(session, session.advance(), id, std::nullopt, note_patch("new"))
                     .has_value());
    });
}

AR_TEST(contract, a_token_of_another_registry_is_refused) {
    // Both registries mint the first grant of the same writer name in the same epoch.
    auto first = detached_registry(default_policy(), default_limits(), "twin-writer");
    auto second = detached_registry(default_policy(), default_limits(), "twin-writer");
    auto refused = second.registry->register_asset(first.session, first.session.advance(),
                                                   make_request("foreign", AssetClass::Server, "Acme", "F-1"));
    AR_REQUIRE_ERROR(error, refused, ErrorCode::AuthorityRevoked);
    AR_CHECK(second.registry->snapshot().size() == 0);

    // Nor does it withdraw the grant it resembles.
    AR_CHECK(second.registry->close_writer(first.session).has_value());
    auto accepted = second.registry->register_asset(second.session, second.session.advance(),
                                                    make_request("own", AssetClass::Server, "Acme", "F-2"));
    AR_CHECK_MSG(accepted.has_value(), accepted.error().to_string());
}

AR_TEST(contract, a_token_of_another_store_is_refused) {
    TempDirectory first_directory("session-store-a");
    TempDirectory second_directory("session-store-b");
    auto first = open_registry(first_directory.path());
    auto second = open_registry(second_directory.path());
    auto refused = second.registry->register_asset(first.session, first.session.advance(),
                                                   make_request("foreign", AssetClass::Server, "Acme", "F-1"));
    AR_CHECK(!refused.has_value());
    AR_CHECK(refused.code() == ErrorCode::AuthorityRevoked);
    AR_CHECK(second.registry->snapshot().size() == 0);
    AR_CHECK(second.registry->close_writer(first.session).has_value());
    auto accepted = second.registry->register_asset(second.session, second.session.advance(),
                                                    make_request("own", AssetClass::Server, "Acme", "F-2"));
    AR_CHECK_MSG(accepted.has_value(), accepted.error().to_string());
    (void)first.registry->close();
    (void)second.registry->close();
}

AR_TEST(contract, a_second_session_of_a_writer_continues_its_sequence) {
    on_both("session-second", [](OpenRegistry& context) {
        const AssetId id = register_named(context, "continued");
        for (int round = 0; round < 3; ++round) {
            AR_CHECK(context.registry
                         ->update_metadata(context.session, context.session.advance(), id, std::nullopt,
                                           note_patch("round " + std::to_string(round)))
                         .has_value());
        }
        auto opened = context.registry->open_writer(context.session.writer());
        AR_REQUIRE_OK(second, opened);
        AR_CHECK_MSG(second.next_sequence() == MutationSequence(5), second.next_sequence().to_string());
        auto applied = context.registry->update_metadata(second, second.advance(), id, std::nullopt,
                                                         note_patch("second session"));
        AR_CHECK_MSG(applied.has_value(), applied.error().to_string());
    });
}

AR_TEST(contract, an_expired_grant_of_a_store_is_named_expired) {
    TempDirectory directory("session-expired");
    auto context = open_registry(directory.path());
    AuthorityOptions options;
    options.ttl_nanos = 1;
    auto opened = context.registry->open_writer(writer("short-lived"), options);
    AR_REQUIRE_OK(session, opened);
    while (SystemClock{}.now().unix_nanos() <= session.token().expires_at()->unix_nanos()) {
        std::this_thread::yield();
    }
    auto refused = context.registry->register_asset(session, session.advance(),
                                                    make_request("expired", AssetClass::Server, "Acme", "E-1"));
    AR_REQUIRE_ERROR(error, refused, ErrorCode::AuthorityExpired);
    AR_CHECK(context.registry->published_sequence().is_zero());
    (void)context.registry->close();
}

AR_TEST(contract, a_lifetime_beyond_the_clock_range_is_refused) {
    auto context = detached_registry();
    AuthorityOptions options;
    options.ttl_nanos = std::numeric_limits<std::int64_t>::max();
    auto refused = context.registry->open_writer(writer("eternal"), options);
    AR_REQUIRE_ERROR(error, refused, ErrorCode::InvalidInput);

    // The longest lifetime that ends inside the range is granted and is live.
    options.ttl_nanos = Timestamp::kMaxUnixNanos - SystemClock{}.now().unix_nanos() - 3'600'000'000'000LL;
    auto granted = context.registry->open_writer(writer("long-lived"), options);
    AR_REQUIRE_OK(session, granted);
    AR_CHECK(context.registry
                 ->register_asset(session, session.advance(), make_request("long", AssetClass::Server, "Acme", "L-1"))
                 .has_value());
}

AR_TEST(contract, the_name_of_the_registry_itself_is_no_writer) {
    auto context = detached_registry();
    auto refused = context.registry->open_writer(writer("system"));
    AR_REQUIRE_ERROR(error, refused, ErrorCode::MalformedWriterId);
}

AR_TEST(contract, a_session_that_was_closed_publishes_nothing_afterwards) {
    // A large batch keeps one mutation in progress while another thread withdraws the grant.
    constexpr std::size_t kRecords = 1200;
    std::vector<ImportedAsset> batch(kRecords);
    for (std::size_t index = 0; index < kRecords; ++index) {
        const std::string label = "batch-" + std::to_string(index);
        batch[index].id = asset_id_for(label);
        batch[index].asset_class = AssetClass::Server;
        batch[index].serial_identity = serial("Acme", label);
        batch[index].metadata.display_name = label;
        batch[index].state.lifecycle = LifecycleState::Planned;
    }
    for (int round = 0; round < 3; ++round) {
        TempDirectory directory("session-in-flight");
        auto context = open_registry(directory.path());
        WriterSession copy = context.session;
        std::atomic_bool started{false};
        std::thread mutation([&] {
            WriterSession session = context.session;
            started.store(true);
            (void)context.registry->import_assets(session, session.advance(), batch, ImportOptions{});
        });
        while (!started.load()) {
            std::this_thread::yield();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(15 * (round + 1)));
        AR_CHECK(context.registry->close_writer(copy).has_value());
        const TransactionSequence at_close = context.registry->published_sequence();
        mutation.join();
        AR_CHECK(context.registry->published_sequence() == at_close);
        (void)context.registry->close();
    }
}

AR_TEST(contract, a_closed_registry_answers_every_command_with_closed) {
    on_both("session-closed", [](OpenRegistry& context) {
        AssetRegistry& registry = *context.registry;
        WriterSession& session = context.session;
        const AssetId id = register_named(context, "closed");
        const Snapshot before = registry.snapshot();
        AR_CHECK(registry.close().has_value());
        AR_CHECK(registry.close().has_value());
        AR_CHECK(!registry.is_open());

        // Also when the arguments are wrong as well: nothing is examined for a closed registry.
        AR_CHECK(registry.register_asset(session, session.advance(), RegisterAssetRequest{}).code() ==
                 ErrorCode::RegistryClosed);
        AR_CHECK(registry.reclassify_asset(session, session.advance(), id, std::nullopt, AssetClass::Unknown).code() ==
                 ErrorCode::RegistryClosed);
        AR_CHECK(registry.update_serial_identity(session, session.advance(), id, std::nullopt, SerialIdentity{})
                     .code() == ErrorCode::RegistryClosed);
        AR_CHECK(registry.link_replacement(session, session.advance(), id, std::nullopt, id, ReplacementCause::Failure)
                     .code() == ErrorCode::RegistryClosed);
        AR_CHECK(registry.reuse_identity(session, session.advance(), id, std::nullopt, SerialIdentity{},
                                         AssetClass::Unknown)
                     .code() == ErrorCode::RegistryClosed);
        ImportOptions options;
        options.source = std::string(5000, 's');
        AR_CHECK(registry.import_assets(session, session.advance(), {}, options).code() == ErrorCode::RegistryClosed);
        AR_CHECK(registry.transition_lifecycle(session, session.advance(), id, std::nullopt, LifecycleState::Active)
                     .code() == ErrorCode::RegistryClosed);
        AR_CHECK(registry.open_writer(writer("late")).code() == ErrorCode::RegistryClosed);
        AR_CHECK(registry.flush().code() == ErrorCode::RegistryClosed);
        AR_CHECK(registry.snapshot().published_sequence() == before.published_sequence());
        AR_CHECK(before.find(id).has_value());
    });
}

AR_TEST(contract, a_store_closed_below_the_registry_is_reported_closed) {
    TempDirectory directory("session-store-closed");
    auto context = open_registry(directory.path());
    AR_CHECK(context.registry->store()->close().has_value());
    auto refused = context.registry->register_asset(context.session, context.session.advance(),
                                                    make_request("below", AssetClass::Server, "Acme", "B-1"));
    AR_REQUIRE_ERROR(error, refused, ErrorCode::RegistryClosed);
    AR_CHECK(context.registry->snapshot().size() == 0);
}

AR_TEST(contract, copies_of_a_session_apply_each_sequence_once) {
    // Two threads present the same sequences through copies of one session: one of them is applied,
    // the other one is told that the sequence is used up.
    auto context = detached_registry();
    const AssetId id = register_named(context, "copied");
    constexpr std::uint64_t kRounds = 200;
    std::atomic<std::uint64_t> applied{0};
    std::atomic<std::uint64_t> stale{0};
    const auto run = [&](WriterSession session, const std::string& name) {
        for (std::uint64_t round = 0; round < kRounds; ++round) {
            const auto result = context.registry->update_metadata(session, session.advance(), id, std::nullopt,
                                                                  note_patch(name + std::to_string(round)));
            if (result.has_value()) {
                applied.fetch_add(1);
            } else if (result.code() == ErrorCode::StaleMutationSequence) {
                stale.fetch_add(1);
            }
        }
    };
    std::thread other(run, context.session, "other-");
    run(context.session, "main-");
    other.join();
    AR_CHECK(applied.load() == kRounds);
    AR_CHECK(stale.load() == kRounds);
    AR_CHECK(context.registry->snapshot().find(id)->revision == AssetRevision(kRounds + 1));
}

AR_TEST(contract, the_sequences_made_under_a_key_are_known) {
    TempDirectory directory("session-keys");
    AssetId id;
    {
        auto context = open_registry(directory.path());
        id = register_named(context, "keyed");
        AR_CHECK(context.registry
                     ->update_metadata(context.session, context.session.advance("k"), id, std::nullopt,
                                       note_patch("one"))
                     .has_value());
        AR_CHECK(context.registry
                     ->update_metadata(context.session, context.session.advance("other"), id, std::nullopt,
                                       note_patch("two"))
                     .has_value());
        AR_CHECK(!context.registry
                      ->update_metadata(context.session, context.session.advance("k"), id, AssetRevision(1),
                                        note_patch("three"))
                      .has_value());
        (void)context.registry->close();
    }
    auto context = open_registry(directory.path());
    bool available = false;
    const auto sequences = sequences_of(*context.registry, context.session.writer(), "k", available);
    AR_REQUIRE_CHECK(available);
    AR_REQUIRE_CHECK(sequences.size() == 2);
    AR_CHECK(sequences.front() == MutationSequence(2) && sequences.back() == MutationSequence(4));
    AR_CHECK(sequences_of(*context.registry, context.session.writer(), "none", available).empty());
    AR_CHECK(sequences_of(*context.registry, writer("nobody"), "k", available).empty());
    auto replayed = context.registry->update_metadata(context.session, envelope_at(2, "k"), id, std::nullopt,
                                                      note_patch("one"));
    AR_REQUIRE_OK(result, replayed);
    AR_CHECK(result.idempotent_replay);
    (void)context.registry->close();
}
