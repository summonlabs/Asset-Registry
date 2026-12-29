// Copyright 2026 Summon Software Labs
// SPDX-License-Identifier: Apache-2.0
//
// Contract of the interchange document: the export is complete and canonical, the reader
// refuses everything the document contract does not allow, and an import batch applies what
// the document says under the same rules as a live mutation.

#include <algorithm>
#include <cstdint>
#include <exception>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "asset_registry/export.hpp"
#include "json_parse.hpp"
#include "test_harness.hpp"
#include "test_support.hpp"

using namespace asset_registry;
using namespace asset_test;

namespace {

using internal::JsonValue;

[[nodiscard]] AssetId fixed_id(unsigned number) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string text = "00000000-0000-4000-8000-000000000000";
    for (std::size_t index = text.size(); number != 0; number /= 16U) {
        text[--index] = kDigits[number % 16U];
    }
    return AssetId::parse(text).value();
}

[[nodiscard]] ImportedAsset imported(unsigned number, std::string_view serial_number) {
    ImportedAsset record;
    record.id = fixed_id(number);
    record.asset_class = AssetClass::Server;
    record.serial_identity = serial("Acme", serial_number);
    record.metadata.display_name = "asset-" + std::to_string(number);
    record.state.lifecycle = LifecycleState::Planned;
    record.state.installation = InstallationState::Unknown;
    return record;
}

[[nodiscard]] ImportedAsset retired(unsigned number, std::string_view serial_number) {
    ImportedAsset record = imported(number, serial_number);
    record.state.lifecycle = LifecycleState::Decommissioned;
    record.state.installation = InstallationState::Removed;
    return record;
}

[[nodiscard]] Outcome<ImportReport> import_batch(OpenRegistry& context, const std::vector<ImportedAsset>& records,
                                          ImportConflictPolicy conflict = ImportConflictPolicy::Reject) {
    ImportOptions options;
    options.conflict = conflict;
    return context.registry->import_assets(context.session, context.session.advance(), records, options);
}

[[nodiscard]] bool books_close(const ImportReport& report) {
    return report.records_seen == report.records_registered + report.records_updated + report.records_skipped +
                                      report.records_rejected();
}

[[nodiscard]] std::string export_text(const AssetRegistry& registry, ExportFormat format = ExportFormat::CanonicalJson,
                                      std::uint32_t indent = 0) {
    ExportOptions options;
    options.format = format;
    options.indent = indent;
    ExportReport report;
    auto document = registry.export_document(options, report);
    AR_CHECK(document.has_value());
    return document.has_value() ? document.value() : std::string();
}

/// An inventory that uses every member of the document: labels, all reference kinds, a
/// replacement link with a note, a reused identity with a closed incarnation, and text that
/// needs escaping.
[[nodiscard]] OpenRegistry full_inventory() {
    RegistryPolicy policy;
    policy.identity_reuse = IdentityReusePolicy::AllowAfterTerminal;
    auto context = detached_registry(policy);
    AssetRegistry& registry = *context.registry;
    RegisterAssetRequest first = make_request("first", AssetClass::Server, "Acme \"Compute\"", "SN\\1");
    first.id = fixed_id(1);
    first.serial_identity = serial("Acme \"Compute\"", "SN\\1", "R2 \xE6\x9C\xBA");
    first.metadata.owner = owner("org.example.platform");
    first.metadata.site = location("site-a");
    first.metadata.notes = "line one\nline two\r\n\"quoted\" \\ \xE2\x80\xA8 \xF0\x9F\x9A\x80";
    first.metadata.labels = {{"tier", "gold"}, {"empty", ""}, {"note", "a\"b\\c"}};
    first.references = {
        capability_ref("asi:accelerator.scheduling", ReferenceEvidence::Verified),
        Reference::location(location("site-a.hall-2"), ReferenceEvidence::Stale),
        Reference::rack(rack("site-a.rack-3"), ReferenceEvidence::Unverified),
        Reference::external_object(ExternalObjectReference::create("fabric-path", "p-1").value(),
                                   ReferenceEvidence::Verified)};
    AR_CHECK(registry.register_asset(context.session, context.session.advance("first-key", "why \"so\""), first).has_value());
    AR_CHECK(registry
                 .transition_lifecycle(context.session, context.session.advance(), first.id, std::nullopt,
                                       LifecycleState::Decommissioned)
                 .has_value());
    AR_CHECK(registry
                 .reuse_identity(context.session, context.session.advance(), first.id, std::nullopt,
                                 serial("Acme", "SN-2"), AssetClass::Switch)
                 .has_value());
    RegisterAssetRequest old_unit = make_request("old", AssetClass::Server, "Acme", "SN-3");
    old_unit.id = fixed_id(2);
    AR_CHECK(registry.register_asset(context.session, context.session.advance(), old_unit).has_value());
    AR_CHECK(registry
                 .transition_lifecycle(context.session, context.session.advance(), old_unit.id, std::nullopt,
                                       LifecycleState::Decommissioned)
                 .has_value());
    RegisterAssetRequest successor = make_request("new", AssetClass::Server, "Acme", "SN-4");
    successor.id = fixed_id(3);
    successor.supersedes = old_unit.id;
    successor.supersession_cause = ReplacementCause::WarrantyReturn;
    successor.supersession_note = "returned \"broken\"";
    AR_CHECK(registry.register_asset(context.session, context.session.advance(), successor).has_value());
    return context;
}

