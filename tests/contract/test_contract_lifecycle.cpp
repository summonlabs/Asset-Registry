// Copyright 2026 Summon Software Labs
// SPDX-License-Identifier: Apache-2.0
//
// Contract of the two state machines, of the rules between them, and of the history a record
// keeps: repeated identity reuse and compacted provenance.

#include <cstdint>
#include <set>
#include <string>
#include <vector>

#include "test_harness.hpp"
#include "test_support.hpp"

using namespace asset_registry;
using namespace asset_test;

namespace {

[[nodiscard]] AssetRecord sound_record() {
    AssetRecord record;
    record.id = asset_id_for("sound");
    record.asset_class = AssetClass::Server;
    record.generation = AssetGeneration(3);
    record.revision = AssetRevision(9);
    record.last_sequence = TransactionSequence(9);
    record.serial_identity = serial("Acme", "S-3");
    record.metadata.display_name = "sound";
    for (std::uint32_t generation = 1; generation <= 2; ++generation) {
        AssetIncarnation incarnation;
        incarnation.generation = AssetGeneration(generation);
        incarnation.asset_class = AssetClass::Server;
        incarnation.serial_identity = serial("Acme", "S-" + std::to_string(generation));
        incarnation.metadata.display_name = "earlier";
        incarnation.state.lifecycle = LifecycleState::Decommissioned;
        incarnation.final_revision = AssetRevision(generation * 3ULL);
        incarnation.closed_at = TransactionSequence(generation * 3ULL);
        record.history.push_back(std::move(incarnation));
    }
    return record;
}

}  // namespace

AR_TEST(contract, an_identity_is_reused_as_often_as_the_bound_allows) {
    RegistryPolicy policy;
    policy.identity_reuse = IdentityReusePolicy::AllowAfterTerminal;
    RegistryLimits bounds = default_limits();
    bounds.max_generations_per_asset = 3;
    const TempDirectory directory("reuse");
    const AssetId identifier = asset_id_for("reused");
    {
        auto context = open_registry(directory.path(), policy, bounds);
        AssetRegistry& registry = *context.registry;
        WriterSession& session = context.session;
        AR_REQUIRE_OK(registered, registry.register_asset(session, session.advance(),
                                                          make_request("reused", AssetClass::Server, "Acme", "R-1")));
        for (std::uint32_t round = 2; round <= 4; ++round) {
            AR_REQUIRE_OK(ended, registry.transition_lifecycle(session, session.advance(), identifier, std::nullopt,
                                                               LifecycleState::Decommissioned));
            AR_REQUIRE_OK(reused, registry.reuse_identity(session, session.advance(), identifier, std::nullopt,
                                                          serial("Acme", "R-" + std::to_string(round)),
                                                          AssetClass::Switch));
        }
        AR_REQUIRE_OK(last, registry.transition_lifecycle(session, session.advance(), identifier, std::nullopt,
                                                          LifecycleState::Decommissioned));
        AR_REQUIRE_ERROR(full,
                         registry.reuse_identity(session, session.advance(), identifier, std::nullopt,
                                                 serial("Acme", "R-5"), AssetClass::Switch),
                         ErrorCode::CapacityExceeded);
        AR_CHECK(registry.close().has_value());
    }
    StoreOpenOptions options;
    options.policy = policy;
    options.limits = bounds;
    RecoveryReport report;
    AR_REQUIRE_OK(reopened, AssetRegistry::open(directory.path(), StoreOpenMode::ReadOnly, options, report));
    const Snapshot snapshot = reopened->snapshot();
    const auto found = snapshot.find(identifier);
    AR_REQUIRE_PRESENT(view, found);
    AR_CHECK(view.generation == AssetGeneration(4));
    AR_REQUIRE_CHECK(view.history != nullptr && view.history->size() == 3);
    for (std::uint32_t index = 0; index < 3; ++index) {
        const AssetIncarnation& incarnation = (*view.history)[index];
        AR_CHECK(incarnation.generation == AssetGeneration(index + 1));
        AR_CHECK(incarnation.serial_identity.serial().text() == "R-" + std::to_string(index + 1));
    }
}

