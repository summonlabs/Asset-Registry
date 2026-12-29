// Copyright 2026 Summon Software Labs
// SPDX-License-Identifier: Apache-2.0
//
// Contract of the immutable read model: queries, summaries, lineage walks, and the conflict
// audit agree with a plain walk over the same records, and a view never outlives its data.

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "registry_state.hpp"
#include "snapshot_internal.hpp"
#include "test_harness.hpp"
#include "test_support.hpp"

using namespace asset_registry;
using namespace asset_test;

namespace {

#if defined(__SANITIZE_ADDRESS__) || !defined(NDEBUG)
constexpr int kRounds = 8;
#else
constexpr int kRounds = 40;
#endif

[[nodiscard]] AssetId fixed_id(unsigned number) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string text = "00000000-0000-4000-8000-000000000000";
    for (std::size_t index = text.size(); number != 0; number /= 16U) {
        text[--index] = kDigits[number % 16U];
    }
    return AssetId::parse(text).value();
}

[[nodiscard]] RegistryPolicy replacement_policy() {
    RegistryPolicy policy;
    policy.serial_collision = SerialCollisionPolicy::AllowReplacementOfTerminal;
    return policy;
}

[[nodiscard]] RegisterAssetRequest request_for(unsigned number, std::string_view serial_number) {
    RegisterAssetRequest request =
        make_request("asset-" + std::to_string(number), AssetClass::Server, "Acme", serial_number);
    request.id = fixed_id(number);
    return request;
}

/// Registers one asset under a chosen identity, optionally as a replacement, and optionally
/// retires it afterwards.
[[nodiscard]] bool put(OpenRegistry& context, unsigned number, std::string_view serial_number,
                       std::optional<unsigned> predecessor, bool retire) {
    RegisterAssetRequest request = request_for(number, serial_number);
    if (predecessor.has_value()) {
        request.supersedes = fixed_id(*predecessor);
        request.supersession_cause = ReplacementCause::Failure;
    }
    if (!context.registry->register_asset(context.session, context.session.advance(), request).has_value()) {
        return false;
    }
    return !retire || context.registry
                          ->transition_lifecycle(context.session, context.session.advance(), request.id, std::nullopt,
                                                 LifecycleState::Decommissioned)
                          .has_value();
}

/// A random inventory built directly as a published body, so every combination of state,
/// reference, and link occurs, including links to assets that are not present.
[[nodiscard]] Snapshot random_snapshot(SeededRandom& random, std::size_t count) {
    IndexedState state;
    for (std::size_t index = 0; index < count; ++index) {
        auto record = std::make_shared<AssetRecord>();
        record->id = fixed_id(static_cast<unsigned>(1 + random.below(4096)));
        if (state.find(record->id).found) {
            continue;
        }
        record->asset_class = static_cast<AssetClass>(1 + random.below(4));
        record->generation = AssetGeneration(1);
        record->revision = AssetRevision(1 + random.below(50));
        record->last_sequence = TransactionSequence(record->revision.value());
        record->serial_identity = serial("Acme", "S-" + std::to_string(index));
        record->metadata.display_name = "asset";
        if (random.coin()) {
            record->metadata.owner = owner("org.o" + std::to_string(random.below(3)));
        }
        if (random.coin()) {
            record->metadata.site = location("site-" + std::to_string(random.below(3)));
        }
        record->state.lifecycle = static_cast<LifecycleState>(random.below(7));
        record->state.installation = static_cast<InstallationState>(random.below(6));
        const auto evidence = [&random]() { return static_cast<ReferenceEvidence>(random.below(3)); };
        if (random.coin()) {
            record->references.push_back(capability_ref("asi:c" + std::to_string(random.below(2)), evidence()));
            record->references.push_back(capability_ref("asi:d" + std::to_string(random.below(2)), evidence()));
        }
        if (random.coin()) {
            record->references.push_back(
                Reference::location(location("room-" + std::to_string(random.below(3))), evidence()));
        }
        if (random.coin()) {
            record->references.push_back(Reference::rack(rack("rack-" + std::to_string(random.below(3))), evidence()));
        }
        if (random.below(3) == 0) {
            ReplacementLink link;
            // A link always names a lower identity, so the graph is a forest.
            const std::string text = record->id.to_string();
            const auto number = static_cast<unsigned>(std::stoul(text.substr(text.size() - 8), nullptr, 16));
            if (number > 1) {
                const AssetId chosen = state.ids.empty() || random.below(4) == 0
                                           ? fixed_id(static_cast<unsigned>(1 + random.below(number - 1)))
                                           : state.ids[static_cast<std::size_t>(random.below(state.ids.size()))];
                if (chosen < record->id) {
                    link.predecessor = chosen;
                    link.predecessor_generation = AssetGeneration(1);
                    link.predecessor_final_revision = AssetRevision(1);
                    link.linked_at = TransactionSequence(1);
                    record->supersedes = link;
                }
            }
        }
        ProvenanceStep step;
        step.sequence = record->last_sequence;
        step.revision = record->revision;
        record->provenance.push_back(step);
        (void)state.insert(std::move(record));
    }
    return detail::snapshot_from_body(detail::make_body(default_policy(), default_limits(), RegistryEpoch(3),
                                                        TransactionSequence(60), std::move(state)));
}