[[nodiscard]] std::string replaced(std::string text, std::string_view from, std::string_view to) {
    const std::size_t found = text.find(from);
    AR_CHECK_MSG(found != std::string::npos, std::string("not in the document: ") + std::string(from));
    if (found != std::string::npos) {
        text.replace(found, from.size(), to);
    }
    return text;
}

// --- comparison of a document element with a record, member by member ----------------------

[[nodiscard]] std::string text_of(const JsonValue& object, std::string_view name) {
    const JsonValue* value = object.find(name);
    return value != nullptr && value->kind == JsonValue::Kind::String ? value->text : std::string("<no text>");
}

[[nodiscard]] std::optional<std::string> optional_text(const JsonValue& object, std::string_view name) {
    const JsonValue* value = object.find(name);
    if (value == nullptr) {
        return std::string("<missing>");
    }
    return value->kind == JsonValue::Kind::String ? std::optional<std::string>(value->text) : std::nullopt;
}

[[nodiscard]] std::uint64_t number_of(const JsonValue& object, std::string_view name) {
    const JsonValue* value = object.find(name);
    AR_CHECK_MSG(value != nullptr && value->kind == JsonValue::Kind::UInt, std::string(name));
    return value == nullptr ? 0 : value->unsigned_value;
}

[[nodiscard]] std::optional<std::string> rendered(const std::optional<Timestamp>& time) {
    return time.has_value() ? std::optional<std::string>(time->to_rfc3339()) : std::nullopt;
}

void check_serial(const JsonValue* object, const SerialIdentity& identity) {
    AR_REQUIRE_CHECK(object != nullptr);
    AR_CHECK(object->members.size() == 3);
    AR_CHECK(text_of(*object, "manufacturer") == identity.manufacturer().name());
    AR_CHECK(text_of(*object, "serial") == identity.serial().text());
    AR_CHECK(optional_text(*object, "model") ==
             (identity.model().has_value() ? std::optional<std::string>(identity.model()->text()) : std::nullopt));
}

void check_metadata(const JsonValue* object, const AssetMetadata& metadata) {
    AR_REQUIRE_CHECK(object != nullptr);
    AR_CHECK(object->members.size() == 5);
    AR_CHECK(text_of(*object, "display_name") == metadata.display_name);
    AR_CHECK(optional_text(*object, "owner") ==
             (metadata.owner.has_value() ? std::optional<std::string>(metadata.owner->text()) : std::nullopt));
    AR_CHECK(optional_text(*object, "site") ==
             (metadata.site.has_value() ? std::optional<std::string>(metadata.site->text()) : std::nullopt));
    AR_CHECK(text_of(*object, "notes") == metadata.notes);
    const JsonValue* labels = object->find("labels");
    AR_REQUIRE_CHECK(labels != nullptr && labels->elements.size() == metadata.labels.size());
    for (std::size_t index = 0; index < metadata.labels.size(); ++index) {
        AR_CHECK(text_of(*labels->elements[index], "key") == metadata.labels[index].first);
        AR_CHECK(text_of(*labels->elements[index], "value") == metadata.labels[index].second);
    }
}

void check_references(const JsonValue* array, const std::vector<Reference>& references) {
    AR_REQUIRE_CHECK(array != nullptr && array->elements.size() == references.size());
    for (std::size_t index = 0; index < references.size(); ++index) {
        const JsonValue& element = *array->elements[index];
        AR_CHECK(text_of(element, "kind") == references[index].kind_token());
        AR_CHECK(text_of(element, "evidence") == to_string(references[index].evidence()));
        AR_CHECK(references[index].canonical().find(text_of(element, "target").substr(0, 3)) != std::string::npos);
    }
}

void check_state(const JsonValue* object, const AssetState& state) {
    AR_REQUIRE_CHECK(object != nullptr);
    AR_CHECK(text_of(*object, "lifecycle") == to_string(state.lifecycle));
    AR_CHECK(text_of(*object, "installation") == to_string(state.installation));
}