AR_TEST(contract, a_history_is_oldest_first_and_older_than_the_record) {
    AR_CHECK(!validate_asset_record(sound_record(), default_limits()).has_value());
    AssetRecord turned = sound_record();
    std::swap(turned.history[0], turned.history[1]);
    AR_CHECK(validate_asset_record(turned, default_limits()).has_value());
    AssetRecord repeated = sound_record();
    repeated.history[1].generation = AssetGeneration(1);
    AR_CHECK(validate_asset_record(repeated, default_limits()).has_value());
    AssetRecord ahead = sound_record();
    ahead.history[1].generation = AssetGeneration(3);
    AR_CHECK(validate_asset_record(ahead, default_limits()).has_value());
}

AR_TEST(contract, a_record_with_a_value_outside_its_domain_is_unsound) {
    AssetRecord record = sound_record();
    record.state.lifecycle = static_cast<LifecycleState>(7);
    AR_CHECK(validate_asset_record(record, default_limits()).has_value());
    record = sound_record();
    record.state.installation = static_cast<InstallationState>(6);
    AR_CHECK(validate_asset_record(record, default_limits()).has_value());
    record = sound_record();
    record.history[0].state.installation = static_cast<InstallationState>(6);
    AR_CHECK(validate_asset_record(record, default_limits()).has_value());
    record = sound_record();
    record.history[0].asset_class = static_cast<AssetClass>(24);
    AR_CHECK(validate_asset_record(record, default_limits()).has_value());
    for (const bool action : {true, false}) {
        record = sound_record();
        ProvenanceStep step;
        step.sequence = record.last_sequence;
        step.revision = record.revision;
        record.provenance.push_back(step);
        AR_CHECK(!validate_asset_record(record, default_limits()).has_value());
        if (action) {
            record.provenance[0].action = static_cast<ProvenanceAction>(15);
        } else {
            record.provenance[0].origin = static_cast<ProvenanceOrigin>(4);
        }
        AR_CHECK(validate_asset_record(record, default_limits()).has_value());
    }
}

AR_TEST(contract, states_outside_the_tables_have_no_transition) {
    for (unsigned from = 0; from < 256; ++from) {
        for (unsigned to = 0; to < 256; ++to) {
            if (from < 7 && to < 7) {
                continue;
            }
            AR_CHECK(!is_legal_lifecycle_transition(static_cast<LifecycleState>(from), static_cast<LifecycleState>(to)));
        }
        for (unsigned to = 0; to < 256; ++to) {
            if (from < 6 && to < 6) {
                continue;
            }
            AR_CHECK(!is_legal_installation_transition(static_cast<InstallationState>(from),
                                                       static_cast<InstallationState>(to)));
        }
        if (from >= 7) {
            const auto state = static_cast<LifecycleState>(from);
            AR_CHECK(legal_successors(state).empty());
            AR_CHECK(!is_terminal_lifecycle(state) && !permits_workload(state));
            AR_CHECK(to_string(state) == "unknown");
            AR_CHECK(!explain_lifecycle_rejection(state, LifecycleState::Active).empty());
            AR_CHECK(!explain_installation_rejection(static_cast<InstallationState>(from), InstallationState::Staged)
                          .empty());
        }
    }
}

AR_TEST(contract, every_refusal_names_both_states_and_the_way_on) {
    for (std::size_t from_index = 0; from_index < lifecycle_state_count(); ++from_index) {
        const LifecycleState from = lifecycle_states()[from_index];
        for (std::size_t to_index = 0; to_index < lifecycle_state_count(); ++to_index) {
            const LifecycleState to = lifecycle_states()[to_index];
            if (is_legal_lifecycle_transition(from, to)) {
                continue;
            }
            const std::string text = explain_lifecycle_rejection(from, to);
            AR_CHECK(text.find(std::string(to_string(from)) + " -> " + std::string(to_string(to))) !=
                     std::string::npos);
            if (from != to && to != LifecycleState::Unknown && !is_terminal_lifecycle(from)) {
                for (const LifecycleState next : legal_successors(from)) {
                    AR_CHECK_MSG(text.find(to_string(next)) != std::string::npos, text);
                }
            }
        }
    }
    for (std::size_t from_index = 0; from_index < installation_state_count(); ++from_index) {
        const InstallationState from = installation_states()[from_index];
        for (std::size_t to_index = 0; to_index < installation_state_count(); ++to_index) {
            const InstallationState to = installation_states()[to_index];
            if (is_legal_installation_transition(from, to)) {
                continue;
            }
            const std::string text = explain_installation_rejection(from, to);
            AR_CHECK(text.find(std::string(to_string(from)) + " -> " + std::string(to_string(to))) !=
                     std::string::npos);
            if (from != to && to == InstallationState::Installed && from != InstallationState::Superseded) {
                AR_CHECK_MSG(text.find("staged") != std::string::npos, text);
            }
        }
    }
}

