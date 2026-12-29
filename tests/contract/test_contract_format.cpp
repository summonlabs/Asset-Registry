// Copyright 2026 Summon Software Labs
// SPDX-License-Identifier: Apache-2.0
//
// Contract of the durable format: one state has one spelling, whatever is written is read
// back equal, and whatever the reader refuses is never written.

#include <array>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "test_harness.hpp"
#include "test_support.hpp"

#include "asset_registry/asset_registry.hpp"
#include "crc32.hpp"
#include "store_format.hpp"
#include "tlv.hpp"

using namespace asset_registry;
using namespace asset_registry::internal;
using namespace asset_test;

namespace {

#if defined(NDEBUG) && !defined(__SANITIZE_ADDRESS__)
constexpr bool kFullRounds = true;
#else
constexpr bool kFullRounds = false;
#endif

constexpr std::uint64_t kBytes = 512ULL * 1024ULL * 1024ULL;

[[nodiscard]] std::string from_hex(std::string_view text) {
    const auto digit = [](char character) {
        return static_cast<unsigned>(character <= '9' ? character - '0' : character - 'a' + 10);
    };
    std::string bytes;
    for (std::size_t index = 0; index + 1 < text.size(); index += 2) {
        bytes.push_back(static_cast<char>(digit(text[index]) * 16U + digit(text[index + 1])));
    }
    return bytes;
}

[[nodiscard]] Outcome<StorePayload> decode(std::string_view bytes) {
    DecodeLimits decode_limits;
    decode_limits.limits = default_limits();
    decode_limits.max_bytes = kBytes;
    decode_limits.max_depth = default_limits().max_traversal_depth;
    // A buffer of exactly this size, so a read past the end is a read past an allocation.
    const std::vector<char> exact(bytes.begin(), bytes.end());
    return decode_store_payload(std::string_view(exact.data(), exact.size()), decode_limits);
}

[[nodiscard]] AssetId id_of(std::uint8_t first) {
    AssetId::bytes_type bytes{};
    for (std::size_t index = 0; index < bytes.size(); ++index) {
        bytes[index] = static_cast<std::uint8_t>(first + index);
    }
    return AssetId::from_bytes(bytes);
}

[[nodiscard]] ProvenanceStep step_of(std::uint64_t sequence, std::uint64_t revision, ProvenanceAction action) {
    ProvenanceStep step;
    step.sequence = TransactionSequence(sequence);
    step.epoch = RegistryEpoch(2);
    step.revision = AssetRevision(revision);
    step.action = action;
    step.origin = ProvenanceOrigin::ApiMutation;
    step.actor = ActorRef::writer(writer("writer-a"));
    step.recorded_at = Timestamp(1'700'000'000'000'000'001LL);
    step.reason = "reason";
    step.change = "change";
    return step;
}

/// The least a record carries: no optional member, every list empty but the provenance.
[[nodiscard]] AssetRecord plain_record(std::uint8_t first, std::uint64_t sequence) {
    AssetRecord record;
    record.id = id_of(first);
    record.asset_class = AssetClass::Switch;
    record.generation = AssetGeneration(1);
    record.revision = AssetRevision(1);
    record.last_sequence = TransactionSequence(sequence);
    record.serial_identity = serial("Plain Vendor", "P-" + std::to_string(first));
    record.metadata.display_name = "plain-" + std::to_string(first);
    record.state.lifecycle = LifecycleState::Planned;
    record.provenance.push_back(step_of(sequence, 1, ProvenanceAction::Registered));
    return record;
}

/// A record with every optional member and every kind of element.
[[nodiscard]] AssetRecord full_record() {
    AssetRecord record;
    record.id = id_of(0x10);
    record.asset_class = AssetClass::Server;
    record.generation = AssetGeneration(2);
    record.revision = AssetRevision(6);
    record.last_sequence = TransactionSequence(9);
    record.serial_identity = serial("Full Vendor", "F/1", "M1");
    record.metadata.display_name = "full";
    record.metadata.owner = owner("org.example.platform");
    record.metadata.site = location("site-a.hall-1");
    record.metadata.notes = "two\nlines";
    record.metadata.labels = {{"empty", ""}, {"tier", "gold"}};
    record.references = {
        capability_ref("asi:accelerator.scheduling", ReferenceEvidence::Verified),
        Reference::external_object(ExternalObjectReference::create("rack-unit", "3-5").value(),
                                   ReferenceEvidence::Stale),
        Reference::location(location("site-a.hall-1.room-1"), ReferenceEvidence::Unverified),
        Reference::rack(rack("site-a.r1"), ReferenceEvidence::Verified)};
    record.state.lifecycle = LifecycleState::Provisioned;
    record.state.installation = InstallationState::Staged;
    ReplacementLink link;
    link.predecessor = id_of(0x20);
    link.predecessor_generation = AssetGeneration(1);
    link.predecessor_final_revision = AssetRevision(300);
    link.cause = ReplacementCause::Upgrade;
    link.linked_at = TransactionSequence(9);
    link.note = "note";
    record.supersedes = link;
    record.provenance.push_back(step_of(7, 5, ProvenanceAction::IdentityReused));
    record.provenance.back().recorded_at.reset();
    record.provenance.push_back(step_of(9, 6, ProvenanceAction::ReplacementLinked));
    AssetIncarnation closed;
    closed.generation = AssetGeneration(1);
    closed.asset_class = AssetClass::PowerSupply;
    closed.serial_identity = serial("Full Vendor", "F/0", "M0");
    closed.metadata.display_name = "closed";
    closed.metadata.owner = owner("org.example.old");
    closed.metadata.site = location("site-b");
    closed.metadata.notes = "gone";
    closed.metadata.labels = {{"a", "1"}, {"b", "2"}};
    closed.references = {capability_ref("asi:accelerator"), capability_ref("asi:storage")};
    closed.state.lifecycle = LifecycleState::Disposed;
    closed.state.installation = InstallationState::Superseded;
    closed.final_revision = AssetRevision(4);
    closed.closed_at = TransactionSequence(7);
    closed.closed_time = Timestamp(1'600'000'000'000'000'000LL);
    record.history.push_back(closed);
    return record;
}

[[nodiscard]] StoredIdempotency outcome_of_kind(std::uint64_t sequence, StoredOutcomeKind kind) {
    StoredIdempotency outcome;
    outcome.sequence = MutationSequence(sequence);
    outcome.fingerprint.fill(static_cast<std::uint8_t>(sequence));
    outcome.key = "key-" + std::to_string(sequence);
    outcome.outcome_kind = kind;
    if (kind == StoredOutcomeKind::Error) {
        outcome.error_code = ErrorCode::StaleRevision;
        outcome.error_message = "the record moved on";
    } else {
        outcome.revision = 6;
    }
    if (kind == StoredOutcomeKind::RegisteredAsset) {
        outcome.asset = id_of(0x10);
    }
    return outcome;
}

void add(StorePayload& payload, AssetRecord record) {
    payload.records.push_back(std::make_shared<AssetRecord>(std::move(record)));
}

/// A state that uses every member of the format at least once.
[[nodiscard]] StorePayload full_payload() {
    StorePayload payload;
    payload.sequence = TransactionSequence(9);
    payload.epoch = RegistryEpoch(3);
    payload.limits = default_limits();
    payload.policy.serial_collision = SerialCollisionPolicy::AllowReplacementOfTerminal;
    payload.policy.identity_reuse = IdentityReusePolicy::AllowAfterTerminal;
    payload.last_writer = "writer-a";
    payload.predecessor_sequence = TransactionSequence(8);
    payload.predecessor_crc = 0xDEADBEEFU;
    add(payload, full_record());
    add(payload, plain_record(0x20, 3));
    StoredWriter first;
    first.writer = writer("writer-a");
    first.high_water = MutationSequence(400);
    first.low_water = MutationSequence(2);
    first.records = {outcome_of_kind(2, StoredOutcomeKind::Revision),
                     outcome_of_kind(5, StoredOutcomeKind::RegisteredAsset),
                     outcome_of_kind(300, StoredOutcomeKind::Error)};
    StoredWriter second;
    second.writer = writer("writer-b");
    second.high_water = MutationSequence(7);
    second.low_water = MutationSequence(8);
    payload.writers = {first, second};
    return payload;
}

// --- Comparison of every member --------------------------------------------

[[nodiscard]] bool same_step(const ProvenanceStep& left, const ProvenanceStep& right) {
    return left.sequence == right.sequence && left.epoch == right.epoch && left.revision == right.revision &&
           left.action == right.action && left.origin == right.origin && left.actor == right.actor &&
           left.recorded_at == right.recorded_at && left.reason == right.reason && left.change == right.change;
}

[[nodiscard]] bool same_references(const std::vector<Reference>& left, const std::vector<Reference>& right) {
    if (left.size() != right.size()) {
        return false;
    }
    for (std::size_t index = 0; index < left.size(); ++index) {
        if (left[index].canonical() != right[index].canonical() || left[index].evidence() != right[index].evidence()) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool same_incarnation(const AssetIncarnation& left, const AssetIncarnation& right) {
    return left.generation == right.generation && left.asset_class == right.asset_class &&
           left.serial_identity.to_string() == right.serial_identity.to_string() && left.metadata == right.metadata &&
           same_references(left.references, right.references) && left.state == right.state &&
           left.final_revision == right.final_revision && left.closed_at == right.closed_at &&
           left.closed_time == right.closed_time;
}

[[nodiscard]] bool same_link(const std::optional<ReplacementLink>& left, const std::optional<ReplacementLink>& right) {
    if (!left.has_value() || !right.has_value()) {
        return left.has_value() == right.has_value();
    }
    return left->predecessor == right->predecessor && left->predecessor_generation == right->predecessor_generation &&
           left->predecessor_final_revision == right->predecessor_final_revision && left->cause == right->cause &&
           left->linked_at == right->linked_at && left->note == right->note;
}

[[nodiscard]] bool same_record(const AssetRecord& left, const AssetRecord& right) {
    if (!(left.id == right.id && left.asset_class == right.asset_class && left.generation == right.generation &&
          left.revision == right.revision && left.last_sequence == right.last_sequence &&
          left.serial_identity.to_string() == right.serial_identity.to_string() && left.metadata == right.metadata &&
          same_references(left.references, right.references) && left.state == right.state &&
          same_link(left.supersedes, right.supersedes) && left.provenance.size() == right.provenance.size() &&
          left.history.size() == right.history.size())) {
        return false;
    }
    for (std::size_t index = 0; index < left.provenance.size(); ++index) {
        if (!same_step(left.provenance[index], right.provenance[index])) {
            return false;
        }
    }
    for (std::size_t index = 0; index < left.history.size(); ++index) {
        if (!same_incarnation(left.history[index], right.history[index])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool same_limits(const RegistryLimits& left, const RegistryLimits& right) {
    return left.max_assets == right.max_assets && left.max_references_per_asset == right.max_references_per_asset &&
           left.max_labels_per_asset == right.max_labels_per_asset &&
           left.max_label_value_bytes == right.max_label_value_bytes &&
           left.max_provenance_per_asset == right.max_provenance_per_asset &&
           left.max_generations_per_asset == right.max_generations_per_asset &&
           left.max_display_name_bytes == right.max_display_name_bytes &&
           left.max_document_bytes == right.max_document_bytes && left.max_import_records == right.max_import_records &&
           left.max_export_records == right.max_export_records && left.max_registry_bytes == right.max_registry_bytes &&
           left.max_idempotency_records_per_writer == right.max_idempotency_records_per_writer &&
           left.max_tracked_writers == right.max_tracked_writers &&
           left.max_orphan_temporaries == right.max_orphan_temporaries &&
           left.max_retained_generations == right.max_retained_generations &&
           left.max_traversal_depth == right.max_traversal_depth;
}

[[nodiscard]] bool same_payload(const StorePayload& left, const StorePayload& right) {
    if (!(left.sequence == right.sequence && left.epoch == right.epoch && left.policy == right.policy &&
          same_limits(left.limits, right.limits) && left.last_writer == right.last_writer &&
          left.predecessor_sequence == right.predecessor_sequence && left.predecessor_crc == right.predecessor_crc &&
          left.records.size() == right.records.size() && left.writers.size() == right.writers.size())) {
        return false;
    }
    for (std::size_t index = 0; index < left.records.size(); ++index) {
        if (!same_record(*left.records[index], *right.records[index])) {
            return false;
        }
    }
    for (std::size_t index = 0; index < left.writers.size(); ++index) {
        const StoredWriter& a = left.writers[index];
        const StoredWriter& b = right.writers[index];
        if (!(a.writer == b.writer && a.high_water == b.high_water && a.low_water == b.low_water &&
              a.records.size() == b.records.size())) {
            return false;
        }
        for (std::size_t inner = 0; inner < a.records.size(); ++inner) {
            const StoredIdempotency& x = a.records[inner];
            const StoredIdempotency& y = b.records[inner];
            if (!(x.sequence == y.sequence && x.fingerprint == y.fingerprint && x.key == y.key &&
                  x.outcome_kind == y.outcome_kind && x.revision == y.revision && x.asset == y.asset &&
                  x.error_code == y.error_code && x.error_message == y.error_message)) {
                return false;
            }
        }
    }
    return true;
}

/// Writes the state, reads it back, and compares every member.
void check_round_trip(const StorePayload& payload, const std::string& what) {
    const auto encoded = encode_store_payload(payload, kBytes);
    if (!encoded) {
        AR_CHECK_MSG(false, what + " was not written: " + encoded.error().to_string());
        return;
    }
    const auto decoded = decode(encoded.value());
    if (!decoded) {
        AR_CHECK_MSG(false, what + " was not read back: " + decoded.error().to_string());
        return;
    }
    AR_CHECK_MSG(same_payload(payload, decoded.value()), what + " was read back as another state");
}

/// Empty when the bytes are refused, or accepted as the one spelling of what they say.
[[nodiscard]] std::string second_spelling(const std::string& bytes) {
    const auto decoded = decode(bytes);
    if (!decoded) {
        return {};
    }
    const auto encoded = encode_store_payload(decoded.value(), kBytes);
    if (!encoded) {
        return "accepted, but not written again: " + encoded.error().to_string();
    }
    return encoded.value() == bytes ? std::string() : std::string("accepted, but written in another form");
}

[[nodiscard]] bool refused_or_canonical(const std::string& bytes) {
    return second_spelling(bytes).empty();
}

// --- The payload as a tree ---------------------------------------------------

struct Element {
    std::uint64_t tag = 0;
    bool is_list = false;
    std::string bytes;
    std::vector<Element> children;
    /// Added to the number of children the list declares.
    std::int64_t count_error = 0;
    /// Bytes behind the last child, inside the declared length.
    std::string tail;
};

[[nodiscard]] bool is_list_tag(std::uint64_t value) {
    static const std::array<std::uint64_t, 21> kLists = {
        tag::kPayload,         tag::kPolicy,           tag::kPolicyConsistency,    tag::kLimits,
        tag::kRecords,         tag::kRecord,           tag::kRecordLabels,         tag::kLabel,
        tag::kRecordReferences, tag::kReference,       tag::kSupersedes,           tag::kRecordProvenance,
        tag::kProvenanceStep,  tag::kRecordHistory,    tag::kIncarnation,          tag::kIncarnationLabels,
        tag::kIncarnationReferences, tag::kWriters,    tag::kWriter,               tag::kWriterRecords,
        tag::kIdempotency};
    for (const std::uint64_t list : kLists) {
        if (list == value) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] std::uint64_t take_varint(std::string_view& rest) {
    std::uint64_t value = 0;
    for (unsigned shift = 0; !rest.empty(); shift += 7) {
        const auto octet = static_cast<std::uint8_t>(rest.front());
        rest.remove_prefix(1);
        value |= static_cast<std::uint64_t>(octet & 0x7FU) << shift;
        if ((octet & 0x80U) == 0U) {
            break;
        }
    }
    return value;
}

[[nodiscard]] std::string varint(std::uint64_t value) {
    std::string bytes;
    while (value >= 0x80U) {
        bytes.push_back(static_cast<char>(static_cast<std::uint8_t>((value & 0x7FU) | 0x80U)));
        value >>= 7U;
    }
    bytes.push_back(static_cast<char>(static_cast<std::uint8_t>(value)));
    return bytes;
}

[[nodiscard]] Element take_element(std::string_view& rest) {
    Element element;
    element.tag = take_varint(rest);
    const auto length = static_cast<std::size_t>(take_varint(rest));
    std::string_view body = rest.substr(0, length);
    rest.remove_prefix(body.size());
    element.is_list = is_list_tag(element.tag);
    if (!element.is_list) {
        element.bytes = std::string(body);
        return element;
    }
    const std::uint64_t count = take_varint(body);
    for (std::uint64_t index = 0; index < count; ++index) {
        element.children.push_back(take_element(body));
    }
    return element;
}

[[nodiscard]] std::string render(const Element& element) {
    std::string body = element.bytes;
    if (element.is_list) {
        body = varint(static_cast<std::uint64_t>(static_cast<std::int64_t>(element.children.size()) +
                                                 element.count_error));
        for (const Element& child : element.children) {
            body += render(child);
        }
        body += element.tail;
    }
    return varint(element.tag) + varint(body.size()) + body;
}

[[nodiscard]] Element tree_of(const StorePayload& payload) {
    const auto encoded = encode_store_payload(payload, kBytes);
    if (!encoded) {
        AR_CHECK_MSG(false, "the state was not written: " + encoded.error().to_string());
        return Element{};
    }
    std::string_view rest(encoded.value());
    Element root = take_element(rest);
    AR_CHECK(rest.empty());
    AR_CHECK(render(root) == encoded.value());
    return root;
}

/// Calls `visit` with every element of the tree. A visitor may change the element while it
/// runs, as long as the element is as before when it returns.
template <typename Visit>
void for_each_element(Element& element, const Visit& visit) {
    visit(element);
    for (Element& child : element.children) {
        for_each_element(child, visit);
    }
}

/// The first element with this tag below `element`, or null.
[[nodiscard]] Element* find(Element& element, std::uint64_t wanted) {
    if (element.tag == wanted) {
        return &element;
    }
    for (Element& child : element.children) {
        Element* found = find(child, wanted);
        if (found != nullptr) {
            return found;
        }
    }
    return nullptr;
}

[[nodiscard]] Element scalar(std::uint64_t element_tag, std::string bytes) {
    Element element;
    element.tag = element_tag;
    element.bytes = std::move(bytes);
    return element;
}

/// Changes the full payload through `edit`, which gets the root, and expects a refusal.
template <typename Edit>
void check_refused(const std::string& what, Edit&& edit) {
    Element root = tree_of(full_payload());
    edit(root);
    const auto decoded = decode(render(root));
    AR_CHECK_MSG(!decoded.has_value(), what + " was accepted");
    if (!decoded) {
        AR_CHECK_MSG(decoded.error().code() == ErrorCode::StoreCorrupt, what + ": " + decoded.error().to_string());
        AR_CHECK_MSG(decoded.error().message().find(": ok") == std::string::npos,
                     what + " was refused with the reason 'ok'");
    }
}

/// Replaces the bytes of the first element with this tag.
void set_bytes(Element& root, std::uint64_t wanted, std::string bytes) {
    Element* element = find(root, wanted);
    AR_CHECK_MSG(element != nullptr, "no element with tag " + std::to_string(wanted));
    if (element != nullptr) {
        element->bytes = std::move(bytes);
    }
}

// A payload of release 1.0.0: one asset, one writer with a refused and an applied mutation.
constexpr std::string_view kReleasedPayload =
    "8102b20509820201028302010184020f72656c65617365642d777269746572850201018602041234abcd900229069102"
    "010092020100930201009402010095020101960211049702010198020101990201019a020101a0025510a10204000f42"
    "40a202020100a3020140a402020100a502021000a6020110a70201c0a8020420000000a90204000f4240aa0204004c4b"
    "40ab020480000000ac02021000ad02021000ae020140af020140b00201408004bc02018104b702158204101011121314"
    "15161718191a1b1c1d1e1f8304010184040101850401018604010287040441636d65880404534e2d31890401018a0404"
    "523736308b0409636f6d707574652d318c0401018d040b6f72672e6578616d706c658e0401009004009104130192040f"
    "0293040474696572940404676f6c649504390296041d0497040100980401019a040361736999040b616363656c657261"
    "746f72960415039704010298040100990409736974652d612e72319c0401019d0401009e040100a6047001a7046c0aa8"
    "040102a9040101aa040101ab040100ac040100ad040f72656c65617365642d777269746572ae040101af041e32303236"
    "2d30312d30325430333a30343a30352e3030303030303030365ab0041061737365742072656769737465726564b1040a"
    "6f726967696e3d6e6577b20401008006c401018106bf010482060f72656c65617365642d777269746572830601028406"
    "01018506a0010286065d06870601018806100000000000000000000000000000000089060566697273748a0601028d06"
    "0f61737365745f6e6f745f666f756e648e06246173736574206973206e6f742070726573656e7420696e207468652072"
    "6567697374727986063c0687060102880610abababababababababababababababab8906067365636f6e648a0601018b"
    "0601018c0610101112131415161718191a1b1c1d1e1f";

// --- Stores on disk ------------------------------------------------------------

struct Opened {
    std::shared_ptr<AssetRegistry> registry;
    RecoveryReport report;
    std::string failure;
};

[[nodiscard]] Opened reopen(const std::filesystem::path& directory, const RegistryLimits& bounds) {
    StoreOpenOptions options;
    options.limits = bounds;
    Opened result;
    auto opened = AssetRegistry::open(directory, StoreOpenMode::CreateIfMissing, options, result.report);
    if (opened) {
        result.registry = opened.value();
    } else {
        result.failure = opened.error().to_string();
    }
    return result;
}

}  // namespace

// ---------------------------------------------------------------------------
// Checksum
// ---------------------------------------------------------------------------

AR_TEST(contract, checksum_matches_the_published_vectors) {
    AR_CHECK(crc32(std::string_view("")) == 0U);
    AR_CHECK(crc32(std::string_view("a")) == 0xE8B7BE43U);
    AR_CHECK(crc32(std::string_view("123456789")) == 0xCBF43926U);
    AR_CHECK(crc32(std::string_view("The quick brown fox jumps over the lazy dog")) == 0x414FA339U);
    AR_CHECK(crc32(std::string(32, '\0')) == 0x190A55ADU);
    AR_CHECK(crc32(std::string(32, '\xFF')) == 0xFF6CAB0BU);
}

AR_TEST(contract, checksum_of_the_parts_is_the_checksum_of_the_whole) {
    SeededRandom random(217);
    std::string text;
    for (std::size_t index = 0; index < 300; ++index) {
        text.push_back(static_cast<char>(static_cast<std::uint8_t>(random.below(256))));
    }
    const std::uint32_t whole = crc32(text);
    for (std::size_t cut = 0; cut <= text.size(); ++cut) {
        const std::string_view first = std::string_view(text).substr(0, cut);
        const std::string_view second = std::string_view(text).substr(cut);
        AR_CHECK_MSG(crc32_pair(first, second) == whole, "pair cut at " + std::to_string(cut));
        AR_CHECK_MSG(crc32_combine(crc32(first), crc32(second), second.size()) == whole,
                     "combined at " + std::to_string(cut));
    }
    for (std::size_t zeros = 0; zeros < 70; ++zeros) {
        AR_CHECK_MSG(crc32_shift_zeros(whole, zeros) == crc32(text + std::string(zeros, '\0')),
                     std::to_string(zeros) + " zero bytes");
    }
    // Lengths whose number of bits does not fit into 64 bits.
    const std::uint64_t half = 1ULL << 60U;
    AR_CHECK(crc32_shift_zeros(whole, half + half) == crc32_shift_zeros(crc32_shift_zeros(whole, half), half));
    const std::string octets("\x01\x23\x45\x67\x89\xAB\xCD\xEF", 8);
    AR_CHECK(crc32_u64_be(0, 0x0123456789ABCDEFULL) == crc32(octets));
    AR_CHECK(crc32_u64_be(whole, 0x0123456789ABCDEFULL) == crc32(text + octets));
}

// ---------------------------------------------------------------------------
// Header
// ---------------------------------------------------------------------------

AR_TEST(contract, every_byte_of_the_header_is_checked) {
    GenerationHeader header;
    header.sequence = 0x0102030405060708ULL;
    header.epoch = 0xFFFFFFFFFFFFFFFFULL;
    header.payload_bytes = 3;
    const std::string image = encode_generation_header(header) + "abc" + std::string(4, 'x');
    AR_REQUIRE_CHECK(image.size() == kHeaderBytes + 3 + kTrailerBytes);
    AR_REQUIRE_OK(plain, decode_generation_header(image));
    AR_CHECK(plain.sequence == header.sequence && plain.epoch == header.epoch && plain.payload_bytes == 3);

    for (std::size_t position = 0; position < kHeaderBytes; ++position) {
        for (unsigned bit = 0; bit < 8; ++bit) {
            std::string damaged = image;
            damaged[position] = static_cast<char>(static_cast<std::uint8_t>(damaged[position]) ^ (1U << bit));
            AR_CHECK_MSG(!decode_generation_header(damaged).has_value(),
                         "bit " + std::to_string(bit) + " of header byte " + std::to_string(position));
            // With a repaired checksum the header is refused, or it says something else in its one spelling.
            const std::uint32_t repaired = crc32(std::string_view(damaged).substr(0, 40));
            for (std::size_t index = 0; index < 4; ++index) {
                damaged[40 + index] = static_cast<char>(static_cast<std::uint8_t>(repaired >> ((3U - index) * 8U)));
            }
            const auto accepted = decode_generation_header(damaged);
            if (accepted) {
                AR_CHECK_MSG(encode_generation_header(accepted.value()) == damaged.substr(0, kHeaderBytes),
                             "header byte " + std::to_string(position) + " has a second spelling");
            }
        }
    }
    // The declared length is compared with the bytes that are there, at both ends of its range.
    for (std::size_t length = 0; length < image.size(); ++length) {
        AR_CHECK(!decode_generation_header(std::string_view(image).substr(0, length)).has_value());
    }
    AR_CHECK(!decode_generation_header(image + "y").has_value());
    for (const std::uint64_t declared : {0ULL, 2ULL, 4ULL, 0xFFFFFFFFFFFFFFFFULL, 0xFFFFFFFFFFFFFFCCULL}) {
        header.payload_bytes = declared;
        AR_CHECK_MSG(!decode_generation_header(encode_generation_header(header) + "abcxxxx").has_value(),
                     "declared length " + std::to_string(declared));
    }
    header.payload_bytes = 3;
    header.format_version = kStoreFormatVersion + 1;
    AR_REQUIRE_ERROR(newer_format, decode_generation_header(encode_generation_header(header) + "abcxxxx"),
                     ErrorCode::StoreVersionUnsupported);
    header.format_version = kStoreFormatVersion;
    header.schema_version = kPayloadSchemaVersion + 1;
    AR_REQUIRE_ERROR(newer_schema, decode_generation_header(encode_generation_header(header) + "abcxxxx"),
                     ErrorCode::StoreVersionUnsupported);
}

// ---------------------------------------------------------------------------
// One state, one spelling
// ---------------------------------------------------------------------------

AR_TEST(contract, a_payload_with_a_changed_byte_is_refused_or_canonical) {
    const auto encoded = encode_store_payload(full_payload(), kBytes);
    AR_REQUIRE_OK(bytes, encoded);
    check_round_trip(full_payload(), "the full state");
    std::size_t second_spellings = 0;
    std::string first_place;
    const std::size_t stride = kFullRounds ? 1 : 3;
    for (std::size_t position = 0; position < bytes.size(); position += stride) {
        const auto original = static_cast<std::uint8_t>(bytes[position]);
        for (const unsigned change : {1U, 2U, 3U, 4U, 8U, 16U, 32U, 64U, 128U, 255U}) {
            std::string damaged = bytes;
            damaged[position] = static_cast<char>(static_cast<std::uint8_t>(original ^ change));
            const std::string problem = second_spelling(damaged);
            if (!problem.empty()) {
                if (second_spellings == 0) {
                    first_place = std::to_string(position) + " of " + std::to_string(bytes.size()) + ", " + problem;
                }
                ++second_spellings;
            }
        }
    }
    AR_CHECK_MSG(second_spellings == 0, std::to_string(second_spellings) +
                                            " changed payloads were accepted but are not what the encoder writes; "
                                            "the first at byte " + first_place);
}

AR_TEST(contract, every_list_holds_exactly_what_it_declares) {
    Element root = tree_of(full_payload());
    std::size_t lists = 0;
    for_each_element(root, [&root, &lists](Element& element) {
        const auto expect_refused = [&root, &element](const std::string& what) {
            AR_CHECK_MSG(!decode(render(root)).has_value(), what + " at list " + std::to_string(element.tag));
        };
        if (!element.is_list) {
            return;
        }
        ++lists;
        element.count_error = 1;
        expect_refused("one child too many declared");
        if (!element.children.empty()) {
            element.count_error = -1;
            expect_refused("one child too few declared");
        }
        element.count_error = 0;
        for (const std::string& tail : {std::string(1, '\0'), std::string("\x01\x01\x01", 3), std::string("xyz")}) {
            element.tail = tail;
            expect_refused("bytes behind the last child");
        }
        element.tail.clear();
        element.children.push_back(scalar(0x7777, "u"));
        expect_refused("an unknown element");
        element.children.pop_back();
    });
    AR_CHECK_MSG(lists > 35, std::to_string(lists) + " lists");
    AR_CHECK(decode(render(root)).has_value());
}

AR_TEST(contract, swapped_repeated_and_missing_members_are_refused_or_canonical) {
    Element root = tree_of(full_payload());
    for_each_element(root, [&root](Element& element) {
        const std::vector<Element> before = element.children;
        for (std::size_t index = 0; index < before.size(); ++index) {
            const auto attempt = [&root, &element, &before, index](const std::string& what, const auto& change) {
                std::vector<Element> children = before;
                change(children);
                element.children.swap(children);
                const std::string problem = second_spelling(render(root));
                element.children.swap(children);
                AR_CHECK_MSG(problem.empty(), what + " member " + std::to_string(index) + " of list " +
                                                  std::to_string(element.tag) + ": " + problem);
            };
            const auto position = static_cast<std::ptrdiff_t>(index);
            if (index + 1 < before.size()) {
                attempt("swapped", [index](std::vector<Element>& list) { std::swap(list[index], list[index + 1]); });
            }
            attempt("repeated", [&before, index, position](std::vector<Element>& list) {
                list.insert(list.begin() + position, before[index]);
            });
            attempt("missing", [position](std::vector<Element>& list) { list.erase(list.begin() + position); });
            attempt("renamed", [index](std::vector<Element>& list) { ++list[index].tag; });
            if (!before[index].is_list) {
                attempt("widened", [index](std::vector<Element>& list) { list[index].bytes.insert(0, 1, '\0'); });
                attempt("emptied", [index](std::vector<Element>& list) { list[index].bytes.clear(); });
            }
        }
    });
    AR_CHECK(decode(render(root)).has_value());
}

AR_TEST(contract, a_cut_or_extended_payload_is_refused) {
    const auto encoded = encode_store_payload(full_payload(), kBytes);
    AR_REQUIRE_OK(bytes, encoded);
    for (std::size_t length = 0; length < bytes.size(); ++length) {
        AR_CHECK_MSG(!decode(std::string_view(bytes).substr(0, length)).has_value(), std::to_string(length));
    }
    for (const std::string& tail : {std::string(1, '\0'), std::string("\x01\x00", 2), bytes}) {
        AR_CHECK(!decode(bytes + tail).has_value());
    }
}

AR_TEST(contract, random_damage_is_refused_or_canonical) {
    const auto encoded = encode_store_payload(full_payload(), kBytes);
    AR_REQUIRE_OK(bytes, encoded);
    SeededRandom random(2170);
    const std::size_t rounds = kFullRounds ? 40000 : 3000;
    for (std::size_t round = 0; round < rounds; ++round) {
        std::string damaged = bytes;
        const std::uint64_t edits = 1 + random.below(4);
        for (std::uint64_t edit = 0; edit < edits; ++edit) {
            const auto position = static_cast<std::size_t>(random.below(damaged.size()));
            const auto length = static_cast<std::size_t>(1 + random.below(12));
            switch (random.below(4)) {
                case 0:
                    damaged[position] = static_cast<char>(static_cast<std::uint8_t>(random.below(256)));
                    break;
                case 1:
                    damaged.erase(position, length);
                    break;
                case 2:
                    damaged.insert(position, damaged.substr(static_cast<std::size_t>(random.below(damaged.size())), length));
                    break;
                default:
                    damaged.insert(position, 1, static_cast<char>(static_cast<std::uint8_t>(random.below(4))));
                    break;
            }
            if (damaged.empty()) {
                damaged = bytes;
            }
        }
        AR_CHECK_MSG(refused_or_canonical(damaged), "round " + std::to_string(round));
    }
}

AR_TEST(contract, a_second_spelling_of_a_value_is_refused) {
    check_refused("an actor without a name", [](Element& root) { set_bytes(root, tag::kProvenanceActor, ""); });
    check_refused("a full second written with a fraction", [](Element& root) {
        set_bytes(root, tag::kIncarnationClosedTime, "2020-09-13T12:26:40.000000000Z");
    });
    check_refused("a full second of a provenance step written with a fraction", [](Element& root) {
        set_bytes(root, tag::kProvenanceTimestamp, "2020-09-13T12:26:40.000000000Z");
    });
    check_refused("an instant outside the representable range", [](Element& root) {
        set_bytes(root, tag::kProvenanceTimestamp, "9999-12-31T23:59:59Z");
    });
    check_refused("a reference with its target first", [](Element& root) {
        Element* reference = find(root, tag::kReference);
        AR_REQUIRE_CHECK(reference != nullptr && reference->children.size() == 4);
        std::swap(reference->children[2], reference->children[3]);
    });
    check_refused("a boolean of two", [](Element& root) { set_bytes(root, tag::kRecordOwnerPresent, "\x02"); });
    check_refused("an owner that is present and empty", [](Element& root) { set_bytes(root, tag::kRecordOwner, ""); });
    check_refused("a model that is present and empty", [](Element& root) { set_bytes(root, tag::kRecordModel, ""); });
}

AR_TEST(contract, the_kind_of_an_outcome_decides_its_members) {
    const auto outcome = [](Element& root, std::size_t index) -> Element& {
        return find(root, tag::kWriterRecords)->children.at(index);
    };
    check_refused("a revision outcome that names an asset", [&outcome](Element& root) {
        outcome(root, 0).children.push_back(scalar(tag::kIdempotencyAsset, std::string(16, 'a')));
    });
    check_refused("a registration outcome without its asset",
                  [&outcome](Element& root) { outcome(root, 1).children.pop_back(); });
    check_refused("a registration outcome with its members swapped", [&outcome](Element& root) {
        std::swap(outcome(root, 1).children[4], outcome(root, 1).children[5]);
    });
    check_refused("a revision outcome that repeats its revision", [&outcome](Element& root) {
        outcome(root, 0).children.push_back(outcome(root, 0).children.back());
    });
    check_refused("a revision outcome with an error text", [&outcome](Element& root) {
        outcome(root, 0).children.push_back(scalar(tag::kIdempotencyErrorMessage, "text"));
    });
    check_refused("a rejection without its error name", [&outcome](Element& root) {
        std::vector<Element>& members = outcome(root, 2).children;
        members.erase(members.begin() + 4);
    });
    check_refused("a rejection with an unknown error name",
                  [](Element& root) { set_bytes(root, tag::kIdempotencyErrorName, "no_such_error"); });
}

AR_TEST(contract, a_bound_wider_than_its_member_is_refused) {
    const std::string wide("\x00\x00\x00\x01\x00\x00\x01\x00", 8);  // 2^32 + 256
    for (const std::uint64_t narrow :
         {tag::kLimitsMaxReferences, tag::kLimitsMaxLabels, tag::kLimitsMaxProvenance, tag::kLimitsMaxGenerations,
          tag::kLimitsMaxImportRecords, tag::kLimitsMaxIdempotency, tag::kLimitsMaxWriters,
          tag::kLimitsMaxOrphanTemporaries, tag::kLimitsMaxRetainedGenerations, tag::kLimitsMaxTraversalDepth,
          tag::kPredecessorCrc}) {
        check_refused("2^32 + 256 in member " + std::to_string(narrow),
                      [&wide, narrow](Element& root) { set_bytes(root, narrow, wide); });
    }
}

AR_TEST(contract, members_that_contradict_each_other_are_refused) {
    const auto number = [](std::uint64_t value) {
        TlvWriter scalar_writer;
        scalar_writer.append_unsigned(1, value);
        return scalar_writer.buffer().substr(2);
    };
    check_refused("a predecessor that is the generation itself",
                  [&number](Element& root) { set_bytes(root, tag::kPredecessorSequence, number(9)); });
    check_refused("a predecessor that comes later",
                  [&number](Element& root) { set_bytes(root, tag::kPredecessorSequence, number(5000)); });
    check_refused("a predecessor checksum without a predecessor",
                  [&number](Element& root) { set_bytes(root, tag::kPredecessorSequence, number(0)); });
    check_refused("a last writer that is no writer",
                  [](Element& root) { set_bytes(root, tag::kLastWriter, "no writer!"); });
    check_refused("a record without provenance", [](Element& root) {
        Element* steps = find(root, tag::kRecordProvenance);
        AR_REQUIRE_CHECK(steps != nullptr);
        steps->children.clear();
    });
    check_refused("a payload older than its records", [&number](Element& root) {
        set_bytes(root, tag::kSequence, number(8));
        set_bytes(root, tag::kPredecessorSequence, number(7));
    });
    check_refused("a replacement link newer than its record",
                  [&number](Element& root) { set_bytes(root, tag::kSupersedeLinkedAt, number(10)); });
    check_refused("an incarnation closed after its record",
                  [&number](Element& root) { set_bytes(root, tag::kIncarnationClosedAt, number(10)); });
    check_refused("labels of a closed incarnation out of order", [](Element& root) {
        Element* labels = find(root, tag::kIncarnationLabels);
        AR_REQUIRE_CHECK(labels != nullptr && labels->children.size() == 2);
        std::swap(labels->children[0], labels->children[1]);
    });
    check_refused("a repeated reference in a closed incarnation", [](Element& root) {
        Element* references = find(root, tag::kIncarnationReferences);
        AR_REQUIRE_CHECK(references != nullptr && references->children.size() == 2);
        references->children[1] = references->children[0];
    });
    check_refused("writers out of order", [](Element& root) {
        Element* writers = find(root, tag::kWriters);
        AR_REQUIRE_CHECK(writers != nullptr && writers->children.size() == 2);
        std::swap(writers->children[0], writers->children[1]);
    });
    check_refused("a repeated writer", [](Element& root) {
        Element* writers = find(root, tag::kWriters);
        AR_REQUIRE_CHECK(writers != nullptr && writers->children.size() == 2);
        writers->children[1] = writers->children[0];
    });
    check_refused("an outcome above the high-water mark of its writer",
                  [&number](Element& root) { set_bytes(root, tag::kWriterHighWater, number(299)); });
    check_refused("an outcome below the low-water mark of its writer",
                  [&number](Element& root) { set_bytes(root, tag::kWriterLowWater, number(3)); });
    check_refused("outcomes out of order", [](Element& root) {
        Element* outcomes = find(root, tag::kWriterRecords);
        AR_REQUIRE_CHECK(outcomes != nullptr && outcomes->children.size() == 3);
        std::swap(outcomes->children[1], outcomes->children[2]);
    });
    check_refused("records out of order", [](Element& root) {
        Element* records = find(root, tag::kRecords);
        AR_REQUIRE_CHECK(records != nullptr && records->children.size() == 2);
        std::swap(records->children[0], records->children[1]);
    });
    check_refused("a repeated record", [](Element& root) {
        Element* records = find(root, tag::kRecords);
        AR_REQUIRE_CHECK(records != nullptr && records->children.size() == 2);
        records->children[1] = records->children[0];
    });
}

// ---------------------------------------------------------------------------
// Whatever is written is read back equal
// ---------------------------------------------------------------------------

AR_TEST(contract, every_value_of_every_member_is_read_back_equal) {
    const auto with_plain = [](const std::string& what, const auto& change) {
        StorePayload payload = full_payload();
        AssetRecord record = plain_record(0x30, 9);
        change(payload, record);
        add(payload, std::move(record));
        check_round_trip(payload, what);
    };
    for (unsigned value = 1; value <= 23; ++value) {
        with_plain("class " + std::to_string(value), [value](StorePayload&, AssetRecord& record) {
            record.asset_class = static_cast<AssetClass>(value);
        });
    }
    for (unsigned lifecycle = 0; lifecycle <= 6; ++lifecycle) {
        for (unsigned installation = 0; installation <= 5; ++installation) {
            with_plain("state", [lifecycle, installation](StorePayload& payload, AssetRecord& record) {
                payload.policy.consistency = {false, false, false, false};
                record.state.lifecycle = static_cast<LifecycleState>(lifecycle);
                record.state.installation = static_cast<InstallationState>(installation);
            });
        }
    }
    for (unsigned action = 0; action <= 14; ++action) {
        for (unsigned origin = 0; origin <= 3; ++origin) {
            with_plain("provenance", [action, origin](StorePayload&, AssetRecord& record) {
                record.provenance.back().action = static_cast<ProvenanceAction>(action);
                record.provenance.back().origin = static_cast<ProvenanceOrigin>(origin);
                record.provenance.back().actor = origin == 2 ? ActorRef::system() : record.provenance.back().actor;
            });
        }
    }
    for (unsigned cause = 0; cause <= 7; ++cause) {
        with_plain("cause", [cause](StorePayload&, AssetRecord& record) {
            ReplacementLink link;
            link.predecessor = id_of(0x10);
            link.predecessor_generation = AssetGeneration(std::numeric_limits<std::uint32_t>::max());
            link.predecessor_final_revision = AssetRevision(std::numeric_limits<std::uint64_t>::max());
            link.cause = static_cast<ReplacementCause>(cause);
            link.linked_at = TransactionSequence(1);
            link.note = std::string(cause == 0 ? 0 : 256, 'n');
            record.supersedes = link;
        });
    }
    for (unsigned bits = 0; bits < 64; ++bits) {
        const auto pick = [bits](unsigned bit) { return ((bits >> bit) & 1U) != 0U; };
        with_plain("policy", [&pick](StorePayload& payload, AssetRecord& record) {
            payload.policy.serial_collision = static_cast<SerialCollisionPolicy>(pick(0) ? 1 : 0);
            payload.policy.identity_reuse = static_cast<IdentityReusePolicy>(pick(1) ? 1 : 0);
            payload.policy.model_conflict = static_cast<ModelConflictPolicy>(pick(2) ? 1 : 0);
            payload.policy.revision_check = static_cast<RevisionCheckPolicy>(pick(3) ? 1 : 0);
            payload.policy.require_terminal_before_supersede = pick(4);
            payload.policy.consistency = {pick(0), pick(1), pick(2), pick(3)};
            if (pick(0)) {
                record.metadata.owner = owner("org");
            }
            if (pick(1)) {
                record.metadata.site = location("site");
            }
            if (pick(2)) {
                record.serial_identity = serial("V", "S", "M");
            }
            if (pick(3)) {
                record.provenance.back().recorded_at.reset();
            }
            if (pick(5)) {
                record.metadata.labels = {{"k", ""}};
            }
        });
    }
    for (const std::int64_t nanos :
         {Timestamp::kMinUnixNanos, Timestamp::kMinUnixNanos + 1, std::int64_t{-1000000001}, std::int64_t{-1000000000},
          std::int64_t{-1}, std::int64_t{0}, std::int64_t{1}, std::int64_t{999999999}, std::int64_t{1000000000},
          Timestamp::kMaxUnixNanos - 1, Timestamp::kMaxUnixNanos}) {
        with_plain("timestamp " + std::to_string(nanos), [nanos](StorePayload&, AssetRecord& record) {
            record.provenance.back().recorded_at = Timestamp(nanos);
        });
    }
}

AR_TEST(contract, counters_and_bounds_at_their_maximum_are_read_back_equal) {
    constexpr std::uint64_t kMost = std::numeric_limits<std::uint64_t>::max();
    constexpr std::uint32_t kMost32 = std::numeric_limits<std::uint32_t>::max();
    StorePayload payload = full_payload();
    payload.sequence = TransactionSequence(kMost);
    payload.epoch = RegistryEpoch(kMost);
    payload.predecessor_sequence = TransactionSequence(kMost - 1);
    payload.predecessor_crc = kMost32;
    payload.limits.max_assets = kMost32;
    payload.limits.max_references_per_asset = kMost32;
    payload.limits.max_labels_per_asset = kMost32;
    payload.limits.max_label_value_bytes = std::numeric_limits<std::size_t>::max();
    payload.limits.max_provenance_per_asset = kMost32;
    payload.limits.max_generations_per_asset = kMost32;
    payload.limits.max_display_name_bytes = std::numeric_limits<std::size_t>::max();
    payload.limits.max_document_bytes = kAbsoluteMaxDocumentBytes;
    payload.limits.max_import_records = kMost32;
    payload.limits.max_export_records = kMost32;
    payload.limits.max_registry_bytes = kMost;
    payload.limits.max_idempotency_records_per_writer = kMost32;
    payload.limits.max_tracked_writers = kMost32;
    payload.limits.max_orphan_temporaries = kMost32;
    payload.limits.max_retained_generations = kMost32;
    payload.limits.max_traversal_depth = kMost32;
    AssetRecord record = plain_record(0x30, 1);
    record.generation = AssetGeneration(kMost32);
    record.revision = AssetRevision(kMost);
    record.last_sequence = TransactionSequence(kMost);
    record.provenance.back().sequence = TransactionSequence(kMost);
    record.provenance.back().revision = AssetRevision(kMost);
    record.provenance.back().epoch = RegistryEpoch(kMost);
    add(payload, std::move(record));
    payload.writers.back().high_water = MutationSequence(kMost);
    payload.writers.back().low_water = MutationSequence(kMost);
    payload.writers.back().records = {outcome_of_kind(kMost, StoredOutcomeKind::Revision)};
    payload.writers.back().records.back().revision = kMost;
    check_round_trip(payload, "a state with every counter at its maximum");

    StorePayload empty;
    empty.limits = default_limits();
    check_round_trip(empty, "an empty state");

    // Every width of an integer, on both sides of each step.
    for (const std::uint64_t value : {0ULL, 1ULL, 0xFFULL, 0x100ULL, 0xFFFFULL, 0x10000ULL, 0xFFFFFFFFULL,
                                      0x100000000ULL, 0xFFFFFFFFFFFFFFFFULL}) {
        StorePayload counted = full_payload();
        counted.epoch = RegistryEpoch(value);
        counted.writers.back().high_water = MutationSequence(value);
        check_round_trip(counted, "a counter of " + std::to_string(value));
    }
}

AR_TEST(contract, lists_at_their_bound_are_read_back_and_one_more_is_refused) {
    StorePayload payload = full_payload();
    payload.limits.max_references_per_asset = 4;
    payload.limits.max_labels_per_asset = 2;
    payload.limits.max_label_value_bytes = 4;
    payload.limits.max_provenance_per_asset = 2;
    payload.limits.max_generations_per_asset = 1;
    payload.limits.max_tracked_writers = 2;
    payload.limits.max_idempotency_records_per_writer = 3;
    payload.limits.max_assets = 2;
    payload.limits.max_display_name_bytes = 8;
    check_round_trip(payload, "a state with every list at its bound");
    const auto refuse = [&payload](const std::string& what, const auto& change) {
        StorePayload tight = payload;
        change(tight.limits);
        const auto written = encode_store_payload(tight, kBytes);
        AR_CHECK_MSG(!written.has_value(), what + " above the bound was written");
    };
    refuse("references", [](RegistryLimits& bounds) { bounds.max_references_per_asset = 3; });
    refuse("labels", [](RegistryLimits& bounds) { bounds.max_labels_per_asset = 1; });
    refuse("a label value", [](RegistryLimits& bounds) { bounds.max_label_value_bytes = 3; });
    refuse("provenance", [](RegistryLimits& bounds) { bounds.max_provenance_per_asset = 1; });
    refuse("writers", [](RegistryLimits& bounds) { bounds.max_tracked_writers = 1; });
    refuse("outcomes", [](RegistryLimits& bounds) { bounds.max_idempotency_records_per_writer = 2; });
    refuse("assets", [](RegistryLimits& bounds) { bounds.max_assets = 1; });
    refuse("a display name", [](RegistryLimits& bounds) { bounds.max_display_name_bytes = 3; });
}

AR_TEST(contract, what_the_reader_refuses_is_not_written) {
    const auto refused = [](const std::string& what, const auto& change) {
        StorePayload payload = full_payload();
        change(payload);
        const auto written = encode_store_payload(payload, kBytes);
        if (written) {
            AR_CHECK_MSG(decode(written.value()).has_value(), what + " was written and cannot be read back");
        }
    };
    const auto changed = [&refused](const std::string& what, const auto& change) {
        refused(what, [&change](StorePayload& payload) {
            AssetRecord record = plain_record(0x30, 9);
            change(record);
            add(payload, std::move(record));
        });
    };
    refused("a repeated record", [](StorePayload& payload) { payload.records.push_back(payload.records.back()); });
    refused("a repeated writer", [](StorePayload& payload) { payload.writers.push_back(payload.writers.back()); });
    refused("two outcomes of one sequence", [](StorePayload& payload) {
        payload.writers.front().records.push_back(payload.writers.front().records.back());
    });
    refused("an older outcome behind a newer one", [](StorePayload& payload) {
        payload.writers.front().records.push_back(outcome_of_kind(4, StoredOutcomeKind::Revision));
    });
    refused("an idempotency key that is not text", [](StorePayload& payload) {
        payload.writers.front().records.back().key = "\xFF";
    });
    refused("a writer identity outside its syntax", [](StorePayload& payload) {
        payload.writers.back().writer = WriterId::generate("no writer!");
        payload.last_writer = payload.writers.back().writer.text();
    });
    changed("an owner that is present and empty", [](AssetRecord& record) { record.metadata.owner = OwnerId{}; });
    changed("a site that is present and empty", [](AssetRecord& record) { record.metadata.site = LocationId{}; });
    changed("a model that is present and empty", [](AssetRecord& record) {
        const SerialIdentity plain = record.serial_identity;
        record.serial_identity =
            SerialIdentity::create(plain.manufacturer(), plain.serial(), ModelIdentity{}).value_or(plain);
    });
    changed("an instant above the accepted range", [](AssetRecord& record) {
        record.provenance.back().recorded_at = Timestamp(std::numeric_limits<std::int64_t>::max());
    });
    changed("an unknown class", [](AssetRecord& record) { record.asset_class = static_cast<AssetClass>(99); });
    changed("an unknown installation state",
            [](AssetRecord& record) { record.state.installation = static_cast<InstallationState>(99); });
    changed("an unknown evidence level", [](AssetRecord& record) {
        record.references = {Reference::rack(rack("r1"), static_cast<ReferenceEvidence>(9))};
    });
    changed("unsorted labels", [](AssetRecord& record) { record.metadata.labels = {{"b", ""}, {"a", ""}}; });
}

// ---------------------------------------------------------------------------
// What release 1.0.0 wrote
// ---------------------------------------------------------------------------

AR_TEST(contract, a_payload_of_the_released_version_stays_readable) {
    const std::string bytes = from_hex(kReleasedPayload);
    AR_REQUIRE_OK(payload, decode(bytes));
    AR_REQUIRE_OK(again, encode_store_payload(payload, kBytes));
    AR_CHECK_MSG(again == bytes, "the state of the released version is written in another form");
    AR_CHECK(payload.sequence == TransactionSequence(2) && payload.epoch == RegistryEpoch(1));
    AR_CHECK(payload.predecessor_sequence == TransactionSequence(1) && payload.predecessor_crc == 0x1234ABCDU);
    AR_CHECK(payload.policy == default_policy() && same_limits(payload.limits, default_limits()));
    AR_REQUIRE_CHECK(payload.records.size() == 1 && payload.writers.size() == 1);
    const AssetRecord& record = *payload.records.front();
    AR_CHECK(record.id == id_of(0x10) && record.serial_identity.to_string() == "Acme//SN-1//R760");
    AR_CHECK(record.metadata.display_name == "compute-1" && record.metadata.labels.size() == 1);
    AR_REQUIRE_CHECK(record.references.size() == 2 && record.provenance.size() == 1);
    AR_CHECK(record.references.front().canonical() == "capability:asi:accelerator");
    AR_CHECK(record.references.front().evidence() == ReferenceEvidence::Verified);
    AR_CHECK(record.provenance.front().recorded_at.has_value() &&
             record.provenance.front().recorded_at->to_rfc3339() == "2026-01-02T03:04:05.000000006Z");
    const StoredWriter& stored = payload.writers.front();
    AR_REQUIRE_CHECK(stored.records.size() == 2);
    AR_CHECK(stored.records.front().error_code == ErrorCode::AssetNotFound);
    AR_CHECK(stored.records.back().outcome_kind == StoredOutcomeKind::RegisteredAsset &&
             stored.records.back().asset == record.id);
}

AR_TEST(contract, texts_the_released_version_accepted_stay_readable) {
    const std::pair<std::uint64_t, std::string> texts[] = {
        {tag::kRecordManufacturer, "Vendor/"},      {tag::kRecordManufacturer, "Ven\tdor"},
        {tag::kRecordSerial, "S/"},                 {tag::kRecordModel, "M\n1"},
        {tag::kIncarnationManufacturer, "Vendor/"}, {tag::kRecordDisplayName, "two\nlines\tand a tab"},
        {tag::kRecordNotes, "a\r\nb"},              {tag::kIncarnationDisplayName, "two\nlines"},
    };
    for (const auto& text : texts) {
        Element root = tree_of(full_payload());
        set_bytes(root, text.first, text.second);
        const std::string bytes = render(root);
        const auto decoded = decode(bytes);
        AR_CHECK_MSG(decoded.has_value(), "member " + std::to_string(text.first) + ": " +
                                              (decoded ? std::string() : decoded.error().to_string()));
        AR_CHECK_MSG(refused_or_canonical(bytes), "member " + std::to_string(text.first) + " changed on the way");
    }
}

AR_TEST(contract, a_recorded_rejection_keeps_the_bytes_it_quotes) {
    StorePayload payload = full_payload();
    payload.writers.front().records.back().error_message = std::string("label key violates label syntax: \xFF\x01", 35);
    check_round_trip(payload, "a rejection that quotes bytes that are not text");
}

AR_TEST(contract, records_accepted_under_other_rules_stay_readable) {
    // The record was accepted under relaxed rules at sequence 3. The generation that carries it
    // was written later, by a registry with the documented rules, for another asset.
    StorePayload payload = full_payload();
    AssetRecord carried = plain_record(0x30, 3);
    carried.state.lifecycle = LifecycleState::Active;
    carried.state.installation = InstallationState::NotInstalled;
    add(payload, carried);
    check_round_trip(payload, "a record carried over from relaxed rules");

    // What this transaction changed has to satisfy the rules the payload records.
    StorePayload fresh = full_payload();
    AssetRecord changed = carried;
    changed.last_sequence = TransactionSequence(9);
    changed.provenance.back().sequence = TransactionSequence(9);
    add(fresh, changed);
    fresh.policy.consistency.require_installed_for_active = false;
    Element root = tree_of(fresh);
    AR_CHECK(decode(render(root)).has_value());
    set_bytes(root, tag::kConsistencyInstalledForActive, "\x01");
    AR_CHECK(!decode(render(root)).has_value());
}

// ---------------------------------------------------------------------------
// Stores on disk
// ---------------------------------------------------------------------------

AR_TEST(contract, a_small_traversal_bound_leaves_the_store_readable) {
    for (std::uint32_t depth = 1; depth <= 8; ++depth) {
        TempDirectory directory("format-depth");
        RegistryLimits bounds = default_limits();
        bounds.max_traversal_depth = depth;
        const AssetId id = asset_id_for("deep");
        {
            auto context = open_registry(directory.path(), default_policy(), bounds);
            auto request = make_request("deep", AssetClass::Server, "Vendor", "D-1");
            request.metadata.labels = {{"tier", "gold"}};
            request.references = {capability_ref("asi:accelerator")};
            AR_REQUIRE_OK(registered, context.registry->register_asset(context.session, context.session.advance(), request));
            AR_CHECK(registered.id == id);
        }
        const Opened again = reopen(directory.path(), bounds);
        AR_CHECK_MSG(again.registry != nullptr, "bound " + std::to_string(depth) + ": " + again.failure);
        if (again.registry != nullptr) {
            AR_CHECK(again.registry->snapshot().contains(id));
        }
    }
}

AR_TEST(contract, a_store_with_texts_of_the_released_version_opens_and_goes_on) {
    // The registry of release 1.0.0 took these spellings. They are put into the newest generation
    // of a store by hand, because the entrances may refuse them now.
    const std::pair<std::uint64_t, std::string> texts[] = {
        {tag::kRecordManufacturer, "Vendor/"}, {tag::kRecordSerial, "S\t1"}, {tag::kRecordDisplayName, "two\nlines"}};
    for (const auto& text : texts) {
        const std::string what = "member " + std::to_string(text.first);
        TempDirectory directory("format-released");
        {
            auto context = open_registry(directory.path());
            AR_REQUIRE_OK(old, context.registry->register_asset(context.session, context.session.advance(),
                                                                make_request("old", AssetClass::Server, "V", "1")));
            AR_CHECK(old.id == asset_id_for("old"));
        }
        const std::filesystem::path generations = directory.path() / "generations";
        const std::vector<std::string> names = list_directory(generations);
        AR_REQUIRE_CHECK(!names.empty());
        const std::string image = read_text_file(generations / names.back());
        AR_REQUIRE_OK(header, decode_generation_header(image));
        std::string_view rest = std::string_view(image).substr(kHeaderBytes, image.size() - kHeaderBytes - kTrailerBytes);
        Element root = take_element(rest);
        set_bytes(root, text.first, text.second);
        const std::string payload = render(root);
        GenerationHeader edited = header;
        edited.payload_bytes = payload.size();
        std::string bytes = encode_generation_header(edited) + payload;
        const std::uint32_t checksum = crc32(payload);
        for (unsigned index = 0; index < 4; ++index) {
            bytes.push_back(static_cast<char>(static_cast<std::uint8_t>(checksum >> ((3U - index) * 8U))));
        }
        write_text_file(generations / names.back(), bytes);
        {
            const Opened again = reopen(directory.path(), default_limits());
            AR_CHECK_MSG(again.registry != nullptr, what + ": " + again.failure);
            if (again.registry == nullptr) {
                continue;
            }
            // A change of the old asset and a new asset are both kept.
            auto session = again.registry->open_writer(writer("later"));
            AR_REQUIRE_OK(later, session);
            MetadataPatch patch;
            patch.notes = "seen again";
            const auto noted = again.registry->update_metadata(later, later.advance(), asset_id_for("old"), std::nullopt, patch);
            AR_CHECK_MSG(noted.has_value(), what + ": " + (noted ? std::string() : noted.error().to_string()));
            const auto added = again.registry->register_asset(later, later.advance(),
                                                              make_request("new", AssetClass::Server, "V", "2"));
            AR_CHECK_MSG(added.has_value(), what + ": " + (added ? std::string() : added.error().to_string()));
        }
        const Opened last = reopen(directory.path(), default_limits());
        AR_CHECK_MSG(last.registry != nullptr, what + ": " + last.failure);
        if (last.registry != nullptr) {
            const auto view = last.registry->snapshot().find(asset_id_for("old"));
            AR_CHECK_MSG(view.has_value() && view->metadata.notes == "seen again", what);
            AR_CHECK_MSG(last.registry->snapshot().contains(asset_id_for("new")), what);
        }
    }
}

AR_TEST(contract, no_input_costs_the_store_what_was_confirmed) {
    using Attempt = void (*)(AssetRegistry&, WriterSession&, const AssetId&);
    const std::pair<const char*, Attempt> attempts[] = {
        {"a label key that is not text",
         [](AssetRegistry& registry, WriterSession& session, const AssetId& id) {
             MetadataPatch patch;
             patch.set_labels = {{"\xFF\x01", "value"}};
             AR_CHECK(!registry.update_metadata(session, session.advance("raw-key"), id, std::nullopt, patch));
         }},
        {"an owner that is present and empty",
         [](AssetRegistry& registry, WriterSession& session, const AssetId& id) {
             MetadataPatch patch;
             patch.owner = OwnerId{};
             (void)registry.update_metadata(session, session.advance(), id, std::nullopt, patch);
         }},
        {"a site that is present and empty",
         [](AssetRegistry& registry, WriterSession& session, const AssetId& id) {
             MetadataPatch patch;
             patch.site = LocationId{};
             (void)registry.update_metadata(session, session.advance(), id, std::nullopt, patch);
         }},
        {"a model that is present and empty",
         [](AssetRegistry& registry, WriterSession& session, const AssetId& id) {
             const auto identity = SerialIdentity::create(ManufacturerIdentity::create("Vendor").value(),
                                                          SerialNumber::create("E-1").value(), ModelIdentity{});
             if (identity.has_value()) {
                 (void)registry.update_serial_identity(session, session.advance(), id, std::nullopt, *identity);
             }
         }},
        {"a class outside its domain",
         [](AssetRegistry& registry, WriterSession& session, const AssetId&) {
             auto request = make_request("odd-class", AssetClass::Server, "Vendor", "C-1");
             request.asset_class = static_cast<AssetClass>(99);
             (void)registry.register_asset(session, session.advance(), request);
         }},
        {"an installation state outside its domain",
         [](AssetRegistry& registry, WriterSession& session, const AssetId&) {
             auto request = make_request("odd-state", AssetClass::Server, "Vendor", "I-1");
             request.installation = static_cast<InstallationState>(99);
             (void)registry.register_asset(session, session.advance(), request);
         }},
        {"an instant above the accepted range",
         [](AssetRegistry& registry, WriterSession& session, const AssetId&) {
             ImportedAsset imported;
             imported.id = asset_id_for("late");
             imported.asset_class = AssetClass::Server;
             imported.serial_identity = serial("Vendor", "T-1");
             imported.metadata.display_name = "late";
             imported.state.lifecycle = LifecycleState::Planned;
             imported.observed_at = Timestamp(std::numeric_limits<std::int64_t>::max());
             (void)registry.import_assets(session, session.advance(), {imported}, ImportOptions{});
         }},
        {"a writer identity outside its syntax",
         [](AssetRegistry& registry, WriterSession&, const AssetId& id) {
             auto odd = registry.open_writer(WriterId::generate("no writer!"));
             if (odd) {
                 MetadataPatch patch;
                 patch.notes = "written by an odd writer";
                 (void)registry.update_metadata(odd.value(), odd.value().advance("odd"), id, std::nullopt, patch);
             }
         }},
    };
    for (const auto& attempt : attempts) {
        TempDirectory directory("format-confirmed");
        const std::string what(attempt.first);
        std::uint64_t confirmed = 0;
        {
            auto context = open_registry(directory.path());
            AR_REQUIRE_OK(before, context.registry->register_asset(
                                      context.session, context.session.advance(),
                                      make_request("before", AssetClass::Server, "Vendor", "B-1")));
            attempt.second(*context.registry, context.session, before.id);
            AR_REQUIRE_OK(after, context.registry->register_asset(
                                     context.session, context.session.advance(),
                                     make_request("after", AssetClass::Server, "Vendor", "A-1")));
            (void)after.id;
            confirmed = context.registry->snapshot().size();
        }
        const Opened again = reopen(directory.path(), default_limits());
        AR_CHECK_MSG(again.registry != nullptr, what + ": " + again.failure);
        if (again.registry != nullptr) {
            AR_CHECK_MSG(!again.report.content_rolled_back, what + " rolled the store back: " + again.report.detail);
            AR_CHECK_MSG(again.registry->snapshot().size() == confirmed &&
                             again.registry->snapshot().contains(asset_id_for("after")),
                         what + ": confirmed assets are gone after the next open");
        }
    }
}

AR_TEST(contract, a_refused_writer_beside_a_full_table_leaves_the_store_readable) {
    TempDirectory directory("format-writers");
    RegistryLimits bounds = default_limits();
    bounds.max_tracked_writers = 1;
    {
        auto context = open_registry(directory.path(), default_policy(), bounds, "first");
        AR_REQUIRE_OK(registered, context.registry->register_asset(context.session, context.session.advance(),
                                                                   make_request("one", AssetClass::Server, "V", "1")));
        auto opened = context.registry->open_writer(writer("second"));
        AR_REQUIRE_OK(second, opened);
        MetadataPatch patch;
        patch.notes = "never applied";
        AR_CHECK(!context.registry->update_metadata(second, second.advance("key", std::string(300, 'r')), registered.id,
                                                    std::nullopt, patch));
    }
    const Opened again = reopen(directory.path(), bounds);
    AR_CHECK_MSG(again.registry != nullptr, again.failure);
    AR_CHECK_MSG(!again.report.content_rolled_back, again.report.detail);
}