void check_element(const JsonValue& element, const AssetView& view) {
    AR_CHECK(element.members.size() == 13);
    AR_CHECK(text_of(element, "asset_id") == view.id.to_string());
    AR_CHECK(text_of(element, "asset_class") == to_string(view.asset_class));
    AR_CHECK(number_of(element, "generation") == view.generation.value());
    AR_CHECK(number_of(element, "revision") == view.revision.value());
    AR_CHECK(number_of(element, "last_sequence") == view.last_sequence.value());
    AR_CHECK(text_of(element, "serial_key") == view.serial_identity.canonical_key());
    check_serial(element.find("serial_identity"), view.serial_identity);
    check_metadata(element.find("metadata"), view.metadata);
    check_references(element.find("references"), view.references);
    check_state(element.find("state"), view.state);
    const JsonValue* supersedes = element.find("supersedes");
    AR_REQUIRE_CHECK(supersedes != nullptr);
    AR_CHECK((supersedes->kind == JsonValue::Kind::Object) == view.supersedes.has_value());
    if (view.supersedes.has_value()) {
        AR_CHECK(text_of(*supersedes, "asset_id") == view.supersedes->predecessor.to_string());
        AR_CHECK(number_of(*supersedes, "generation") == view.supersedes->predecessor_generation.value());
        AR_CHECK(number_of(*supersedes, "final_revision") == view.supersedes->predecessor_final_revision.value());
        AR_CHECK(text_of(*supersedes, "cause") == to_string(view.supersedes->cause));
        AR_CHECK(number_of(*supersedes, "linked_at") == view.supersedes->linked_at.value());
        AR_CHECK(text_of(*supersedes, "note") == view.supersedes->note);
    }
    const JsonValue* provenance = element.find("provenance");
    AR_REQUIRE_CHECK(provenance != nullptr && provenance->elements.size() == view.provenance->size());
    for (std::size_t index = 0; index < view.provenance->size(); ++index) {
        const JsonValue& step = *provenance->elements[index];
        const ProvenanceStep& expected = (*view.provenance)[index];
        AR_CHECK(step.members.size() == 9);
        AR_CHECK(number_of(step, "sequence") == expected.sequence.value());
        AR_CHECK(number_of(step, "epoch") == expected.epoch.value());
        AR_CHECK(number_of(step, "revision") == expected.revision.value());
        AR_CHECK(text_of(step, "action") == to_string(expected.action));
        AR_CHECK(text_of(step, "origin") == to_string(expected.origin));
        AR_CHECK(text_of(step, "actor") == expected.actor.to_string());
        AR_CHECK(optional_text(step, "recorded_at") == rendered(expected.recorded_at));
        AR_CHECK(text_of(step, "reason") == expected.reason);
        AR_CHECK(text_of(step, "change") == expected.change);
    }
    const JsonValue* history = element.find("history");
    AR_REQUIRE_CHECK(history != nullptr && history->elements.size() == view.history->size());
    for (std::size_t index = 0; index < view.history->size(); ++index) {
        const JsonValue& entry = *history->elements[index];
        const AssetIncarnation& expected = (*view.history)[index];
        AR_CHECK(entry.members.size() == 9);
        AR_CHECK(number_of(entry, "generation") == expected.generation.value());
        AR_CHECK(text_of(entry, "asset_class") == to_string(expected.asset_class));
        AR_CHECK(number_of(entry, "final_revision") == expected.final_revision.value());
        AR_CHECK(number_of(entry, "closed_at") == expected.closed_at.value());
        AR_CHECK(optional_text(entry, "closed_time") == rendered(expected.closed_time));
        check_serial(entry.find("serial_identity"), expected.serial_identity);
        check_metadata(entry.find("metadata"), expected.metadata);
        check_references(entry.find("references"), expected.references);
        check_state(entry.find("state"), expected.state);
    }
}

}  // namespace

// --- the document ----------------------------------------------------------------------------

AR_TEST(contract, every_field_of_every_record_is_in_the_canonical_document) {
    auto context = full_inventory();
    const Snapshot snapshot = context.registry->snapshot();
    for (const std::uint32_t indent : {0U, 2U, 16U}) {
        const std::string text = export_text(*context.registry, ExportFormat::CanonicalJson, indent);
        AR_REQUIRE_OK(root, internal::parse_json(text, 64, 100000));
        AR_CHECK(number_of(*root, "schema_version") == kExportSchemaVersion);
        AR_CHECK(number_of(*root, "registry_epoch") == snapshot.epoch().value());
        AR_CHECK(number_of(*root, "published_sequence") == snapshot.published_sequence().value());
        AR_CHECK(number_of(*root, "asset_count") == snapshot.size());
        AR_CHECK(text_of(*root, "policy_fingerprint") == snapshot.policy().to_canonical_string());
        const JsonValue* assets = root->find("assets");
        AR_REQUIRE_CHECK(assets != nullptr && assets->elements.size() == snapshot.size());
        const std::vector<AssetId> ids = snapshot.ids();
        for (std::size_t index = 0; index < ids.size(); ++index) {
            AR_REQUIRE_PRESENT(view, snapshot.find(ids[index]));
            check_element(*assets->elements[index], view);
        }
    }
}

AR_TEST(contract, every_export_format_is_read_back_with_the_same_records) {
    auto context = full_inventory();
    const RegistryLimits bounds = default_limits();
    AR_REQUIRE_OK(canonical, parse_import_json(export_text(*context.registry), bounds));
    AR_REQUIRE_OK(compact, parse_import_json(export_text(*context.registry, ExportFormat::CompactJson, 3), bounds));
    const std::string lines = export_text(*context.registry, ExportFormat::NewlineDelimitedJson);
    std::vector<ImportedAsset> streamed;
    for (std::size_t start = 0; start < lines.size();) {
        const std::size_t end = lines.find('\n', start);
        AR_REQUIRE_CHECK(end != std::string::npos);
        AR_REQUIRE_OK(record, parse_import_asset_json(std::string_view(lines).substr(start, end - start), bounds));
        streamed.push_back(record);
        start = end + 1;
    }
    AR_REQUIRE_CHECK(canonical.size() == 3 && compact.size() == 3 && streamed.size() == 3);
    const Snapshot snapshot = context.registry->snapshot();
    for (std::size_t index = 0; index < canonical.size(); ++index) {
        for (const ImportedAsset* record : {&canonical[index], &compact[index], &streamed[index]}) {
            AR_REQUIRE_PRESENT(view, snapshot.find(record->id));
            AR_CHECK(record->metadata == view.metadata);
            AR_CHECK(record->state == view.state);
            AR_CHECK(record->asset_class == view.asset_class);
            AR_CHECK(record->serial_identity.to_string() == view.serial_identity.to_string());
            AR_CHECK(record->supersedes.has_value() == view.supersedes.has_value());
            AR_REQUIRE_CHECK(record->references.size() == view.references.size());
            for (std::size_t position = 0; position < view.references.size(); ++position) {
                AR_CHECK(record->references[position] == view.references[position]);
                AR_CHECK(record->references[position].evidence() == view.references[position].evidence());
            }
        }
    }
}

