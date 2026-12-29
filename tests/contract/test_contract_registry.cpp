// Copyright 2026 Summon Software Labs
// SPDX-License-Identifier: Apache-2.0
//
// Contract of the mutation commands: what a refused attempt leaves behind, what a repeated attempt
// is answered, which duplicates and transitions are refused, what provenance records, and that long
// random sequences agree with a plain model, in memory and after every reopening of the store.

#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "asset_registry/asset_registry.hpp"
#include "crc32.hpp"
#include "store_format.hpp"
#include "test_harness.hpp"
#include "test_support.hpp"
#include "uuid.hpp"

using namespace asset_registry;
using namespace asset_test;

namespace {

[[nodiscard]] MutationEnvelope envelope_at(std::uint64_t sequence, std::optional<std::string> key = std::nullopt,
                                           std::string reason = {}) {
    MutationEnvelope envelope;
    envelope.sequence = MutationSequence(sequence);
    envelope.idempotency_key = std::move(key);
    envelope.reason = std::move(reason);
    return envelope;
}

[[nodiscard]] MetadataPatch note_patch(const std::string& text) {
    MetadataPatch patch;
    patch.notes = text;
    return patch;
}

/// Registers a server under a label, with a serial of its own unless one is named.
AssetId add(OpenRegistry& context, const std::string& label, const std::string& number = {}) {
    auto registered = context.registry->register_asset(
        context.session, context.session.advance(),
        make_request(label, AssetClass::Server, "Acme", number.empty() ? "SN-" + label : number));
    AR_CHECK_MSG(registered.has_value(), registered.error().to_string());
    return asset_id_for(label);
}

void retire(OpenRegistry& context, const AssetId& id) {
    auto retired = context.registry->transition_lifecycle(context.session, context.session.advance(), id, std::nullopt,
                                                          LifecycleState::Decommissioned);
    AR_CHECK_MSG(retired.has_value(), retired.error().to_string());
}

/// Closes the registry, opens the store again, and checks that it holds what was published last.
void reopen(OpenRegistry& context, const TempDirectory& directory, const RegistryPolicy& policy = default_policy(),
            const RegistryLimits& bounds = default_limits()) {
    const TransactionSequence published = context.registry->published_sequence();
    const std::uint64_t size = context.registry->snapshot().size();
    (void)context.registry->close();
    context.registry.reset();
    context = open_registry(directory.path(), policy, bounds);
    AR_CHECK_MSG(context.report.action == RecoveryAction::None, context.report.detail);
    AR_CHECK(context.registry->published_sequence() == published);
    AR_CHECK(context.registry->snapshot().size() == size);
}

}  // namespace

// ---------------------------------------------------------------------------
// Attempts, keys, and replays
// ---------------------------------------------------------------------------

AR_TEST(contract, a_conflicting_retry_leaves_the_store_readable) {
    TempDirectory directory("registry-conflict");
    auto context = open_registry(directory.path());
    const RegisterAssetRequest request = make_request("conflict", AssetClass::Server, "Acme", "C-1");
    AR_CHECK(context.registry->register_asset(context.session, context.session.advance("k"), request).has_value());
    const AssetId other = add(context, "other");
    const TransactionSequence before = context.registry->published_sequence();

    // Another key, another request, another kind of mutation, another asset: each is a conflict, and
    // none of them is an attempt of its own.
    AR_CHECK(context.registry->register_asset(context.session, envelope_at(1, "k2"), request).code() ==
             ErrorCode::IdempotencyConflict);
    RegisterAssetRequest changed = request;
    changed.metadata.notes = "changed";
    AR_CHECK(context.registry->register_asset(context.session, envelope_at(1, "k"), changed).code() ==
             ErrorCode::IdempotencyConflict);
    AR_CHECK(context.registry
                 ->update_metadata(context.session, envelope_at(1, "k"), other, std::nullopt, note_patch("x"))
                 .code() == ErrorCode::IdempotencyConflict);
    AR_CHECK(context.registry->register_asset(context.session, envelope_at(1), request).code() ==
             ErrorCode::StaleMutationSequence);
    AR_CHECK(context.registry->published_sequence() == before);

    reopen(context, directory);
    AR_CHECK(context.registry->snapshot().size() == 2);
    auto replayed = context.registry->register_asset(context.session, envelope_at(1, "k"), request);
    AR_REQUIRE_OK(result, replayed);
    AR_CHECK(result.idempotent_replay && result.id == request.id);
    (void)context.registry->close();
}

AR_TEST(contract, an_unreadable_key_leaves_the_store_readable) {
    TempDirectory directory("registry-key");
    auto context = open_registry(directory.path());
    const AssetId id = add(context, "keyed");
    const TransactionSequence before = context.registry->published_sequence();
    AR_CHECK(context.registry
                 ->update_metadata(context.session, envelope_at(2, std::string("\xFF")), id, std::nullopt,
                                   note_patch("x"))
                 .code() == ErrorCode::InvalidInput);
    AR_CHECK(context.registry
                 ->update_metadata(context.session, envelope_at(3, std::string(100000, 'k')), id, std::nullopt,
                                   note_patch("x"))
                 .code() == ErrorCode::InvalidInput);
    AR_CHECK(context.registry
                 ->update_metadata(context.session, envelope_at(0, "zero"), id, std::nullopt, note_patch("x"))
                 .code() == ErrorCode::InvalidInput);
    AR_CHECK(context.registry->published_sequence() == before);
    reopen(context, directory);
    AR_CHECK(context.registry->snapshot().find(id).has_value());
    (void)context.registry->close();
}

AR_TEST(contract, a_rejection_that_names_hostile_text_is_replayed_after_a_restart) {
    TempDirectory directory("registry-hostile");
    auto context = open_registry(directory.path());
    const AssetId id = add(context, "hostile");
    MetadataPatch remove;
    remove.remove_labels = {std::string("bad\xFFkey")};
    MetadataPatch set;
    set.set_labels = {{std::string(5000, 'K'), "value"}};
    auto first = context.registry->update_metadata(context.session, envelope_at(2, "remove"), id, std::nullopt, remove);
    auto second = context.registry->update_metadata(context.session, envelope_at(3, "set"), id, std::nullopt, set);
    AR_CHECK(first.code() == ErrorCode::MalformedLabelKey);
    AR_CHECK(second.code() == ErrorCode::MalformedLabelKey);
    AR_CHECK(second.error().message().size() < 1000);
    reopen(context, directory);
    auto first_again =
        context.registry->update_metadata(context.session, envelope_at(2, "remove"), id, std::nullopt, remove);
    auto second_again = context.registry->update_metadata(context.session, envelope_at(3, "set"), id, std::nullopt, set);
    AR_CHECK(first_again.code() == first.code() && first_again.error().message() == first.error().message());
    AR_CHECK(second_again.code() == second.code() && second_again.error().message() == second.error().message());
    (void)context.registry->close();
}