[[nodiscard]] QueryFilter random_filter(SeededRandom& random, std::uint64_t members) {
    QueryFilter filter;
    if ((members & 1U) != 0) {
        filter.asset_class = static_cast<AssetClass>(1 + random.below(4));
    }
    if ((members & 2U) != 0) {
        filter.lifecycle = static_cast<LifecycleState>(random.below(7));
    }
    if ((members & 4U) != 0) {
        filter.installation = static_cast<InstallationState>(random.below(6));
    }
    if ((members & 8U) != 0) {
        filter.owner = owner("org.o" + std::to_string(random.below(3)));
    }
    if ((members & 16U) != 0) {
        filter.site = location("site-" + std::to_string(random.below(3)));
    }
    if ((members & 32U) != 0) {
        filter.location = location("room-" + std::to_string(random.below(3)));
    }
    if ((members & 64U) != 0) {
        filter.rack = rack("rack-" + std::to_string(random.below(3)));
    }
    if ((members & 128U) != 0) {
        filter.capability = capability("asi:c" + std::to_string(random.below(2)));
    }
    filter.workload_capable_only = (members & 256U) != 0;
    filter.terminal_only = (members & 512U) != 0;
    filter.has_unverified_references_only = (members & 1024U) != 0;
    filter.unowned_only = (members & 2048U) != 0;
    return filter;
}

/// The filter read word by word from query.hpp, over the public view.
[[nodiscard]] bool model_matches(const AssetView& view, const QueryFilter& filter) {
    const auto capabilities = view.capability_references();
    bool unverified = false;
    for (const Reference& reference : view.references) {
        unverified = unverified || reference.evidence() == ReferenceEvidence::Unverified;
    }
    const bool workload =
        view.state.lifecycle == LifecycleState::Active || view.permits_workload();
    const bool terminal = view.state.lifecycle == LifecycleState::Decommissioned ||
                          view.state.lifecycle == LifecycleState::Disposed;
    return (!filter.asset_class || *filter.asset_class == view.asset_class) &&
           (!filter.lifecycle || *filter.lifecycle == view.state.lifecycle) &&
           (!filter.installation || *filter.installation == view.state.installation) &&
           (!filter.owner || view.metadata.owner == filter.owner) &&
           (!filter.site || view.metadata.site == filter.site) &&
           (!filter.location || view.location() == filter.location) && (!filter.rack || view.rack() == filter.rack) &&
           (!filter.capability ||
            std::find(capabilities.begin(), capabilities.end(), *filter.capability) != capabilities.end()) &&
           (!filter.workload_capable_only || workload) && (!filter.terminal_only || terminal) &&
           (!filter.has_unverified_references_only || unverified) &&
           (!filter.unowned_only || !view.metadata.owner.has_value());
}