AR_TEST(contract, a_restored_inventory_exports_the_same_document_again) {
    auto source = full_inventory();
    const auto restore = [](const std::string& document) {
        // One writer name, so the documents can only differ in what the import made of them.
        auto target = detached_registry(default_policy(), default_limits(), "restore");
        auto parsed = parse_import_json(document, default_limits());
        AR_CHECK(parsed.has_value());
        if (parsed.has_value()) {
            const auto report = import_batch(target, parsed.value());
            AR_CHECK(report.has_value() && report.value().records_registered == 3);
        }
        return export_text(*target.registry);
    };
    const std::string first = restore(export_text(*source.registry));
    const std::string second = restore(first);
    AR_CHECK(first == second);
    AR_CHECK(first.find("SN-4") != std::string::npos);
}

AR_TEST(contract, unknown_members_are_refused_at_every_level) {
    auto context = full_inventory();
    const std::string document = export_text(*context.registry);
    const RegistryLimits bounds = default_limits();
    AR_REQUIRE_CHECK(parse_import_json(document, bounds).has_value());
    // Each anchor is the first member of one kind of object.
    for (const std::string_view anchor :
         {"\"document\":", "\"schema_version\":", "\"asset_id\":", "\"manufacturer\":", "\"display_name\":",
          "\"key\":", "\"lifecycle\":", "\"kind\":", "\"cause\":", "\"sequence\":", "\"action\":", "\"final_revision\":",
          "\"closed_at\":"}) {
        const std::string changed = replaced(document, anchor, "\"surprise\":1," + std::string(anchor));
        const auto refused = parse_import_json(changed, bounds);
        AR_CHECK_MSG(!refused.has_value(), std::string(anchor));
        if (!refused.has_value()) {
            AR_CHECK(refused.code() == ErrorCode::ImportRecordInvalid);
            AR_CHECK_MSG(refused.error().message().find("surprise") != std::string::npos, refused.error().message());
        }
    }
}

AR_TEST(contract, members_an_import_does_not_apply_are_validated_as_well) {
    auto context = full_inventory();
    const std::string document = export_text(*context.registry);
    const RegistryLimits bounds = default_limits();
    AR_REQUIRE_CHECK(parse_import_json(document, bounds).has_value());
    const std::pair<std::string_view, std::string_view> changes[] = {
        {"\"registry_epoch\":", "\"registry_epoch\":\"x\",\"ignored\":"},
        {"\"asset_count\":3", "\"asset_count\":4"},
        {"\"asset_count\":3", "\"asset_count\":\"3\""},
        {"\"policy_fingerprint\":\"", "\"policy_fingerprint\":7,\"ignored\":\""},
        {"\"generation\":2", "\"generation\":\"2\""},
        {"\"revision\":3", "\"revision\":-3"},
        {"\"last_sequence\":3", "\"last_sequence\":null"},
        {"\"action\":\"registered\"", "\"action\":\"invented\""},
        {"\"origin\":\"api_mutation\"", "\"origin\":\"rumour\""},
        {"\"recorded_at\":\"", "\"recorded_at\":\"x"},
        {"\"closed_time\":\"", "\"closed_time\":\"x"},
        {"\"cause\":\"warranty_return\"", "\"cause\":\"warranty\""},
        {"\"linked_at\":", "\"linked_at\":true,\"ignored\":"},
        {"\"note\":\"returned", "\"note\":[],\"ignored\":\"returned"},
        {"\"history\":[]", "\"history\":17"},
        {"\"final_revision\":2", "\"final_revision\":false"},
        {"\"evidence\":\"stale\"", "\"evidence\":\"fresh\""}};
    for (const auto& change : changes) {
        const auto refused = parse_import_json(replaced(document, change.first, change.second), bounds);
        AR_CHECK_MSG(!refused.has_value(), std::string(change.second));
    }
    for (const std::string_view provenance : {"17", "[17]", "[{\"sequence\":-1}]", "{}"}) {
        const std::string object =
            "{\"asset_id\":\"00000000-0000-4000-8000-00000000000a\",\"asset_class\":\"server\","
            "\"serial_identity\":{\"manufacturer\":\"Acme\",\"serial\":\"ONE-1\"},\"metadata\":{\"display_name\":\"one\"},"
            "\"state\":{\"lifecycle\":\"planned\",\"installation\":\"unknown\"},\"provenance\":" +
            std::string(provenance) + "}";
        AR_CHECK_MSG(!parse_import_asset_json(object, bounds).has_value(), object);
    }
}