AR_TEST(contract, two_different_patches_are_never_one_request) {
    auto context = detached_registry();
    const AssetId id = add(context, "patched");
    MetadataPatch labels;
    labels.set_labels = {{"a", "1"}, {"b", "2"}};
    AR_CHECK(context.registry->update_metadata(context.session, envelope_at(2), id, std::nullopt, labels).has_value());

    MetadataPatch set;
    set.set_labels = {{"a", "b"}};
    MetadataPatch remove;
    remove.remove_labels = {"a", "b"};
    AR_CHECK(context.registry->update_metadata(context.session, envelope_at(3, "p"), id, std::nullopt, set).has_value());
    AR_CHECK(context.registry->update_metadata(context.session, envelope_at(3, "p"), id, std::nullopt, remove).code() ==
             ErrorCode::IdempotencyConflict);

    MetadataPatch renamed;
    renamed.display_name = "renamed";
    MetadataPatch renamed_without_notes = renamed;
    renamed_without_notes.notes = "";
    AR_CHECK(
        context.registry->update_metadata(context.session, envelope_at(4, "n"), id, std::nullopt, renamed).has_value());
    AR_CHECK(context.registry
                 ->update_metadata(context.session, envelope_at(4, "n"), id, std::nullopt, renamed_without_notes)
                 .code() == ErrorCode::IdempotencyConflict);

    // The expectation is part of the request as well.
    AR_CHECK(context.registry->update_metadata(context.session, envelope_at(5, "e"), id, AssetRevision(4),
                                               note_patch("expected"))
                 .has_value());
    AR_CHECK(context.registry->update_metadata(context.session, envelope_at(5, "e"), id, AssetRevision(3),
                                               note_patch("expected"))
                 .code() == ErrorCode::IdempotencyConflict);
    auto same = context.registry->update_metadata(context.session, envelope_at(5, "e"), id, AssetRevision(4),
                                                  note_patch("expected"));
    AR_REQUIRE_OK(result, same);
    AR_CHECK(result.idempotent_replay && result.revision == AssetRevision(5));
}

AR_TEST(contract, an_attempt_recorded_by_the_released_version_is_replayed) {
    TempDirectory directory("registry-released");
    auto context = open_registry(directory.path());
    const AssetId id = add(context, "released");
    AR_CHECK(context.registry
                 ->transition_installation(context.session, envelope_at(2, "old"), id, AssetRevision(1),
                                           InstallationState::NotInstalled)
                 .has_value());
    const TransactionSequence sequence = context.registry->published_sequence();
    (void)context.registry->close();
    context.registry.reset();

    // Put the fingerprint in place that version 1.0.0 computed for this request.
    std::string name = std::to_string(sequence.value());
    name = "gen-" + std::string(20 - name.size(), '0') + name + ".dat";
    const std::filesystem::path path = directory.path() / "generations" / name;
    const std::string image = read_text_file(path);
    const auto header = internal::decode_generation_header(image);
    AR_REQUIRE_CHECK(header.has_value());
    internal::DecodeLimits bounds;
    bounds.max_bytes = image.size();
    auto payload = internal::decode_store_payload(
        std::string_view(image).substr(internal::kHeaderBytes, static_cast<std::size_t>(header.value().payload_bytes)),
        bounds);
    AR_REQUIRE_CHECK(payload.has_value());
    AR_REQUIRE_CHECK(payload.value().writers.size() == 1 && payload.value().writers.front().records.size() == 1);
    const auto field = [](const std::string& value) { return std::to_string(value.size()) + ":" + value + ";"; };
    payload.value().writers.front().records.front().fingerprint =
        internal::request_fingerprint("transition_installation", field(id.to_compact_string()) + field("not_installed"));
    const auto encoded = internal::encode_store_payload(payload.value(), default_limits().max_document_bytes);
    AR_REQUIRE_CHECK(encoded.has_value());
    internal::GenerationHeader changed = header.value();
    changed.payload_bytes = encoded.value().size();
    std::string file = internal::encode_generation_header(changed) + encoded.value();
    const std::uint32_t crc = internal::crc32(std::string_view(encoded.value()));
    for (unsigned shift = 32; shift > 0; shift -= 8) {
        file.push_back(static_cast<char>((crc >> (shift - 8U)) & 0xFFU));
    }
    write_text_file(path, file);

    context = open_registry(directory.path());
    AR_CHECK(context.registry->published_sequence() == sequence);
    auto replayed = context.registry->transition_installation(context.session, envelope_at(2, "old"), id,
                                                              AssetRevision(1), InstallationState::NotInstalled);
    AR_REQUIRE_OK(result, replayed);
    AR_CHECK(result.idempotent_replay && result.revision == AssetRevision(2));
    AR_CHECK(context.registry
                 ->transition_installation(context.session, envelope_at(2, "old"), id, AssetRevision(1),
                                           InstallationState::Installed)
                 .code() == ErrorCode::IdempotencyConflict);
    (void)context.registry->close();
}

AR_TEST(contract, an_asset_that_is_already_present_uses_the_sequence_up) {
    TempDirectory directory("registry-present");
    auto context = open_registry(directory.path());
    RegisterAssetRequest request = make_request("derived", AssetClass::Server, "Acme", "D-1");
    request.id_mode = AssetIdMode::DerivedFromSerialIdentity;
    request.id = AssetId{};
    auto first = context.registry->register_asset(context.session, envelope_at(1, "one"), request);
    AR_REQUIRE_OK(created, first);
    auto second = context.registry->register_asset(context.session, envelope_at(2, "two"), request);
    AR_REQUIRE_OK(present, second);
    AR_CHECK(present.already_present);

    AR_CHECK(context.registry
                 ->update_metadata(context.session, envelope_at(2, "two"), created.id, std::nullopt, note_patch("x"))
                 .code() == ErrorCode::IdempotencyConflict);
    AR_CHECK(context.registry
                 ->update_metadata(context.session, envelope_at(3), created.id, std::nullopt, note_patch("later"))
                 .has_value());
    reopen(context, directory);
    auto again = context.registry->register_asset(context.session, envelope_at(2, "two"), request);
    AR_REQUIRE_OK(replayed, again);
    AR_CHECK(replayed.idempotent_replay && replayed.already_present && replayed.derived_identity);
    AR_CHECK(replayed.id == created.id);
    AR_CHECK(replayed.revision == AssetRevision(1));
    auto created_again = context.registry->register_asset(context.session, envelope_at(1, "one"), request);
    AR_REQUIRE_OK(original, created_again);
    AR_CHECK(original.idempotent_replay && !original.already_present && original.id == created.id);
    (void)context.registry->close();
}

AR_TEST(contract, a_refusal_for_capacity_uses_the_sequence_up) {
    RegistryLimits bounds = default_limits();
    bounds.max_registry_bytes = 3000;
    auto context = detached_registry(default_policy(), bounds);
    const AssetId id = add(context, "small");
    auto refused = context.registry->update_metadata(context.session, envelope_at(2, "big"), id, std::nullopt,
                                                     note_patch(std::string(1000, 'n')));
    for (std::uint64_t round = 0; refused.has_value() && round < 10; ++round) {
        MetadataPatch patch;
        patch.set_labels = {{"label" + std::to_string(round), std::string(256, 'v')}};
        refused = context.registry->update_metadata(context.session, envelope_at(3 + round, "big"), id, std::nullopt,
                                                    patch);
    }
    AR_REQUIRE_CHECK(refused.code() == ErrorCode::CapacityExceeded);
    const auto view = context.registry->snapshot().find(id);
    const std::uint64_t used = context.registry->open_writer(context.session.writer()).value().next_sequence().value();
    // The refused attempt is the last one recorded: its sequence belongs to it from now on.
    MetadataPatch small;
    small.display_name = "s";
    AR_CHECK(context.registry->update_metadata(context.session, envelope_at(used - 1), id, std::nullopt, small).code() ==
             ErrorCode::StaleMutationSequence);
    AR_CHECK(context.registry->snapshot().find(id)->revision == view->revision);
    AR_CHECK(view->revision == AssetRevision(used - 2));
}