template <typename Key>
[[nodiscard]] std::vector<std::pair<Key, std::uint64_t>> pairs_of(const std::map<Key, std::uint64_t>& counts) {
    return std::vector<std::pair<Key, std::uint64_t>>(counts.begin(), counts.end());
}

}  // namespace

AR_TEST(contract, every_filter_and_every_page_agree_with_a_plain_walk) {
    SeededRandom random(217001);
    for (int round = 0; round < kRounds; ++round) {
        const Snapshot snapshot = random_snapshot(random, random.below(160));
        const std::vector<AssetView> views = snapshot.records();
        for (std::uint64_t trial = 0; trial < 60; ++trial) {
            // Every member alone first, then random combinations.
            const std::uint64_t members = trial < 12 ? (std::uint64_t{1} << trial) : (random.next() & random.next());
            const QueryFilter filter = trial == 59 ? QueryFilter{} : random_filter(random, members & 4095U);
            std::vector<AssetId> expected;
            for (const AssetView& view : views) {
                if (model_matches(view, filter)) {
                    expected.push_back(view.id);
                }
            }
            AR_CHECK(std::is_sorted(expected.begin(), expected.end()));
            AR_REQUIRE_CHECK(snapshot.matching(filter) == expected);
            const std::uint64_t limit = 1 + random.below(9);
            std::vector<AssetId> collected;
            std::uint64_t offset = 0;
            while (true) {
                AR_REQUIRE_OK(page, snapshot.query(filter, offset, limit));
                AR_CHECK(page.offset == offset);
                AR_CHECK(page.total_matches == expected.size());
                AR_CHECK(page.truncated == (offset + page.ids.size() < expected.size()));
                AR_REQUIRE_CHECK(page.ids.size() <= limit);
                collected.insert(collected.end(), page.ids.begin(), page.ids.end());
                offset += page.ids.size();
                if (!page.truncated) {
                    break;
                }
            }
            AR_REQUIRE_CHECK(collected == expected);
            AR_REQUIRE_OK(beyond, snapshot.query(filter, expected.size() + 5, limit));
            AR_CHECK(beyond.ids.empty() && !beyond.truncated && beyond.total_matches == expected.size());
            AR_REQUIRE_OK(last, snapshot.query(filter, ~std::uint64_t{0}, ~std::uint64_t{0}));
            AR_CHECK(last.ids.empty() && !last.truncated);
        }
    }
}

AR_TEST(contract, a_summary_is_an_exact_recount) {
    SeededRandom random(217002);
    for (int round = 0; round < kRounds * 4; ++round) {
        const Snapshot snapshot = random_snapshot(random, random.below(120));
        const std::vector<AssetView> views = snapshot.records();
        std::set<AssetId> present;
        for (const AssetView& view : views) {
            present.insert(view.id);
        }
        std::map<AssetClass, std::uint64_t> classes;
        std::map<LifecycleState, std::uint64_t> lifecycles;
        std::map<InstallationState, std::uint64_t> installations;
        std::map<OwnerId, std::uint64_t> owners;
        std::set<AssetId> with_successor;
        InventorySummary expected;
        for (const AssetView& view : views) {
            ++classes[view.asset_class];
            ++lifecycles[view.state.lifecycle];
            ++installations[view.state.installation];
            if (view.metadata.owner.has_value()) {
                ++owners[*view.metadata.owner];
            } else {
                ++expected.unowned_assets;
            }
            expected.terminal_assets += view.is_terminal() ? 1U : 0U;
            expected.workload_capable_assets += view.permits_workload() ? 1U : 0U;
            expected.total_references += view.references.size();
            expected.total_provenance_steps += view.provenance->size();
            expected.max_revision = std::max(expected.max_revision, view.revision);
            for (const Reference& reference : view.references) {
                if (reference.evidence() == ReferenceEvidence::Unverified) {
                    ++expected.assets_with_unverified_references;
                    break;
                }
            }
            if (view.supersedes.has_value()) {
                ++expected.assets_with_predecessor;
                if (present.count(view.supersedes->predecessor) != 0) {
                    with_successor.insert(view.supersedes->predecessor);
                }
            }
        }
        const InventorySummary summary = snapshot.summary();
        AR_CHECK(summary.total_assets == views.size());
        AR_CHECK(summary.terminal_assets == expected.terminal_assets);
        AR_CHECK(summary.workload_capable_assets == expected.workload_capable_assets);
        AR_CHECK(summary.unowned_assets == expected.unowned_assets);
        AR_CHECK(summary.assets_with_unverified_references == expected.assets_with_unverified_references);
        AR_CHECK(summary.assets_with_predecessor == expected.assets_with_predecessor);
        AR_CHECK_MSG(summary.assets_with_successor == with_successor.size(),
                     std::to_string(summary.assets_with_successor) + " != " + std::to_string(with_successor.size()));
        AR_CHECK(summary.total_references == expected.total_references);
        AR_CHECK(summary.total_provenance_steps == expected.total_provenance_steps);
        AR_CHECK(summary.max_revision == expected.max_revision);
        AR_CHECK(summary.by_class == pairs_of(classes));
        AR_CHECK(summary.by_lifecycle == pairs_of(lifecycles));
        AR_CHECK(summary.by_installation == pairs_of(installations));
        AR_CHECK(summary.by_owner == pairs_of(owners));
        AR_CHECK(summary.epoch == RegistryEpoch(3));
        AR_CHECK(summary.published_sequence == TransactionSequence(60));
    }
}