AR_TEST(contract, the_event_time_of_a_document_reaches_the_record) {
    const auto object = [](std::string_view time) {
        return "{\"asset_id\":\"00000000-0000-4000-8000-00000000000a\",\"asset_class\":\"server\","
               "\"serial_identity\":{\"manufacturer\":\"Acme\",\"serial\":\"ONE-1\"},\"metadata\":{\"display_name\":"
               "\"one\"},\"state\":{\"lifecycle\":\"planned\",\"installation\":\"unknown\"},\"observed_at\":" +
               std::string(time) + "}";
    };
    const RegistryLimits bounds = default_limits();
    for (const std::string_view time :
         {"1969-12-31T23:59:59.999999999Z", "2026-02-28T12:00:00Z", "1677-09-21T00:12:43.145224193Z"}) {
        AR_REQUIRE_OK(record, parse_import_asset_json(object("\"" + std::string(time) + "\""), bounds));
        AR_REQUIRE_CHECK(record.observed_at.has_value());
        AR_CHECK(record.observed_at->to_rfc3339() == time);
    }
    AR_REQUIRE_OK(absent, parse_import_asset_json(object("null"), bounds));
    AR_CHECK(!absent.observed_at.has_value());
    for (const std::string_view time : {"7", "true", "\"\"", "\"2026-02-30T12:00:00Z\"", "\"2026-02-28T12:00:00+01:00\""}) {
        AR_CHECK_MSG(!parse_import_asset_json(object(time), bounds).has_value(), std::string(time));
    }
}

AR_TEST(contract, a_record_within_its_bounds_is_admitted_whatever_the_batch_bound) {
    // A long provenance history is one record; neither the single record reader nor a small
    // batch bound may refuse it for the number of values it carries.
    auto context = detached_registry();
    AR_REQUIRE_CHECK(context.registry
                         ->register_asset(context.session, context.session.advance(),
                                          make_request("long", AssetClass::Server, "Acme", "LONG-1"))
                         .has_value());
    for (int step = 0; step < 450; ++step) {
        MetadataPatch patch;
        patch.notes = "note " + std::to_string(step);
        AR_REQUIRE_CHECK(context.registry
                             ->update_metadata(context.session, context.session.advance(), asset_id_for("long"),
                                               std::nullopt, patch)
                             .has_value());
    }
    const std::string document = export_text(*context.registry);
    const std::string_view opening = "\"assets\":[";
    const std::size_t start = document.find(opening) + opening.size();
    const std::string element = document.substr(start, document.rfind("]}") - start);
    AR_REQUIRE_OK(single, parse_import_asset_json(element, default_limits()));
    AR_CHECK(single.id == asset_id_for("long"));
    RegistryLimits tight = default_limits();
    tight.max_import_records = 1;
    AR_REQUIRE_OK(batch, parse_import_json(document, tight));
    AR_CHECK(batch.size() == 1);
}

AR_TEST(contract, damage_at_every_byte_of_a_document_never_escapes_as_an_exception) {
    auto context = full_inventory();
    const std::string document = export_text(*context.registry, ExportFormat::CompactJson);
    const RegistryLimits bounds = default_limits();
    for (std::size_t length = 0; length + 1 < document.size(); ++length) {
        const auto parsed = parse_import_json(std::string_view(document).substr(0, length), bounds);
        AR_CHECK_MSG(!parsed.has_value(), std::to_string(length));
    }
    std::string damaged = document;
    for (std::size_t index = 0; index < document.size(); ++index) {
        for (const char value : {'\0', '"', '\\', '0', '9', 'e', '-', '{', ']', ',', '\x7F', '\xC3', '\xFF'}) {
            damaged[index] = value;
            try {
                const auto parsed = parse_import_json(damaged, bounds);
                if (!parsed.has_value()) {
                    AR_CHECK(parsed.code() == ErrorCode::ImportRecordInvalid ||
                             parsed.code() == ErrorCode::ImportFormatUnsupported);
                }
            } catch (const std::exception& error) {
                AR_CHECK_MSG(false, "byte " + std::to_string(index) + ": " + error.what());
            }
        }
        damaged[index] = document[index];
    }
}

AR_TEST(contract, an_export_is_never_cut_silently) {
    auto context = full_inventory();
    ExportOptions options;
    options.max_records = 2;
    ExportReport report;
    AR_REQUIRE_ERROR(error, context.registry->export_document(options, report), ErrorCode::CapacityExceeded);
    options.max_records = 3;
    AR_REQUIRE_OK(whole, context.registry->export_document(options, report));
    AR_CHECK(report.records_exported == 3 && report.bytes_written == whole.size());
    options.trailing_newline = false;
    AR_REQUIRE_OK(bare, context.registry->export_document(options, report));
    AR_CHECK(bare + "\n" == whole);
}

// --- the import ------------------------------------------------------------------------------

AR_TEST(contract, a_replacement_may_precede_its_predecessor_in_the_document) {
    // The export is ordered by identity, so a replacement with the lower identity comes first.
    auto source = detached_registry();
    AR_REQUIRE_OK(seeded, import_batch(source, {retired(9, "PRE-9")}));
    AR_CHECK(seeded.records_registered == 1);
    ImportedAsset middle = retired(5, "PRE-5");
    middle.supersedes = fixed_id(9);
    middle.supersession_cause = ReplacementCause::Upgrade;
    AR_REQUIRE_OK(second, import_batch(source, {middle}));
    AR_CHECK(second.records_registered == 1);
    ImportedAsset newest = imported(1, "PRE-1");
    newest.supersedes = fixed_id(5);
    AR_REQUIRE_OK(third, import_batch(source, {newest}));
    AR_CHECK(third.records_registered == 1);

    AR_REQUIRE_OK(records, parse_import_json(export_text(*source.registry), default_limits()));
    auto target = detached_registry();
    AR_REQUIRE_OK(report, import_batch(target, records));
    AR_CHECK(report.records_registered == 3);
    AR_CHECK(report.records_rejected() == 0);
    AR_REQUIRE_OK(chain, target.registry->snapshot().lineage(fixed_id(1)));
    AR_CHECK(chain.predecessors == (std::vector<AssetId>{fixed_id(5), fixed_id(9)}));
    AR_CHECK(target.registry->snapshot().find(fixed_id(5))->supersedes->cause == ReplacementCause::Upgrade);
    AR_CHECK(target.registry->snapshot().audit_conflicts().clean());
}