AR_TEST(contract, exactly_the_newest_attempts_are_remembered) {
    RegistryLimits bounds = default_limits();
    bounds.max_idempotency_records_per_writer = 3;
    TempDirectory directory("registry-window");
    auto context = open_registry(directory.path(), default_policy(), bounds);
    const AssetId id = add(context, "window");
    const auto attempt = [&](std::uint64_t sequence) {
        return context.registry->update_metadata(context.session, envelope_at(sequence, "k" + std::to_string(sequence)),
                                                 id, std::nullopt, note_patch("n" + std::to_string(sequence)));
    };
    for (std::uint64_t sequence = 2; sequence <= 5; ++sequence) {
        AR_CHECK(attempt(sequence).has_value());
    }
    for (int pass = 0; pass < 2; ++pass) {
        for (std::uint64_t sequence = 3; sequence <= 5; ++sequence) {
            auto replayed = attempt(sequence);
            AR_REQUIRE_OK(result, replayed);
            AR_CHECK(result.idempotent_replay && result.revision == AssetRevision(sequence));
        }
        auto pruned = attempt(2);
        AR_REQUIRE_ERROR(error, pruned, ErrorCode::StaleMutationSequence);
        AR_CHECK(error.detail_key() == "retained_from" && error.detail_value() == "3");
        if (pass == 0) {
            reopen(context, directory, default_policy(), bounds);
        }
    }
    (void)context.registry->close();
}

// ---------------------------------------------------------------------------
// Values
// ---------------------------------------------------------------------------

AR_TEST(contract, an_empty_owner_or_site_is_refused_and_costs_no_generation) {
    TempDirectory directory("registry-empty-owner");
    auto context = open_registry(directory.path());
    const AssetId id = add(context, "owned");
    MetadataPatch owner_patch;
    owner_patch.owner = OwnerId{};
    AR_CHECK(context.registry
                 ->update_metadata(context.session, context.session.advance(), id, std::nullopt, owner_patch)
                 .code() == ErrorCode::MalformedOwnerId);
    MetadataPatch site_patch;
    site_patch.site = LocationId{};
    AR_CHECK(context.registry
                 ->update_metadata(context.session, context.session.advance(), id, std::nullopt, site_patch)
                 .code() == ErrorCode::MalformedLocationReference);
    RegisterAssetRequest request = make_request("second", AssetClass::Server, "Acme", "O-2");
    request.metadata.owner = OwnerId{};
    AR_CHECK(context.registry->register_asset(context.session, context.session.advance(), request).code() ==
             ErrorCode::MalformedOwnerId);
    PlacementChange placement;
    placement.location = LocationId{};
    AR_CHECK(context.registry
                 ->set_placement(context.session, context.session.advance(), id, std::nullopt, placement)
                 .code() == ErrorCode::MalformedLocationReference);
    reopen(context, directory);
    AR_CHECK(context.registry->snapshot().size() == 1);
    (void)context.registry->close();
}

AR_TEST(contract, a_value_outside_its_enumeration_is_refused_and_costs_no_generation) {
    TempDirectory directory("registry-enumeration");
    auto context = open_registry(directory.path());
    const AssetId id = add(context, "enumerated");
    const AssetId retired = add(context, "enumerated-old");
    retire(context, retired);
    AR_CHECK(context.registry
                 ->attach_reference(context.session, context.session.advance(), id, std::nullopt,
                                    capability_ref("asi:x", static_cast<ReferenceEvidence>(9)))
                 .code() == ErrorCode::InvalidInput);
    AR_CHECK(context.registry
                 ->link_replacement(context.session, context.session.advance(), id, std::nullopt, retired,
                                    static_cast<ReplacementCause>(99))
                 .code() == ErrorCode::InvalidInput);
    RegisterAssetRequest request = make_request("enumerated-new", AssetClass::Server, "Acme", "E-9");
    request.installation = static_cast<InstallationState>(77);
    AR_CHECK(context.registry->register_asset(context.session, context.session.advance(), request).code() ==
             ErrorCode::InvalidInput);
    reopen(context, directory);
    AR_CHECK(context.registry->snapshot().find(id)->revision == AssetRevision(1));
    (void)context.registry->close();
}

AR_TEST(contract, an_empty_label_value_removes_the_label) {
    auto context = detached_registry();
    const AssetId id = add(context, "labelled");
    MetadataPatch set;
    set.set_labels = {{"tier", "gold"}, {"zone", "a"}};
    AR_CHECK(context.registry->update_metadata(context.session, context.session.advance(), id, std::nullopt, set)
                 .has_value());
    MetadataPatch clear;
    clear.set_labels = {{"tier", ""}};
    AR_CHECK(context.registry->update_metadata(context.session, context.session.advance(), id, std::nullopt, clear)
                 .has_value());
    const auto view = context.registry->snapshot().find(id);
    AR_REQUIRE_CHECK(view.has_value() && view->metadata.labels.size() == 1);
    AR_CHECK(view->metadata.labels.front().first == "zone");
    // Clearing what is not there is refused, as for every other field.
    AR_CHECK(context.registry->update_metadata(context.session, context.session.advance(), id, std::nullopt, clear)
                 .code() == ErrorCode::AssetNotFound);
}

AR_TEST(contract, labels_and_references_are_accepted_up_to_the_bound_exactly) {
    RegistryLimits bounds = default_limits();
    bounds.max_labels_per_asset = 2;
    bounds.max_references_per_asset = 2;
    auto context = detached_registry(default_policy(), bounds);
    const AssetId id = add(context, "bounded");
    const auto label = [&](const std::string& key) {
        MetadataPatch patch;
        patch.set_labels = {{key, "v"}};
        return context.registry->update_metadata(context.session, context.session.advance(), id, std::nullopt, patch)
            .code();
    };
    AR_CHECK(label("a") == ErrorCode::None && label("b") == ErrorCode::None);
    AR_CHECK(label("c") == ErrorCode::CapacityExceeded);
    const auto attach = [&](const std::string& target) {
        return context.registry
            ->attach_reference(context.session, context.session.advance(), id, std::nullopt, capability_ref(target))
            .code();
    };
    AR_CHECK(attach("asi:a") == ErrorCode::None && attach("asi:b") == ErrorCode::None);
    AR_CHECK(attach("asi:c") == ErrorCode::ReferenceCountExceeded);
    PlacementChange placement;
    placement.rack = rack("r1");
    AR_CHECK(context.registry
                 ->set_placement(context.session, context.session.advance(), id, std::nullopt, placement)
                 .code() == ErrorCode::ReferenceCountExceeded);
    const auto view = context.registry->snapshot().find(id);
    AR_CHECK(view->metadata.labels.size() == 2 && view->references.size() == 2);
    AR_CHECK(view->revision == AssetRevision(5));
}

// ---------------------------------------------------------------------------
// Placement and references
// ---------------------------------------------------------------------------

AR_TEST(contract, an_asset_has_one_location_and_one_rack_from_its_registration_on) {
    auto context = detached_registry();
    RegisterAssetRequest request = make_request("placed", AssetClass::Server, "Acme", "P-1");
    request.references = {Reference::location(location("site-a"), ReferenceEvidence::Verified),
                          Reference::location(location("site-b"), ReferenceEvidence::Verified)};
    AR_CHECK(context.registry->register_asset(context.session, context.session.advance(), request).code() ==
             ErrorCode::AliasConflict);
    request.references = {Reference::rack(rack("r1"), ReferenceEvidence::Verified),
                          Reference::rack(rack("r2"), ReferenceEvidence::Verified)};
    AR_CHECK(context.registry->register_asset(context.session, context.session.advance(), request).code() ==
             ErrorCode::AliasConflict);
    request.references = {
        Reference::external_object(ExternalObjectReference::create("dfi-path", "1").value(),
                                   ReferenceEvidence::Verified),
        Reference::external_object(ExternalObjectReference::create("firmware", "1").value(),
                                   ReferenceEvidence::Verified),
        capability_ref("asi:a"), capability_ref("asi:b"),
        Reference::location(location("site-a"), ReferenceEvidence::Verified),
        Reference::rack(rack("r1"), ReferenceEvidence::Verified)};
    AR_CHECK(context.registry->register_asset(context.session, context.session.advance(), request).has_value());
}