AR_TEST(contract, a_predecessor_with_several_successors_is_counted_once) {
    auto context = detached_registry();
    AR_REQUIRE_CHECK(put(context, 1, "FAN-1", std::nullopt, true));
    AR_REQUIRE_CHECK(put(context, 2, "FAN-2", 1U, false));
    AR_REQUIRE_CHECK(put(context, 3, "FAN-3", 1U, false));
    const InventorySummary summary = context.registry->snapshot().summary();
    AR_CHECK(summary.assets_with_predecessor == 2);
    AR_CHECK(summary.assets_with_successor == 1);
}

AR_TEST(contract, a_lineage_that_ends_at_the_bound_is_reported_as_complete) {
    auto context = detached_registry();
    AR_REQUIRE_CHECK(put(context, 1, "LIN-1", std::nullopt, true));
    AR_REQUIRE_CHECK(put(context, 2, "LIN-2", 1U, true));
    AR_REQUIRE_CHECK(put(context, 3, "LIN-3", 2U, false));
    const Snapshot snapshot = context.registry->snapshot();
    AR_REQUIRE_OK(whole, snapshot.lineage(fixed_id(3), 2));
    AR_CHECK(whole.predecessors == (std::vector<AssetId>{fixed_id(2), fixed_id(1)}));
    AR_CHECK(whole.termination == LineageTermination::ReachedOrigin);
    AR_REQUIRE_OK(prefix, snapshot.lineage(fixed_id(3), 1));
    AR_CHECK(prefix.predecessors == (std::vector<AssetId>{fixed_id(2)}));
    AR_CHECK(prefix.termination == LineageTermination::DepthLimitReached);
}

AR_TEST(contract, lineage_walks_agree_with_the_links_of_the_records) {
    SeededRandom random(217003);
    for (int round = 0; round < kRounds; ++round) {
        const Snapshot snapshot = random_snapshot(random, random.below(200));
        std::map<AssetId, AssetId> link;
        for (const AssetView& view : snapshot.records()) {
            if (view.supersedes.has_value()) {
                link[view.id] = view.supersedes->predecessor;
            }
        }
        for (const AssetId& id : snapshot.ids()) {
            const std::size_t depth = 1 + static_cast<std::size_t>(random.below(6));
            std::vector<AssetId> ancestors;
            for (auto step = link.find(id); step != link.end(); step = link.find(step->second)) {
                ancestors.push_back(step->second);
            }
            std::vector<AssetId> successors;
            for (const auto& entry : link) {
                if (entry.second == id) {
                    successors.push_back(entry.first);
                }
            }
            AR_REQUIRE_OK(chain, snapshot.lineage(id, depth));
            const bool complete = ancestors.size() <= depth;
            AR_CHECK(chain.termination ==
                     (complete ? LineageTermination::ReachedOrigin : LineageTermination::DepthLimitReached));
            if (!complete) {
                ancestors.resize(depth);
            }
            AR_CHECK(chain.predecessors == ancestors);
            AR_CHECK(chain.successors == successors);
            AR_CHECK(snapshot.successors_of(id) == successors);
            AR_CHECK(snapshot.predecessor_of(id).has_value() == !ancestors.empty());
        }
    }
}