AR_TEST(contract, a_replacement_that_keeps_the_serial_is_restored) {
    RegistryPolicy policy;
    policy.serial_collision = SerialCollisionPolicy::AllowReplacementOfTerminal;
    const ImportedAsset old_unit = retired(9, "KEEP-1");
    ImportedAsset successor = imported(1, "KEEP-1");
    successor.supersedes = fixed_id(9);
    auto context = detached_registry(policy);
    AR_REQUIRE_OK(report, import_batch(context, {successor, old_unit}));
    AR_CHECK(report.records_registered == 2);
    AR_CHECK(context.registry->snapshot().find_by_serial(serial("Acme", "KEEP-1")) == fixed_id(1));
    AR_CHECK(context.registry->snapshot().audit_conflicts().clean());
    // The serial belongs to a live asset now, and the default policy never shares one.
    ImportedAsset third = imported(5, "KEEP-1");
    third.supersedes = fixed_id(9);
    AR_REQUIRE_OK(refused, import_batch(context, {third}));
    AR_CHECK(refused.records_rejected() == 1);
    auto strict = detached_registry();
    AR_REQUIRE_OK(split, import_batch(strict, {successor, old_unit}));
    AR_CHECK(split.records_registered == 1 && split.records_rejected() == 1);
}

AR_TEST(contract, a_batch_that_links_in_a_circle_or_to_nothing_is_refused_record_by_record) {
    auto context = detached_registry();
    ImportedAsset one = retired(1, "CIR-1");
    one.supersedes = fixed_id(2);
    ImportedAsset two = retired(2, "CIR-2");
    two.supersedes = fixed_id(1);
    ImportedAsset missing = imported(3, "CIR-3");
    missing.supersedes = fixed_id(77);
    const ImportedAsset good = imported(4, "CIR-4");
    AR_REQUIRE_OK(report, import_batch(context, {one, two, missing, good}));
    AR_CHECK(report.records_registered == 1);
    AR_REQUIRE_CHECK(report.records_rejected() == 3);
    for (std::size_t index = 0; index < 3; ++index) {
        AR_CHECK(report.rejections[index].record_index == index);
        AR_CHECK(report.rejections[index].code == ErrorCode::AssetNotFound ||
                 report.rejections[index].code == ErrorCode::ReplacementCycleDetected);
    }
    AR_CHECK(books_close(report));
    AR_CHECK(context.registry->snapshot().ids() == (std::vector<AssetId>{fixed_id(4)}));
}

AR_TEST(contract, an_import_cannot_close_a_replacement_cycle) {
    auto context = detached_registry();
    RegisterAssetRequest claim = make_request("claim", AssetClass::Server, "Acme", "CYC-1");
    claim.id = fixed_id(1);
    claim.supersedes = fixed_id(2);
    claim.allow_dangling_predecessor = true;
    AR_REQUIRE_CHECK(
        context.registry->register_asset(context.session, context.session.advance(), claim).has_value());
    AR_REQUIRE_CHECK(context.registry
                         ->transition_lifecycle(context.session, context.session.advance(), fixed_id(1), std::nullopt,
                                                LifecycleState::Decommissioned)
                         .has_value());
    ImportedAsset closing = imported(2, "CYC-2");
    closing.supersedes = fixed_id(1);
    AR_REQUIRE_OK(report, import_batch(context, {closing}));
    AR_REQUIRE_CHECK(report.records_rejected() == 1);
    AR_CHECK(report.rejections.front().code == ErrorCode::ReplacementCycleDetected);
    AR_CHECK(context.registry->snapshot().size() == 1);
}

AR_TEST(contract, an_import_supersedes_only_retired_assets) {
    auto context = detached_registry();
    AR_REQUIRE_OK(seeded, import_batch(context, {imported(1, "TRM-1")}));
    AR_CHECK(seeded.records_registered == 1);
    ImportedAsset successor = imported(2, "TRM-2");
    successor.supersedes = fixed_id(1);
    AR_REQUIRE_OK(report, import_batch(context, {successor}));
    AR_REQUIRE_CHECK(report.records_rejected() == 1);
    AR_CHECK(report.rejections.front().code == ErrorCode::LifecycleInvariantViolation);
    AR_CHECK(context.registry->snapshot().size() == 1);
}