AR_TEST(contract, rack_units_do_not_outlive_the_rack_they_count_in) {
    auto context = detached_registry();
    const AssetId id = add(context, "racked");
    PlacementChange place;
    place.rack = rack("r1");
    place.units = UnitSpan::create(1, 3).value();
    AR_CHECK(context.registry->set_placement(context.session, context.session.advance(), id, std::nullopt, place)
                 .has_value());
    PlacementChange move;
    move.clear_rack = true;
    move.units = UnitSpan::create(5, 6).value();
    AR_CHECK(context.registry->set_placement(context.session, context.session.advance(), id, std::nullopt, move)
                 .code() == ErrorCode::InvalidInput);
    AR_CHECK(context.registry->snapshot().find(id)->rack().has_value());
    PlacementChange clear;
    clear.clear_rack = true;
    AR_CHECK(context.registry->set_placement(context.session, context.session.advance(), id, std::nullopt, clear)
                 .has_value());
    AR_CHECK(context.registry->snapshot().find(id)->references.empty());
}

AR_TEST(contract, a_placement_confirmed_with_better_evidence_is_recorded) {
    auto context = detached_registry();
    const AssetId id = add(context, "confirmed");
    PlacementChange place;
    place.location = location("site-a");
    AR_CHECK(context.registry->set_placement(context.session, context.session.advance(), id, std::nullopt, place)
                 .has_value());
    // The same placement with the same evidence changes nothing and is refused as before.
    AR_CHECK(context.registry->set_placement(context.session, context.session.advance(), id, std::nullopt, place)
                 .code() == ErrorCode::InvalidInput);
    place.evidence = ReferenceEvidence::Verified;
    AR_CHECK(context.registry->set_placement(context.session, context.session.advance(), id, std::nullopt, place)
                 .has_value());
    AR_CHECK(context.registry->snapshot().find(id)->location_evidence() == ReferenceEvidence::Verified);
}

// ---------------------------------------------------------------------------
// Policy
// ---------------------------------------------------------------------------

AR_TEST(contract, a_registration_is_judged_by_the_rules_of_the_registry) {
    RegistryPolicy relaxed;
    relaxed.consistency.require_staged_for_provisioned = false;
    RegisterAssetRequest request = make_request("provisioned", AssetClass::Server, "Acme", "R-1");
    request.lifecycle = LifecycleState::Provisioned;
    auto context = detached_registry(relaxed);
    auto accepted = context.registry->register_asset(context.session, context.session.advance(), request);
    AR_CHECK_MSG(accepted.has_value(), accepted.error().to_string());
    auto strict = detached_registry();
    AR_CHECK(strict.registry->register_asset(strict.session, strict.session.advance(), request).code() ==
             ErrorCode::LifecycleInvariantViolation);
}

AR_TEST(contract, only_a_retired_asset_is_marked_superseded) {
    // The policy asks for a terminal state on its own, also when the consistency rule is off.
    RegistryPolicy policy;
    policy.consistency.require_terminal_for_superseded = false;
    auto context = detached_registry(policy);
    const AssetId id = add(context, "superseded");
    const auto supersede = [&] {
        return context.registry
            ->transition_installation(context.session, context.session.advance(), id, std::nullopt,
                                      InstallationState::Superseded)
            .code();
    };
    AR_CHECK(supersede() == ErrorCode::LifecycleInvariantViolation);
    retire(context, id);
    AR_CHECK(supersede() == ErrorCode::None);

    policy.require_terminal_before_supersede = false;
    auto open = detached_registry(policy);
    const AssetId live = add(open, "superseded-live");
    AR_CHECK(open.registry
                 ->transition_installation(open.session, open.session.advance(), live, std::nullopt,
                                           InstallationState::Superseded)
                 .has_value());
}

AR_TEST(contract, record_only_accepts_another_revision_and_records_both) {
    RegistryPolicy policy;
    policy.revision_check = RevisionCheckPolicy::RecordOnly;
    auto context = detached_registry(policy);
    const AssetId id = add(context, "repaired");
    AR_CHECK(context.registry
                 ->update_metadata(context.session, context.session.advance(), id, AssetRevision(7), note_patch("fix"))
                 .has_value());
    const auto view = context.registry->snapshot().find(id);
    AR_REQUIRE_CHECK(view.has_value() && view->revision == AssetRevision(2));
    AR_CHECK(view->provenance->back().change.find("expected_revision=7") != std::string::npos);
    AR_CHECK(view->provenance->back().change.find("observed_revision=1") != std::string::npos);
    AR_CHECK(context.registry
                 ->update_metadata(context.session, context.session.advance(), id, AssetRevision(2), note_patch("next"))
                 .has_value());
    AR_CHECK(context.registry->snapshot().find(id)->provenance->back().change == "notes");
}

AR_TEST(contract, a_model_conflict_is_rejected_for_a_derived_identity_too) {
    RegistryPolicy policy;
    policy.model_conflict = ModelConflictPolicy::Reject;
    for (const bool strict : {true, false}) {
        auto context = detached_registry(strict ? policy : default_policy());
        RegisterAssetRequest request = make_request("model", AssetClass::Server, "Acme", "M-1");
        request.id_mode = AssetIdMode::DerivedFromSerialIdentity;
        request.id = AssetId{};
        request.serial_identity = serial("Acme", "M-1", "R1");
        AR_CHECK(context.registry->register_asset(context.session, context.session.advance(), request).has_value());
        request.serial_identity = serial("Acme", "M-1", "R2");
        const ErrorCode code =
            context.registry->register_asset(context.session, context.session.advance(), request).code();
        AR_CHECK(code == (strict ? ErrorCode::DuplicateSerialIdentity : ErrorCode::None));
    }
}

// ---------------------------------------------------------------------------
// Serial identities, replacement, reuse
// ---------------------------------------------------------------------------

AR_TEST(contract, the_spelling_and_the_model_of_a_serial_identity_can_be_corrected) {
    auto context = detached_registry();
    const AssetId id = add(context, "spelled", "sn-1");
    AR_CHECK(context.registry
                 ->update_serial_identity(context.session, context.session.advance(), id, std::nullopt,
                                          serial("Acme", "sn-1", "R7"))
                 .has_value());
    AR_CHECK(context.registry
                 ->update_serial_identity(context.session, context.session.advance(), id, std::nullopt,
                                          serial("ACME", "SN-1", "R7"))
                 .has_value());
    const auto view = context.registry->snapshot().find(id);
    AR_REQUIRE_CHECK(view.has_value() && view->serial_identity.model().has_value());
    AR_CHECK(view->serial_identity.model()->text() == "R7");
    AR_CHECK(view->serial_identity.serial().text() == "SN-1");
    AR_CHECK(context.registry
                 ->update_serial_identity(context.session, context.session.advance(), id, std::nullopt,
                                          serial("ACME", "SN-1", "R7"))
                 .code() == ErrorCode::InvalidInput);
}

AR_TEST(contract, one_physical_object_has_at_most_one_live_record) {
    RegistryPolicy policy;
    policy.serial_collision = SerialCollisionPolicy::AllowReplacementOfTerminal;
    policy.identity_reuse = IdentityReusePolicy::AllowAfterTerminal;
    // Both orders of the two identities, because an index that names one holder names the first.
    for (const bool swapped : {false, true}) {
        std::string retired_label = "holder-1";
        std::string live_label = "holder-2";
        if ((asset_id_for(live_label) < asset_id_for(retired_label)) != swapped) {
            std::swap(retired_label, live_label);
        }
        auto context = detached_registry(policy);
        const AssetId retired = add(context, retired_label, "SAME");
        retire(context, retired);
        const auto take_over = [&](const std::string& label, const AssetId& predecessor) {
            RegisterAssetRequest request = make_request(label, AssetClass::Server, "Acme", "SAME");
            request.supersedes = predecessor;
            return context.registry->register_asset(context.session, context.session.advance(), request).code();
        };
        AR_CHECK(take_over(live_label, retired) == ErrorCode::None);
        const AssetId live = asset_id_for(live_label);

        AR_CHECK(take_over("holder-3", retired) == ErrorCode::DuplicateSerialIdentity);
        AR_CHECK(context.registry
                     ->reuse_identity(context.session, context.session.advance(), retired, std::nullopt,
                                      serial("Acme", "SAME"), AssetClass::Server)
                     .code() == ErrorCode::DuplicateSerialIdentity);
        AR_CHECK(context.registry->snapshot().size() == 2);

        // Once the replacement is retired as well, it can be replaced in turn.
        retire(context, live);
        AR_CHECK(take_over("holder-3", live) == ErrorCode::None);
        AR_CHECK(context.registry->snapshot().predecessor_of(asset_id_for("holder-3")) == live);
    }
}