AR_TEST(contract, the_audit_names_an_asset_that_is_superseded_but_not_retired) {
    // The claim names an asset nobody has seen; when it arrives it is planned, not retired.
    auto context = detached_registry();
    RegisterAssetRequest claim = request_for(5, "AUD-1");
    claim.supersedes = fixed_id(6);
    claim.allow_dangling_predecessor = true;
    AR_REQUIRE_CHECK(
        context.registry->register_asset(context.session, context.session.advance(), claim).has_value());
    AR_CHECK(context.registry->snapshot().audit_conflicts().dangling_predecessors ==
             (std::vector<AssetId>{fixed_id(5)}));
    AR_REQUIRE_CHECK(put(context, 6, "AUD-2", std::nullopt, false));
    const ConflictReport report = context.registry->snapshot().audit_conflicts();
    AR_CHECK(report.dangling_predecessors.empty());
    AR_CHECK(report.supersession_state_mismatches == (std::vector<AssetId>{fixed_id(6)}));
    AR_CHECK(!report.clean());
    // Once it is retired the finding is gone.
    AR_REQUIRE_CHECK(context.registry
                         ->transition_lifecycle(context.session, context.session.advance(), fixed_id(6), std::nullopt,
                                                LifecycleState::Decommissioned)
                         .has_value());
    AR_CHECK(context.registry->snapshot().audit_conflicts().clean());
}

AR_TEST(contract, a_replacement_that_keeps_the_serial_is_the_claimant_and_no_duplicate) {
    // Both orders of the two identities: the answer must not depend on which one is lower.
    for (const bool ascending : {true, false}) {
        const unsigned retired = ascending ? 1U : 9U;
        const unsigned current = ascending ? 9U : 1U;
        auto context = detached_registry(replacement_policy());
        AR_REQUIRE_CHECK(put(context, retired, "KEEP-1", std::nullopt, true));
        AR_REQUIRE_CHECK(put(context, current, "KEEP-1", retired, false));
        const Snapshot snapshot = context.registry->snapshot();
        AR_CHECK(snapshot.find_by_serial(serial("Acme", "KEEP-1")) == fixed_id(current));
        const ConflictReport report = snapshot.audit_conflicts();
        AR_CHECK(report.duplicate_serial_keys.empty());
        AR_CHECK(report.clean());
        // The serial is claimed by a live asset now, so nothing may take it over, whichever
        // record the request names.
        AR_CHECK(!put(context, 5, "KEEP-1", retired, false));
        AR_CHECK(!put(context, 6, "KEEP-1", current, false));
        AR_CHECK(context.registry->snapshot().size() == 2);
        // Retired in turn, the serial passes on once more.
        AR_REQUIRE_CHECK(context.registry
                             ->transition_lifecycle(context.session, context.session.advance(), fixed_id(current),
                                                    std::nullopt, LifecycleState::Decommissioned)
                             .has_value());
        AR_CHECK(context.registry->snapshot().find_by_serial(serial("Acme", "KEEP-1")) == fixed_id(current));
        AR_REQUIRE_CHECK(put(context, 5, "KEEP-1", current, false));
        AR_CHECK(context.registry->snapshot().find_by_serial(serial("Acme", "KEEP-1")) == fixed_id(5));
        AR_CHECK(context.registry->snapshot().audit_conflicts().clean());
    }
}