AR_TEST(contract, an_update_applies_every_difference_of_the_canonical_rendering) {
    auto context = detached_registry();
    ImportedAsset record = imported(1, "DIF-1");
    record.references = {capability_ref("asi:a", ReferenceEvidence::Unverified)};
    AR_REQUIRE_OK(seeded, import_batch(context, {record}));
    AR_CHECK(seeded.records_registered == 1);

    ImportedAsset verified = record;
    verified.references = {capability_ref("asi:a", ReferenceEvidence::Verified)};
    AR_REQUIRE_OK(evidence, import_batch(context, {verified}, ImportConflictPolicy::UpdateExisting));
    AR_CHECK(evidence.records_updated == 1);
    AR_CHECK(context.registry->snapshot().find(fixed_id(1))->references.front().evidence() ==
             ReferenceEvidence::Verified);

    ImportedAsset modelled = verified;
    modelled.serial_identity = serial("Acme", "DIF-1", "R7");
    AR_REQUIRE_OK(model, import_batch(context, {modelled}, ImportConflictPolicy::UpdateExisting));
    AR_CHECK(model.records_updated == 1);
    AR_CHECK(context.registry->snapshot().find(fixed_id(1))->serial_identity.model().has_value());

    ImportedAsset spelled = modelled;
    spelled.serial_identity = serial("ACME", "dif-1", "R7");
    AR_REQUIRE_OK(spelling, import_batch(context, {spelled}, ImportConflictPolicy::UpdateExisting));
    AR_CHECK(spelling.records_updated == 1);
    AR_CHECK(context.registry->snapshot().find(fixed_id(1))->serial_identity.manufacturer().name() == "ACME");

    AR_REQUIRE_OK(again, import_batch(context, {spelled}, ImportConflictPolicy::UpdateExisting));
    AR_CHECK(again.records_skipped == 1 && !again.committed);
}

AR_TEST(contract, an_update_installs_the_replacement_link_of_the_document) {
    auto context = detached_registry();
    AR_REQUIRE_OK(seeded, import_batch(context, {retired(1, "LNK-1"), retired(2, "LNK-2"), imported(3, "LNK-3")}));
    AR_CHECK(seeded.records_registered == 3);
    ImportedAsset linked = imported(3, "LNK-3");
    linked.supersedes = fixed_id(1);
    linked.supersession_cause = ReplacementCause::Failure;
    AR_REQUIRE_OK(report, import_batch(context, {linked}, ImportConflictPolicy::UpdateExisting));
    AR_CHECK(report.records_updated == 1);
    AR_CHECK(context.registry->snapshot().predecessor_of(fixed_id(3)) == fixed_id(1));
    // The same document again changes nothing, and another predecessor is a conflict.
    AR_REQUIRE_OK(again, import_batch(context, {linked}, ImportConflictPolicy::UpdateExisting));
    AR_CHECK(again.records_skipped == 1);
    linked.supersedes = fixed_id(2);
    AR_REQUIRE_OK(other, import_batch(context, {linked}, ImportConflictPolicy::UpdateExisting));
    AR_CHECK(other.records_rejected() == 1);
    AR_CHECK(context.registry->snapshot().predecessor_of(fixed_id(3)) == fixed_id(1));
}

AR_TEST(contract, one_batch_never_gives_one_serial_to_two_assets) {
    auto context = detached_registry();
    AR_REQUIRE_OK(seeded, import_batch(context, {imported(1, "SER-1"), imported(2, "SER-2")}));
    AR_CHECK(seeded.records_registered == 2);
    // The update moves asset 1 to SER-9; the next record of the batch claims the same serial.
    AR_REQUIRE_OK(taken, import_batch(context, {imported(1, "SER-9"), imported(3, "SER-9")},
                               ImportConflictPolicy::UpdateExisting));
    AR_CHECK(taken.records_updated == 1);
    AR_CHECK(taken.records_registered == 0);
    AR_REQUIRE_CHECK(taken.records_rejected() == 1);
    AR_CHECK(taken.rejections.front().code == ErrorCode::DuplicateSerialIdentity);
    AR_REQUIRE_OK(moved, import_batch(context, {imported(1, "SER-8"), imported(2, "SER-8")},
                               ImportConflictPolicy::UpdateExisting));
    AR_CHECK(moved.records_updated == 1 && moved.records_rejected() == 1);
    AR_CHECK(context.registry->snapshot().audit_conflicts().duplicate_serial_keys.empty());
    // A serial that an earlier record of the batch gave up is free.
    AR_REQUIRE_OK(freed, import_batch(context, {imported(1, "SER-7"), imported(4, "SER-8")},
                               ImportConflictPolicy::UpdateExisting));
    AR_CHECK(freed.records_updated == 1 && freed.records_registered == 1);
    AR_CHECK(context.registry->snapshot().find_by_serial(serial("Acme", "SER-8")) == fixed_id(4));
}

AR_TEST(contract, an_unusable_update_costs_one_record_and_not_the_batch) {
    auto context = detached_registry();
    AR_REQUIRE_OK(seeded, import_batch(context, {imported(1, "BAD-1"), imported(2, "BAD-2")}));
    AR_CHECK(seeded.records_registered == 2);
    ImportedAsset label = imported(1, "BAD-1");
    label.metadata.labels = {{"BAD KEY", "x"}};
    ImportedAsset notes = imported(2, "BAD-2");
    notes.metadata.notes = std::string(limits::kMaxNotesBytes + 1, 'n');
    AR_REQUIRE_OK(report, import_batch(context, {label, notes, imported(3, "BAD-3")}, ImportConflictPolicy::UpdateExisting));
    AR_CHECK(report.records_registered == 1);
    AR_CHECK(report.records_updated == 0);
    AR_REQUIRE_CHECK(report.records_rejected() == 2);
    AR_CHECK(report.rejections[0].record_index == 0 && report.rejections[1].record_index == 1);
    AR_CHECK(books_close(report));
    AR_CHECK(context.registry->snapshot().find(fixed_id(1))->metadata.labels.empty());
}