AR_TEST(contract, an_identity_is_reused_for_an_object_with_a_long_name) {
    RegistryPolicy policy;
    policy.identity_reuse = IdentityReusePolicy::AllowAfterTerminal;
    RegistryLimits bounds = default_limits();
    bounds.max_display_name_bytes = 20;
    TempDirectory directory("registry-reuse");
    auto context = open_registry(directory.path(), policy, bounds);
    const AssetId id = add(context, "reused");
    retire(context, id);
    auto reused = context.registry->reuse_identity(context.session, context.session.advance(), id, std::nullopt,
                                                   serial("Manufacturer", "SERIAL-\xC3\xA4\xC3\xB6\xC3\xBC"),
                                                   AssetClass::Switch);
    AR_REQUIRE_OK(result, reused);
    AR_CHECK(result.revision == AssetRevision(3));
    reopen(context, directory, policy, bounds);
    const auto view = context.registry->snapshot().find(id);
    AR_REQUIRE_CHECK(view.has_value());
    AR_CHECK(view->metadata.display_name.size() <= 20 && !view->metadata.display_name.empty());
    AR_CHECK(view->generation == AssetGeneration(2) && view->history->size() == 1);
    (void)context.registry->close();
}

// ---------------------------------------------------------------------------
// Provenance
// ---------------------------------------------------------------------------

AR_TEST(contract, the_compaction_step_counts_what_it_replaced) {
    for (std::uint32_t bound = 3; bound <= 7; ++bound) {
        RegistryLimits bounds = default_limits();
        bounds.max_provenance_per_asset = bound;
        auto context = detached_registry(default_policy(), bounds);
        const AssetId id = add(context, "compacted");
        for (std::uint64_t change = 1; change <= 25; ++change) {
            // A writer may give any reason, also one that reads like the registry's own.
            const std::string reason = change == 1 ? "compacted 900 crates into the hall" : "change";
            AR_CHECK(context.registry
                         ->update_metadata(context.session, context.session.advance(std::nullopt, reason), id,
                                           std::nullopt, note_patch("n" + std::to_string(change)))
                         .has_value());
            const auto view = context.registry->snapshot().find(id);
            const std::vector<ProvenanceStep>& steps = *view->provenance;
            const std::uint64_t total = change + 1;
            AR_CHECK(steps.size() == std::min<std::uint64_t>(total, bound));
            AR_CHECK(steps.front().action == ProvenanceAction::Registered);
            AR_CHECK(steps.back().revision == AssetRevision(total));
            if (total > bound) {
                const std::uint64_t replaced = total - (bound - 1U);
                AR_CHECK_MSG(steps[1].reason ==
                                 "compacted " + std::to_string(replaced) + " intermediate provenance steps",
                             steps[1].reason);
                AR_CHECK(steps[1].revision == AssetRevision(replaced + 1));
            }
        }
    }
}

// ---------------------------------------------------------------------------
// The registry against a plain model
// ---------------------------------------------------------------------------

namespace {

struct ModelStep {
    std::uint64_t sequence = 0;
    std::uint64_t revision = 0;
    std::string reason;
};

struct ModelRecord {
    AssetClass asset_class = AssetClass::Server;
    std::string serial;
    std::string name;
    std::string notes;
    std::string owner;
    std::map<std::string, std::string> labels;
    std::map<std::string, ReferenceEvidence> references;
    LifecycleState lifecycle = LifecycleState::Planned;
    InstallationState installation = InstallationState::Unknown;
    std::uint64_t revision = 1;
    std::uint64_t generation = 1;
    std::optional<AssetId> supersedes;
    std::vector<ModelStep> steps;
};

struct Answer {
    ErrorCode code = ErrorCode::None;
    std::string text;
    std::uint64_t revision = 0;
    bool replay = false;
};

/// One request, with what the registry does for it and what the model expects.
struct Request {
    std::function<Answer(AssetRegistry&, WriterSession&, const MutationEnvelope&)> send;
    std::function<Answer()> expect;
};

struct Attempt {
    std::uint64_t sequence = 0;
    std::string key;
    Request request;
    Answer answer;
};

[[nodiscard]] Answer answer_of(const Outcome<MutationResult>& outcome) {
    Answer answer;
    answer.code = outcome.code();
    answer.text = outcome.error().message();
    if (outcome.has_value()) {
        answer.revision = outcome.value().revision.value();
        answer.replay = outcome.value().idempotent_replay;
    }
    return answer;
}

[[nodiscard]] Answer answer_of(const Outcome<RegisterResult>& outcome) {
    Answer answer;
    answer.code = outcome.code();
    answer.text = outcome.error().message();
    if (outcome.has_value()) {
        answer.revision = outcome.value().revision.value();
        answer.replay = outcome.value().idempotent_replay;
    }
    return answer;
}

[[nodiscard]] Answer refusal(ErrorCode code) {
    Answer answer;
    answer.code = code;
    return answer;
}

class Model {
public:
    Model(std::uint64_t seed, std::uint32_t provenance_bound) : random_(seed), bound_(provenance_bound) {
        for (int index = 0; index < 9; ++index) {
            ids_.push_back(asset_id_for("model-" + std::to_string(index)));
        }
    }

    SeededRandom& random() { return random_; }
    [[nodiscard]] std::uint64_t published() const { return published_; }

    /// Every attempt that is recorded, accepted or not, publishes one generation.
    void publish(const Answer& answer, const std::string& reason) {
        ++published_;
        if (answer.code == ErrorCode::None) {
            records_[touched_].steps.push_back(ModelStep{published_, answer.revision, reason});
        }
    }

    [[nodiscard]] Request next() {
        const AssetId id = ids_[static_cast<std::size_t>(random_.below(ids_.size()))];
        const AssetId other = ids_[static_cast<std::size_t>(random_.below(ids_.size()))];
        const RevisionExpectation expected =
            random_.below(3) == 0 ? RevisionExpectation(AssetRevision(1 + random_.below(12))) : std::nullopt;
        switch (random_.below(12)) {
            case 0:
            case 1:
                return registration(id, other);
            case 2:
                return metadata(id, expected);
            case 3:
                return serial_change(id, expected);
            case 4:
                return placement(id, expected);
            case 5:
            case 6:
                return lifecycle(id, expected);
            case 7:
                return installation(id, expected);
            case 8:
                return reference(id, expected);
            case 9:
                return link(id, other, expected);
            case 10:
                return reuse(id, expected);
            default:
                return reclassification(id, expected);
        }
    }