AR_TEST(contract, the_audit_finds_every_duplicate_serial_and_model_conflict) {
    IndexedState state;
    for (unsigned number = 1; number <= 6; ++number) {
        auto record = std::make_shared<AssetRecord>();
        record->id = fixed_id(number);
        record->asset_class = AssetClass::Server;
        record->generation = AssetGeneration(1);
        record->revision = AssetRevision(1);
        record->serial_identity =
            serial("Acme", number <= 3 ? "DUP" : "ONE-" + std::to_string(number),
                   number == 1 ? std::optional<std::string_view>() : std::optional<std::string_view>(number == 2 ? "R1" : "R2"));
        record->metadata.display_name = "asset";
        record->state.lifecycle = LifecycleState::Planned;
        (void)state.insert(std::move(record));
    }
    const Snapshot snapshot = detail::snapshot_from_body(
        detail::make_body(default_policy(), default_limits(), RegistryEpoch(1), TransactionSequence(1), std::move(state)));
    const ConflictReport report = snapshot.audit_conflicts();
    AR_CHECK(report.duplicate_serial_keys == (std::vector<std::string>{serial("Acme", "DUP").canonical_key()}));
    AR_REQUIRE_CHECK(report.model_conflicts.size() == 1);
    AR_CHECK(report.model_conflicts.front() == std::make_pair(fixed_id(2), fixed_id(3)));
}

AR_TEST(contract, a_view_keeps_the_snapshot_it_came_from_alive) {
    auto context = detached_registry();
    AR_REQUIRE_CHECK(put(context, 1, "VIEW-1", std::nullopt, false));
    const auto view = context.registry->snapshot().find(fixed_id(1));
    const std::vector<AssetView> views = context.registry->snapshot().records();
    AR_REQUIRE_CHECK(view.has_value() && views.size() == 1);
    for (int step = 0; step < 50; ++step) {
        MetadataPatch patch;
        patch.notes = "note " + std::to_string(step);
        AR_REQUIRE_CHECK(context.registry
                             ->update_metadata(context.session, context.session.advance(), fixed_id(1), std::nullopt,
                                               patch)
                             .has_value());
    }
    AR_REQUIRE_CHECK(view->provenance->size() == 1);
    AR_CHECK(view->provenance->front().action == ProvenanceAction::Registered);
    AR_CHECK(view->history->empty());
    AR_REQUIRE_CHECK(views.front().provenance->size() == 1);
    AR_CHECK(views.front().provenance->front().action == ProvenanceAction::Registered);
}

AR_TEST(contract, a_visitor_may_stop_throw_and_call_the_registry) {
    auto context = detached_registry();
    for (unsigned number = 1; number <= 8; ++number) {
        AR_REQUIRE_CHECK(put(context, number, "VIS-" + std::to_string(number), std::nullopt, false));
    }
    const Snapshot snapshot = context.registry->snapshot();
    std::vector<AssetId> seen;
    snapshot.for_each([&seen](const AssetRecord& record) {
        seen.push_back(record.id);
        return seen.size() < 3;
    });
    AR_CHECK(seen == (std::vector<AssetId>{fixed_id(1), fixed_id(2), fixed_id(3)}));
    bool caught = false;
    int visits = 0;
    try {
        snapshot.for_each([&visits](const AssetRecord&) {
            if (++visits == 2) {
                throw std::runtime_error("visitor");
            }
        });
    } catch (const std::runtime_error&) {
        caught = true;
    }
    AR_CHECK(caught && visits == 2);
    std::size_t changed = 0;
    snapshot.for_each([&context, &changed](const AssetRecord& record) {
        MetadataPatch patch;
        patch.notes = "visited";
        const auto updated = context.registry->update_metadata(context.session, context.session.advance(), record.id,
                                                               record.revision, patch);
        changed += updated.has_value() ? 1U : 0U;
        AR_CHECK(record.metadata.notes.empty());
    });
    AR_CHECK(changed == 8);
    // The snapshot still answers from the state it was taken at.
    for (const AssetView& view : snapshot.records()) {
        AR_CHECK(view.metadata.notes.empty());
        AR_CHECK(view.revision == AssetRevision(1));
    }
    AR_CHECK(context.registry->snapshot().summary().max_revision == AssetRevision(2));
}