AR_TEST(contract, each_consistency_rule_decides_exactly_its_own_pairs) {
    for (unsigned mask = 0; mask < 16; ++mask) {
        StateConsistencyRules rules;
        rules.require_installed_for_active = (mask & 1U) != 0;
        rules.require_installed_for_maintenance = (mask & 2U) != 0;
        rules.require_staged_for_provisioned = (mask & 4U) != 0;
        rules.require_terminal_for_superseded = (mask & 8U) != 0;
        for (std::size_t row = 0; row < lifecycle_state_count(); ++row) {
            for (std::size_t column = 0; column < installation_state_count(); ++column) {
                const LifecycleState lifecycle = lifecycle_states()[row];
                const InstallationState installation = installation_states()[column];
                const bool installed = installation == InstallationState::Installed;
                const bool staged = installed || installation == InstallationState::Staged;
                const bool ended = lifecycle == LifecycleState::Decommissioned || lifecycle == LifecycleState::Disposed;
                const bool refused =
                    (rules.require_installed_for_active && lifecycle == LifecycleState::Active && !installed) ||
                    (rules.require_installed_for_maintenance && lifecycle == LifecycleState::Maintenance &&
                     !installed) ||
                    (rules.require_staged_for_provisioned && lifecycle == LifecycleState::Provisioned && !staged) ||
                    (rules.require_terminal_for_superseded && installation == InstallationState::Superseded && !ended);
                AR_CHECK(check_state_consistency(lifecycle, installation, rules).has_value() == refused);
            }
        }
    }
}

AR_TEST(contract, compacted_provenance_keeps_order_count_and_both_ends) {
    for (std::uint32_t bound = 1; bound <= 7; ++bound) {
        RegistryLimits bounds = default_limits();
        bounds.max_provenance_per_asset = bound;
        auto context = detached_registry(default_policy(), bounds);
        AR_REQUIRE_OK(registered, context.registry->register_asset(
                                      context.session, context.session.advance(),
                                      make_request("compacted", AssetClass::Server, "Acme", "C-1")));
        for (std::uint64_t round = 2; round <= 20; ++round) {
            MetadataPatch patch;
            patch.notes = "round " + std::to_string(round);
            AR_REQUIRE_OK(updated, context.registry->update_metadata(context.session, context.session.advance(),
                                                                     registered.id, std::nullopt, patch));
            const Snapshot snapshot = context.registry->snapshot();
            const auto found = snapshot.find(registered.id);
            AR_REQUIRE_PRESENT(view, found);
            AR_REQUIRE_CHECK(view.provenance != nullptr && !view.provenance->empty());
            const std::vector<ProvenanceStep>& steps = *view.provenance;
            AR_CHECK(steps.size() == (round < bound ? round : bound));
            AR_CHECK(steps.back().revision == AssetRevision(round));
            AR_CHECK(bound == 1 || steps.front().action == ProvenanceAction::Registered);
            std::uint64_t accounted = steps.size();
            for (std::size_t index = 0; index < steps.size(); ++index) {
                AR_CHECK(index == 0 || (steps[index - 1].revision < steps[index].revision &&
                                        steps[index - 1].sequence < steps[index].sequence));
                if (steps[index].reason.rfind("compacted ", 0) == 0) {
                    AR_CHECK(index == 1);
                    const std::string count = steps[index].reason.substr(10, steps[index].reason.find(' ', 10) - 10);
                    accounted += std::stoull(count) - 1;
                }
            }
            AR_CHECK_MSG(bound < 3 || accounted == round,
                         "bound " + std::to_string(bound) + " round " + std::to_string(round) + " accounts for " +
                             std::to_string(accounted));
        }
    }
}