    void compare(const Snapshot& snapshot) const {
        AR_CHECK(snapshot.published_sequence().value() == published_);
        AR_REQUIRE_CHECK(snapshot.size() == records_.size());
        for (const auto& [id, record] : records_) {
            const auto view = snapshot.find(id);
            AR_REQUIRE_CHECK(view.has_value());
            AR_CHECK(view->asset_class == record.asset_class);
            AR_CHECK(view->serial_identity == serial("Acme", record.serial));
            AR_CHECK(view->metadata.display_name == record.name);
            AR_CHECK(view->metadata.notes == record.notes);
            AR_CHECK((view->metadata.owner.has_value() ? view->metadata.owner->text() : std::string()) == record.owner);
            const std::map<std::string, std::string> labels(view->metadata.labels.begin(), view->metadata.labels.end());
            AR_CHECK(labels == record.labels && labels.size() == view->metadata.labels.size());
            std::map<std::string, ReferenceEvidence> references;
            for (const Reference& attached : view->references) {
                references[attached.canonical()] = attached.evidence();
            }
            AR_CHECK(references == record.references);
            AR_CHECK(view->state.lifecycle == record.lifecycle && view->state.installation == record.installation);
            AR_CHECK(view->revision.value() == record.revision);
            AR_CHECK(view->generation.value() == record.generation);
            AR_CHECK(view->history->size() == record.generation - 1);
            AR_CHECK(view->supersedes.has_value() == record.supersedes.has_value());
            if (view->supersedes.has_value() && record.supersedes.has_value()) {
                AR_CHECK(view->supersedes->predecessor == *record.supersedes);
            }
            compare_steps(*view->provenance, record.steps);
        }
    }

private:
    void compare_steps(const std::vector<ProvenanceStep>& steps, const std::vector<ModelStep>& all) const {
        AR_REQUIRE_CHECK(!all.empty() && steps.size() == std::min<std::size_t>(all.size(), bound_));
        const bool compacted = all.size() > bound_;
        for (std::size_t index = 0; index < steps.size(); ++index) {
            if (compacted && index == 1) {
                const std::size_t replaced = all.size() - (bound_ - 1U);
                AR_CHECK(steps[1].reason.rfind("compacted " + std::to_string(replaced) + " ", 0) == 0);
                continue;
            }
            const ModelStep& step = all[index == 0 ? 0 : all.size() - steps.size() + index];
            AR_CHECK(steps[index].sequence.value() == step.sequence);
            AR_CHECK(steps[index].revision.value() == step.revision);
            AR_CHECK(steps[index].reason == step.reason);
            AR_CHECK(steps[index].actor.writer_id().text() == "test-writer");
            AR_CHECK(steps[index].recorded_at.has_value());
        }
    }

    [[nodiscard]] static bool ended(LifecycleState state) {
        return state == LifecycleState::Decommissioned || state == LifecycleState::Disposed;
    }

    [[nodiscard]] static bool consistent(LifecycleState life, InstallationState place) {
        switch (life) {
            case LifecycleState::Active:
            case LifecycleState::Maintenance:
                return place == InstallationState::Installed;
            case LifecycleState::Provisioned:
                return place == InstallationState::Staged || place == InstallationState::Installed;
            default:
                return place != InstallationState::Superseded || ended(life);
        }
    }

    /// Present and at the expected revision, or the refusal for it.
    [[nodiscard]] std::optional<Answer> unusable(const AssetId& id, RevisionExpectation expected) const {
        const auto found = records_.find(id);
        if (found == records_.end()) {
            return refusal(ErrorCode::AssetNotFound);
        }
        if (expected.has_value() && expected->value() != found->second.revision) {
            return refusal(ErrorCode::StaleRevision);
        }
        return std::nullopt;
    }

    [[nodiscard]] Answer accept(const AssetId& id, ModelRecord changed) {
        ++changed.revision;
        Answer answer;
        answer.revision = changed.revision;
        records_[id] = std::move(changed);
        touched_ = id;
        return answer;
    }

    /// True when a chain of predecessors that starts at `first` arrives at `id`.
    [[nodiscard]] bool reaches(const AssetId& first, const AssetId& id) const {
        AssetId cursor = first;
        for (std::size_t hop = 0; hop <= records_.size() + 1; ++hop) {
            if (cursor == id) {
                return true;
            }
            const auto found = records_.find(cursor);
            if (found == records_.end() || !found->second.supersedes.has_value()) {
                return false;
            }
            cursor = *found->second.supersedes;
        }
        return true;
    }

    [[nodiscard]] bool claimed_by_another(const std::string& number, const AssetId& id) const {
        return std::any_of(records_.begin(), records_.end(), [&](const auto& entry) {
            return !(entry.first == id) && entry.second.serial == number;
        });
    }

    [[nodiscard]] std::string some_serial() { return "S" + std::to_string(random_.below(7)); }

    [[nodiscard]] Request registration(const AssetId& id, const AssetId& other) {
        RegisterAssetRequest request;
        request.id = id;
        request.asset_class = AssetClass::Server;
        const std::string number = some_serial();
        request.serial_identity = serial("Acme", number);
        request.metadata.display_name = "name " + number;
        if (random_.coin()) {
            request.supersedes = other;
        }
        request.allow_dangling_predecessor = random_.coin();
        return Request{
            [request](AssetRegistry& registry, WriterSession& session, const MutationEnvelope& envelope) {
                return answer_of(registry.register_asset(session, envelope, request));
            },
            [this, request, number, id]() {
                if (records_.count(id) != 0) {
                    return refusal(ErrorCode::DuplicateAssetId);
                }
                bool any_claim = false;
                bool declared = false;
                for (const auto& [holder, record] : records_) {
                    if (record.serial != number) {
                        continue;
                    }
                    any_claim = true;
                    if (!ended(record.lifecycle)) {
                        return refusal(ErrorCode::DuplicateSerialIdentity);
                    }
                    declared = declared || request.supersedes == holder;
                }
                if (any_claim && !declared) {
                    return refusal(ErrorCode::DuplicateSerialIdentity);
                }
                if (request.supersedes.has_value()) {
                    if (*request.supersedes == id) {
                        return refusal(ErrorCode::SelfReplacementForbidden);
                    }
                    const auto target = records_.find(*request.supersedes);
                    if (target == records_.end() && !request.allow_dangling_predecessor) {
                        return refusal(ErrorCode::AssetNotFound);
                    }
                    if (target != records_.end() && !ended(target->second.lifecycle)) {
                        return refusal(ErrorCode::LifecycleInvariantViolation);
                    }
                    if (reaches(*request.supersedes, id)) {
                        return refusal(ErrorCode::ReplacementCycleDetected);
                    }
                }
                ModelRecord record;
                record.serial = number;
                record.name = "name " + number;
                record.supersedes = request.supersedes;
                record.revision = 0;
                return accept(id, std::move(record));
            }};
    }

    [[nodiscard]] Request metadata(const AssetId& id, RevisionExpectation expected) {
        MetadataPatch patch;
        if (random_.coin()) {
            patch.display_name = "name " + std::to_string(random_.below(3));
        }
        if (random_.coin()) {
            patch.notes = random_.coin() ? std::string() : "notes " + std::to_string(random_.below(3));
        }
        switch (random_.below(3)) {
            case 0:
                patch.owner = owner("org." + std::string(random_.coin() ? "a" : "b"));
                break;
            case 1:
                patch.clear_owner = true;
                break;
            default:
                break;
        }
        const std::string key(1, static_cast<char>('a' + static_cast<char>(random_.below(3))));
        if (random_.coin()) {
            patch.set_labels = {{key, random_.coin() ? std::string() : "v" + std::to_string(random_.below(2))}};
        } else if (random_.coin()) {
            patch.remove_labels = {key};
        }
        return Request{
            [id, expected, patch](AssetRegistry& registry, WriterSession& session, const MutationEnvelope& envelope) {
                return answer_of(registry.update_metadata(session, envelope, id, expected, patch));
            },
            [this, id, expected, patch]() {
                if (const auto refused = unusable(id, expected); refused.has_value()) {
                    return *refused;
                }
                const ModelRecord& before = records_[id];
                ModelRecord record = before;
                record.name = patch.display_name.value_or(record.name);
                if (patch.clear_owner) {
                    if (record.owner.empty()) {
                        return refusal(ErrorCode::AssetNotFound);
                    }
                    record.owner.clear();
                } else if (patch.owner.has_value()) {
                    record.owner = patch.owner->text();
                }
                record.notes = patch.notes.value_or(record.notes);
                std::vector<std::string> removed = patch.remove_labels;
                for (const auto& [label, value] : patch.set_labels) {
                    if (value.empty()) {
                        removed.push_back(label);
                    } else {
                        record.labels[label] = value;
                    }
                }
                for (const std::string& label : removed) {
                    if (record.labels.erase(label) == 0) {
                        return refusal(ErrorCode::AssetNotFound);
                    }
                }
                if (record.name == before.name && record.owner == before.owner && record.notes == before.notes &&
                    record.labels == before.labels) {
                    return refusal(ErrorCode::InvalidInput);
                }
                return accept(id, std::move(record));
            }};
    }