AR_TEST(contract, provenance_pages_end_with_the_newest_step) {
    auto context = detached_registry();
    AR_REQUIRE_CHECK(put(context, 1, "PRV-1", std::nullopt, false));
    for (int step = 0; step < 9; ++step) {
        MetadataPatch patch;
        patch.notes = "note " + std::to_string(step);
        AR_REQUIRE_CHECK(context.registry
                             ->update_metadata(context.session, context.session.advance(), fixed_id(1), std::nullopt,
                                               patch)
                             .has_value());
    }
    const Snapshot snapshot = context.registry->snapshot();
    for (const std::size_t limit : {std::size_t{0}, std::size_t{1}, std::size_t{4}, std::size_t{10}, std::size_t{64}}) {
        AR_REQUIRE_OK(steps, snapshot.provenance(fixed_id(1), limit));
        AR_REQUIRE_CHECK(steps.size() == std::min<std::size_t>(limit, 10));
        for (std::size_t index = 0; index < steps.size(); ++index) {
            AR_CHECK(steps[index].revision == AssetRevision(10 - steps.size() + index + 1));
        }
    }
}

AR_TEST(contract, readers_see_one_state_while_mutations_go_on) {
    auto context = detached_registry();
    AR_REQUIRE_CHECK(put(context, 1, "RD-1", std::nullopt, false));
    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> torn{0};
    std::atomic<std::uint64_t> reads{0};
    std::vector<std::thread> readers;
    for (int reader = 0; reader < 4; ++reader) {
        readers.emplace_back([&context, &stop, &torn, &reads]() {
            while (!stop.load()) {
                const Snapshot snapshot = context.registry->snapshot();
                const std::vector<AssetId> ids = snapshot.ids();
                const InventorySummary summary = snapshot.summary();
                QueryFilter planned;
                planned.lifecycle = LifecycleState::Planned;
                const bool whole = summary.total_assets == ids.size() && snapshot.matching(planned) == ids &&
                                   snapshot.size() == ids.size() && std::is_sorted(ids.begin(), ids.end()) &&
                                   snapshot.audit_conflicts().clean();
                if (!whole) {
                    ++torn;
                }
                ++reads;
            }
        });
    }
    bool registered = true;
    for (unsigned number = 2; number < 120; ++number) {
        registered = registered && put(context, number * 7U, "RD-" + std::to_string(number), std::nullopt, false);
    }
    while (reads.load() < 8) {
        std::this_thread::yield();
    }
    stop.store(true);
    for (std::thread& reader : readers) {
        reader.join();
    }
    AR_CHECK(registered);
    AR_CHECK(torn.load() == 0);
}

AR_TEST(contract, the_index_cache_hands_every_reader_the_same_complete_index) {
    IndexedState state;
    for (unsigned number = 1; number <= 300; ++number) {
        auto record = std::make_shared<AssetRecord>();
        record->id = fixed_id(number);
        record->asset_class = number % 2 == 0 ? AssetClass::Server : AssetClass::Switch;
        record->serial_identity = serial("Acme", "IDX-" + std::to_string(number));
        (void)state.insert(std::move(record));
    }
    for (int round = 0; round < 20; ++round) {
        const IndexCache cache{};
        std::vector<const SecondaryIndices*> answers(6, nullptr);
        std::vector<std::thread> readers;
        for (std::size_t reader = 0; reader < answers.size(); ++reader) {
            readers.emplace_back([&cache, &state, &answers, reader]() {
                answers[reader] = &cache.get(state, TransactionSequence(5));
            });
        }
        for (std::thread& reader : readers) {
            reader.join();
        }
        for (const SecondaryIndices* answer : answers) {
            AR_REQUIRE_CHECK(answer == answers.front());
        }
        AR_CHECK(answers.front()->by_class.at(AssetClass::Server).size() == 150);
        AR_CHECK(answers.front()->unowned.size() == 300);
    }
}