AR_TEST(contract, an_import_does_not_revive_a_retired_asset) {
    auto context = detached_registry();
    AR_REQUIRE_OK(seeded, import_batch(context, {retired(1, "REV-1")}));
    AR_CHECK(seeded.records_registered == 1);
    ImportedAsset active = imported(1, "REV-1");
    active.state.lifecycle = LifecycleState::Active;
    active.state.installation = InstallationState::Installed;
    AR_REQUIRE_OK(report, import_batch(context, {active}, ImportConflictPolicy::UpdateExisting));
    AR_CHECK(report.records_updated == 0);
    AR_CHECK(report.records_rejected() == 1);
    AR_CHECK(context.registry->snapshot().find(fixed_id(1))->is_terminal());
    // The one step a retired asset may still take is disposal.
    ImportedAsset disposed = retired(1, "REV-1");
    disposed.state.lifecycle = LifecycleState::Disposed;
    AR_REQUIRE_OK(allowed, import_batch(context, {disposed}, ImportConflictPolicy::UpdateExisting));
    AR_CHECK(allowed.records_updated == 1);
}

AR_TEST(contract, an_imported_record_never_carries_an_invented_time) {
    auto context = detached_registry();
    ImportedAsset timed = imported(1, "TIM-1");
    timed.observed_at = Timestamp(-5);
    const ImportedAsset untimed = imported(2, "TIM-2");
    AR_REQUIRE_OK(report, import_batch(context, {timed, untimed}));
    AR_CHECK(report.records_registered == 2);
    const Snapshot snapshot = context.registry->snapshot();
    AR_CHECK(snapshot.find(fixed_id(1))->provenance->front().recorded_at == std::optional<Timestamp>(Timestamp(-5)));
    AR_CHECK(!snapshot.find(fixed_id(2))->provenance->front().recorded_at.has_value());
}

AR_TEST(contract, a_replayed_import_names_the_sequence_it_was_published_at) {
    auto context = detached_registry();
    AR_REQUIRE_OK(seeded, import_batch(context, {imported(1, "RPL-1")}));
    AR_CHECK(seeded.committed);
    AR_REQUIRE_OK(more, import_batch(context, {imported(2, "RPL-2")}));
    AR_CHECK(more.committed);
    const MutationEnvelope envelope = context.session.advance("import-3", "batch");
    ImportedAsset record = imported(3, "RPL-3");
    record.observed_at = Timestamp(100);
    AR_REQUIRE_OK(first, context.registry->import_assets(context.session, envelope, {record}, ImportOptions{}));
    AR_CHECK(first.committed_sequence == context.registry->published_sequence());
    AR_REQUIRE_OK(replay, context.registry->import_assets(context.session, envelope, {record}, ImportOptions{}));
    AR_CHECK(replay.committed);
    AR_CHECK_MSG(replay.committed_sequence == first.committed_sequence, replay.committed_sequence.to_string());
    // Another event time is another request, so the key does not cover it.
    record.observed_at = Timestamp(200);
    AR_REQUIRE_ERROR(conflict, context.registry->import_assets(context.session, envelope, {record}, ImportOptions{}),
                     ErrorCode::IdempotencyConflict);
}

AR_TEST(contract, random_batches_close_their_books_and_follow_the_policy) {
    SeededRandom random(217100);
#if defined(__SANITIZE_ADDRESS__) || !defined(NDEBUG)
    constexpr int kBatches = 60;
#else
    constexpr int kBatches = 400;
#endif
    auto context = detached_registry();
    for (int batch = 0; batch < kBatches; ++batch) {
        std::vector<ImportedAsset> records;
        for (std::uint64_t count = 1 + random.below(6); count > 0; --count) {
            const auto number = static_cast<unsigned>(1 + random.below(40));
            ImportedAsset record = imported(number, "RND-" + std::to_string(random.below(60)));
            record.metadata.notes = "n" + std::to_string(random.below(3));
            if (random.below(8) == 0) {
                record.asset_class = AssetClass::Unknown;
            }
            records.push_back(record);
        }
        ImportOptions options;
        options.conflict = static_cast<ImportConflictPolicy>(random.below(3));
        options.on_error = random.below(3) == 0 ? ImportErrorPolicy::RejectBatch : ImportErrorPolicy::RejectRecord;
        const std::string before = export_text(*context.registry, ExportFormat::CompactJson);
        const std::uint64_t size_before = context.registry->snapshot().size();
        const auto outcome =
            context.registry->import_assets(context.session, context.session.advance(), records, options);
        const std::string after = export_text(*context.registry, ExportFormat::CompactJson);
        if (!outcome.has_value()) {
            AR_CHECK(options.on_error == ImportErrorPolicy::RejectBatch);
            AR_REQUIRE_CHECK(before == after);
            continue;
        }
        const ImportReport& report = outcome.value();
        AR_CHECK(report.records_seen == records.size());
        AR_REQUIRE_CHECK(books_close(report));
        AR_CHECK(options.conflict == ImportConflictPolicy::UpdateExisting || report.records_updated == 0);
        AR_CHECK(options.conflict != ImportConflictPolicy::Reject || report.records_skipped == 0);
        AR_CHECK(options.on_error == ImportErrorPolicy::RejectRecord || report.records_rejected() == 0);
        AR_CHECK(context.registry->snapshot().size() == size_before + report.records_registered);
        AR_CHECK(report.committed == (report.records_registered + report.records_updated > 0));
        AR_REQUIRE_CHECK(report.committed || before == after);
        AR_REQUIRE_CHECK(context.registry->snapshot().audit_conflicts().duplicate_serial_keys.empty());
    }
}