    [[nodiscard]] Request reclassification(const AssetId& id, RevisionExpectation expected) {
        const AssetClass target = random_.coin() ? AssetClass::Server : AssetClass::Switch;
        return Request{
            [id, expected, target](AssetRegistry& registry, WriterSession& session, const MutationEnvelope& envelope) {
                return answer_of(registry.reclassify_asset(session, envelope, id, expected, target));
            },
            [this, id, expected, target]() {
                if (const auto refused = unusable(id, expected); refused.has_value()) {
                    return *refused;
                }
                ModelRecord record = records_[id];
                if (record.asset_class == target) {
                    return refusal(ErrorCode::InvalidInput);
                }
                record.asset_class = target;
                return accept(id, std::move(record));
            }};
    }

    [[nodiscard]] Request serial_change(const AssetId& id, RevisionExpectation expected) {
        const std::string number = some_serial();
        return Request{
            [id, expected, number](AssetRegistry& registry, WriterSession& session, const MutationEnvelope& envelope) {
                return answer_of(
                    registry.update_serial_identity(session, envelope, id, expected, serial("Acme", number)));
            },
            [this, id, expected, number]() {
                if (const auto refused = unusable(id, expected); refused.has_value()) {
                    return *refused;
                }
                ModelRecord record = records_[id];
                if (record.serial == number) {
                    return refusal(ErrorCode::InvalidInput);
                }
                if (claimed_by_another(number, id)) {
                    return refusal(ErrorCode::DuplicateSerialIdentity);
                }
                record.serial = number;
                return accept(id, std::move(record));
            }};
    }

    [[nodiscard]] Request placement(const AssetId& id, RevisionExpectation expected) {
        const std::string target = "r" + std::to_string(random_.below(3));
        const bool clear = random_.below(3) == 0;
        const ReferenceEvidence evidence = random_.coin() ? ReferenceEvidence::Verified : ReferenceEvidence::Unverified;
        PlacementChange change;
        change.evidence = evidence;
        if (clear) {
            change.clear_rack = true;
        } else {
            change.rack = rack(target);
        }
        return Request{
            [id, expected, change](AssetRegistry& registry, WriterSession& session, const MutationEnvelope& envelope) {
                return answer_of(registry.set_placement(session, envelope, id, expected, change));
            },
            [this, id, expected, target, clear, evidence]() {
                if (const auto refused = unusable(id, expected); refused.has_value()) {
                    return *refused;
                }
                ModelRecord record = records_[id];
                const std::map<std::string, ReferenceEvidence> before = record.references;
                for (auto entry = record.references.begin(); entry != record.references.end();) {
                    entry = entry->first.rfind("rack:", 0) == 0 ? record.references.erase(entry) : std::next(entry);
                }
                if (clear) {
                    if (record.references == before) {
                        return refusal(ErrorCode::AssetNotFound);
                    }
                } else {
                    record.references["rack:" + target] = evidence;
                }
                if (record.references == before) {
                    return refusal(ErrorCode::InvalidInput);
                }
                return accept(id, std::move(record));
            }};
    }

    [[nodiscard]] Request lifecycle(const AssetId& id, RevisionExpectation expected) {
        const LifecycleState target = lifecycle_states()[random_.below(lifecycle_state_count())];
        return Request{
            [id, expected, target](AssetRegistry& registry, WriterSession& session, const MutationEnvelope& envelope) {
                return answer_of(registry.transition_lifecycle(session, envelope, id, expected, target));
            },
            [this, id, expected, target]() {
                if (const auto refused = unusable(id, expected); refused.has_value()) {
                    return *refused;
                }
                ModelRecord record = records_[id];
                if (!is_legal_lifecycle_transition(record.lifecycle, target)) {
                    return refusal(ErrorCode::IllegalLifecycleTransition);
                }
                if (!consistent(target, record.installation)) {
                    return refusal(ErrorCode::LifecycleInvariantViolation);
                }
                record.lifecycle = target;
                return accept(id, std::move(record));
            }};
    }

    [[nodiscard]] Request installation(const AssetId& id, RevisionExpectation expected) {
        const InstallationState target = installation_states()[random_.below(installation_state_count())];
        return Request{
            [id, expected, target](AssetRegistry& registry, WriterSession& session, const MutationEnvelope& envelope) {
                return answer_of(registry.transition_installation(session, envelope, id, expected, target));
            },
            [this, id, expected, target]() {
                if (const auto refused = unusable(id, expected); refused.has_value()) {
                    return *refused;
                }
                ModelRecord record = records_[id];
                if (!is_legal_installation_transition(record.installation, target)) {
                    return refusal(ErrorCode::IllegalInstallationTransition);
                }
                if (!consistent(record.lifecycle, target)) {
                    return refusal(ErrorCode::LifecycleInvariantViolation);
                }
                record.installation = target;
                return accept(id, std::move(record));
            }};
    }

    [[nodiscard]] Request reference(const AssetId& id, RevisionExpectation expected) {
        const Reference target = capability_ref("asi:c" + std::to_string(random_.below(3)),
                                                random_.coin() ? ReferenceEvidence::Verified : ReferenceEvidence::Stale);
        const std::uint64_t kind = random_.below(3);
        return Request{
            [id, expected, target, kind](AssetRegistry& registry, WriterSession& session,
                                         const MutationEnvelope& envelope) {
                if (kind == 0) {
                    return answer_of(registry.attach_reference(session, envelope, id, expected, target));
                }
                if (kind == 1) {
                    return answer_of(registry.detach_reference(session, envelope, id, expected, target));
                }
                return answer_of(
                    registry.set_reference_evidence(session, envelope, id, expected, target, target.evidence()));
            },
            [this, id, expected, target, kind]() {
                if (const auto refused = unusable(id, expected); refused.has_value()) {
                    return *refused;
                }
                ModelRecord record = records_[id];
                const auto attached = record.references.find(target.canonical());
                const bool present = attached != record.references.end();
                if (kind == 0 && present) {
                    return refusal(ErrorCode::ReferenceAlreadyAttached);
                }
                if (kind != 0 && !present) {
                    return refusal(ErrorCode::ReferenceNotAttached);
                }
                if (kind == 2 && attached->second == target.evidence()) {
                    return refusal(ErrorCode::InvalidInput);
                }
                if (kind == 1) {
                    record.references.erase(attached);
                } else {
                    record.references[target.canonical()] = target.evidence();
                }
                return accept(id, std::move(record));
            }};
    }

    [[nodiscard]] Request link(const AssetId& id, const AssetId& other, RevisionExpectation expected) {
        const AssetId predecessor = other == id ? asset_id_for("model-absent") : other;
        return Request{
            [id, expected, predecessor](AssetRegistry& registry, WriterSession& session,
                                        const MutationEnvelope& envelope) {
                return answer_of(registry.link_replacement(session, envelope, id, expected, predecessor,
                                                           ReplacementCause::Failure, "swap"));
            },
            [this, id, expected, predecessor]() {
                if (const auto refused = unusable(id, expected); refused.has_value()) {
                    return *refused;
                }
                ModelRecord record = records_[id];
                if (record.supersedes.has_value()) {
                    return refusal(ErrorCode::AliasConflict);
                }
                const auto target = records_.find(predecessor);
                if (target == records_.end()) {
                    return refusal(ErrorCode::AssetNotFound);
                }
                if (!ended(target->second.lifecycle)) {
                    return refusal(ErrorCode::LifecycleInvariantViolation);
                }
                if (reaches(predecessor, id)) {
                    return refusal(ErrorCode::ReplacementCycleDetected);
                }
                record.supersedes = predecessor;
                return accept(id, std::move(record));
            }};
    }

    [[nodiscard]] Request reuse(const AssetId& id, RevisionExpectation expected) {
        const std::string number = some_serial();
        return Request{
            [id, expected, number](AssetRegistry& registry, WriterSession& session, const MutationEnvelope& envelope) {
                return answer_of(registry.reuse_identity(session, envelope, id, expected, serial("Acme", number),
                                                         AssetClass::Server));
            },
            [this, id, expected, number]() {
                if (const auto refused = unusable(id, expected); refused.has_value()) {
                    return *refused;
                }
                const ModelRecord& before = records_[id];
                if (!ended(before.lifecycle)) {
                    return refusal(ErrorCode::IdentityReuseForbidden);
                }
                if (before.generation - 1 >= default_limits().max_generations_per_asset) {
                    return refusal(ErrorCode::CapacityExceeded);
                }
                if (claimed_by_another(number, id)) {
                    return refusal(ErrorCode::DuplicateSerialIdentity);
                }
                ModelRecord record;
                record.serial = number;
                record.name = serial("Acme", number).to_string();
                record.lifecycle = LifecycleState::Unknown;
                record.revision = before.revision;
                record.generation = before.generation + 1;
                record.steps = before.steps;
                return accept(id, std::move(record));
            }};
    }

    SeededRandom random_;
    std::uint32_t bound_;
    std::vector<AssetId> ids_;
    std::map<AssetId, ModelRecord> records_;
    AssetId touched_;
    std::uint64_t published_ = 0;
};

void run_against_model(std::uint64_t seed, int rounds, bool durable) {
    RegistryPolicy policy;
    policy.serial_collision = SerialCollisionPolicy::AllowReplacementOfTerminal;
    policy.identity_reuse = IdentityReusePolicy::AllowAfterTerminal;
    RegistryLimits bounds = default_limits();
    bounds.max_provenance_per_asset = 6;
    bounds.max_idempotency_records_per_writer = 25;
    bounds.max_retained_generations = 3;
    TempDirectory directory("registry-model");
    OpenRegistry context = durable ? open_registry(directory.path(), policy, bounds)
                                   : detached_registry(policy, bounds, "test-writer");
    Model model(seed, bounds.max_provenance_per_asset);
    std::vector<Attempt> attempts;
    std::uint64_t sequence = 0;
    const std::uint64_t failures = failure_count();
    for (int round = 0; round < rounds && failure_count() == failures; ++round) {
        SeededRandom& random = model.random();
        if (!attempts.empty() && random.below(5) == 0) {
            // An earlier attempt once more: the recorded answer, or the reason why there is none.
            const std::size_t index = static_cast<std::size_t>(random.below(attempts.size()));
            const Attempt& earlier = attempts[index];
            const bool retained = attempts.size() - index <= bounds.max_idempotency_records_per_writer;
            const std::uint64_t change = random.below(4);
            const std::optional<std::string> key =
                change == 0 ? std::nullopt : std::optional<std::string>(change == 1 ? "another" : earlier.key);
            const Answer answer = earlier.request.send(*context.registry, context.session,
                                                       envelope_at(earlier.sequence, key));
            if (change == 0 || !retained) {
                AR_CHECK(answer.code == ErrorCode::StaleMutationSequence);
            } else if (change == 1) {
                AR_CHECK(answer.code == ErrorCode::IdempotencyConflict);
            } else {
                AR_CHECK(answer.code == earlier.answer.code);
                AR_CHECK(answer.text == earlier.answer.text);
                AR_CHECK(answer.revision == earlier.answer.revision);
                AR_CHECK(answer.replay == (answer.code == ErrorCode::None));
            }
            AR_CHECK(context.registry->published_sequence().value() == model.published());
            continue;
        }
        sequence += 1 + (random.below(6) == 0 ? random.below(4) : 0);
        Attempt attempt;
        attempt.sequence = sequence;
        attempt.key = "key-" + std::to_string(random.below(1000));
        attempt.request = model.next();
        const std::string reason = "round " + std::to_string(round);
        attempt.answer = attempt.request.send(*context.registry, context.session,
                                              envelope_at(sequence, attempt.key, reason));
        const Answer expected = attempt.request.expect();
        AR_CHECK_MSG(attempt.answer.code == expected.code,
                     "seed " + std::to_string(seed) + " round " + std::to_string(round) + ": expected " +
                         std::string(error_code_name(expected.code)) + ", got " +
                         std::string(error_code_name(attempt.answer.code)) + " " + attempt.answer.text);
        AR_CHECK(attempt.answer.revision == expected.revision && !attempt.answer.replay);
        // A registration without a reason of its own names itself; every attempt here has one.
        model.publish(expected, reason);
        attempts.push_back(std::move(attempt));
        if (durable && random.below(20) == 0) {
            reopen(context, directory, policy, bounds);
            AR_CHECK(context.session.next_sequence().value() == sequence + 1);
        }
        if (round % 7 == 0 || durable) {
            model.compare(context.registry->snapshot());
        }
    }
    model.compare(context.registry->snapshot());
    (void)context.registry->close();
}

}  // namespace

AR_TEST(contract, long_random_histories_agree_with_a_plain_model) {
#if defined(__SANITIZE_ADDRESS__) || !defined(NDEBUG)
    constexpr std::uint64_t kSeeds = 6;
#else
    constexpr std::uint64_t kSeeds = 40;
#endif
    for (std::uint64_t seed = 1; seed <= kSeeds; ++seed) {
        run_against_model(seed, 700, false);
    }
}

AR_TEST(contract, long_random_histories_agree_with_a_plain_model_across_restarts) {
#if defined(__SANITIZE_ADDRESS__) || !defined(NDEBUG)
    constexpr int kRounds = 80;
#else
    constexpr int kRounds = 200;
#endif
    for (std::uint64_t seed = 101; seed <= 102; ++seed) {
        run_against_model(seed, kRounds, true);
    }
}

AR_TEST(contract, a_store_reopened_under_stricter_rules_stays_readable) {
    // Provisioned without being staged is accepted under relaxed rules. A later generation carries
    // the stricter rules of the next opening together with that record.
    RegistryPolicy relaxed;
    relaxed.consistency.require_staged_for_provisioned = false;
    TempDirectory directory("registry-stricter");
    auto context = open_registry(directory.path(), relaxed);
    const AssetId id = add(context, "early");
    AR_CHECK(context.registry
                 ->transition_lifecycle(context.session, context.session.advance(), id, std::nullopt,
                                        LifecycleState::Provisioned)
                 .has_value());
    reopen(context, directory);
    const AssetId other = add(context, "later");
    // The record itself is judged by the rules in force once it changes.
    AR_CHECK(context.registry
                 ->update_metadata(context.session, context.session.advance(), id, std::nullopt, note_patch("x"))
                 .code() == ErrorCode::LifecycleInvariantViolation);
    reopen(context, directory);
    AR_CHECK(context.registry->snapshot().find(other).has_value());
    AR_CHECK(context.registry
                 ->transition_installation(context.session, context.session.advance(), id, std::nullopt,
                                           InstallationState::Staged)
                 .has_value());
    reopen(context, directory);
    AR_CHECK(context.registry->snapshot().find(id)->state.installation == InstallationState::Staged);
    (void)context.registry->close();
}
