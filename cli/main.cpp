// Copyright 2026 Summon Software Labs
// SPDX-License-Identifier: Apache-2.0
//
// asset-registry: inspection and narrow mutation tooling.
//
// The CLI is a thin shell over the public API. It never reaches into persistence
// structures, and every mutation it offers goes through the same authority,
// revision, and idempotency checks a library consumer faces. Read commands open
// the store read-only and take no lock, so inspection cannot disturb a running
// writer.

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <functional>
#include <limits>
#include <optional>
#include <algorithm>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "asset_registry/asset_registry.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>
#include <fcntl.h>
#include <io.h>
#else
#include <unistd.h>
#endif

namespace {

using namespace asset_registry;

/// Parses a canonical non-negative decimal integer. Written locally because the
/// CLI is a consumer of the public API and must not depend on implementation
/// details of the library.
[[nodiscard]] std::optional<std::uint64_t> parse_canonical_unsigned(std::string_view text) {
    if (text.empty() || text.size() > 20) {
        return std::nullopt;
    }
    if (text.size() > 1 && text.front() == '0') {
        return std::nullopt;
    }
    std::uint64_t value = 0;
    for (const char character : text) {
        if (character < '0' || character > '9') {
            return std::nullopt;
        }
        const auto digit = static_cast<std::uint64_t>(character - '0');
        if (value > (std::numeric_limits<std::uint64_t>::max() - digit) / 10U) {
            return std::nullopt;
        }
        value = value * 10U + digit;
    }
    return value;
}

/// Escapes text for a JSON string body, using deterministic escape selection.
[[nodiscard]] std::string escape_json(std::string_view text) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string result;
    result.reserve(text.size() + 8);
    for (const char raw : text) {
        const auto byte = static_cast<unsigned char>(raw);
        switch (raw) {
            case '"':
                result += "\\\"";
                break;
            case '\\':
                result += "\\\\";
                break;
            case '\n':
                result += "\\n";
                break;
            case '\r':
                result += "\\r";
                break;
            case '\t':
                result += "\\t";
                break;
            default:
                if (byte < 0x20U) {
                    result += "\\u00";
                    result.push_back(kHex[(byte >> 4U) & 0x0FU]);
                    result.push_back(kHex[byte & 0x0FU]);
                } else {
                    result.push_back(raw);
                }
                break;
        }
    }
    return result;
}

/// The program's texts are UTF-8 on every platform, so a path is built from UTF-8 and shown
/// as UTF-8. On Windows the narrow path functions would use the system code page instead and
/// lose every character outside it.
[[nodiscard]] std::filesystem::path path_from_text(const std::string& text) {
#ifdef _WIN32
    return std::filesystem::path(reinterpret_cast<const char8_t*>(text.c_str()));
#else
    return std::filesystem::path(text);
#endif
}

[[nodiscard]] std::string text_from_path(const std::filesystem::path& path) {
#ifdef _WIN32
    const std::u8string text = path.u8string();
    return std::string(reinterpret_cast<const char*>(text.c_str()), text.size());
#else
    return path.string();
#endif
}

/// The command line as UTF-8, or nothing when it holds text that is not valid.
[[nodiscard]] std::optional<std::vector<std::string>> command_line(int argc, char** argv) {
    std::vector<std::string> words;
#ifdef _WIN32
    // The narrow arguments went through the system code page, where a character it does not
    // know has become '?': the name of an asset would be stored as question marks.
    (void)argc;
    (void)argv;
    int count = 0;
    wchar_t** wide = ::CommandLineToArgvW(::GetCommandLineW(), &count);
    if (wide == nullptr) {
        return std::nullopt;
    }
    bool valid = true;
    for (int index = 0; index < count && valid; ++index) {
        const int bytes =
            ::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide[index], -1, nullptr, 0, nullptr, nullptr);
        valid = bytes > 0;
        if (valid) {
            std::string word(static_cast<std::size_t>(bytes), '\0');
            (void)::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide[index], -1, word.data(), bytes, nullptr,
                                        nullptr);
            word.pop_back();
            words.push_back(std::move(word));
        }
    }
    (void)::LocalFree(wide);
    if (!valid) {
        return std::nullopt;
    }
#else
    for (int index = 0; index < argc; ++index) {
        words.emplace_back(argv[index]);
    }
#endif
    return words;
}

int g_exit_code = 0;

void print_error(const Error& error) {
    std::fprintf(stderr, "error: %s\n", error.to_string().c_str());
    g_exit_code = 1;
}

void fail(std::string_view message) {
    std::fprintf(stderr, "error: %.*s\n", static_cast<int>(message.size()), message.data());
    g_exit_code = 2;
}

/// Reports an operation that was asked for correctly and could not be carried out.
void refuse(std::string_view message) {
    std::fprintf(stderr, "error: %.*s\n", static_cast<int>(message.size()), message.data());
    g_exit_code = 1;
}

struct Arguments {
    std::string command;
    std::string directory;
    std::map<std::string, std::string> options;
    std::vector<std::string> positional;

    [[nodiscard]] std::optional<std::string> option(std::string_view name) const {
        const auto found = options.find(std::string(name));
        if (found == options.end()) {
            return std::nullopt;
        }
        return found->second;
    }

    [[nodiscard]] std::string option_or(std::string_view name, std::string fallback) const {
        const auto found = option(name);
        return found.has_value() ? *found : std::move(fallback);
    }

    [[nodiscard]] bool flag(std::string_view name) const { return options.find(std::string(name)) != options.end(); }
};

void print_usage() {
    std::printf(
        "asset-registry: authoritative physical asset inventory (DCCP Tranche 1)\n"
        "\n"
        "usage: asset-registry <command> <store-directory> [options]\n"
        "\n"
        "read-only inspection (uses a read-only open, takes no store lock):\n"
        "  info                  policy, bounds, layout, retention, recovery report\n"
        "  list                  canonical identities in order\n"
        "  show <asset-id>       one record with its retained provenance\n"
        "  lineage <asset-id>    replacement chain to the origin and direct successors\n"
        "  verify                integrity audit, conflict audit, and lineage check\n"
        "  states                the lifecycle and installation transition tables\n"
        "  classes               the asset class tokens\n"
        "  export                canonical JSON document (--out <file> to write it,\n"
        "                        --format canonical_json, compact_json, or\n"
        "                        newline_delimited_json)\n"
        "  limits                the configured bounds and their defaults\n"
        "\n"
        "mutation (requires --writer, and refuses exactly what the library refuses):\n"
        "  register <file>       register one asset from a canonical JSON record\n"
        "  set-metadata <id>     patch metadata (--name, --owner, --site, --notes,\n"
        "                        --label key=value, --remove-label key,\n"
        "                        --clear-owner)\n"
        "  set-state <id>        transition state (--lifecycle, --installation)\n"
        "  attach <id>           attach a reference (--capability, --location, --rack,\n"
        "                        --external kind/id, --evidence)\n"
        "  detach <id>           detach a reference (same target options)\n"
        "  link-replacement <id> record that this asset supersedes --predecessor\n"
        "                        (--cause, --note)\n"
        "\n"
        "common options:\n"
        "  --writer <name>       writer identity; required for every mutation\n"
        "  --idempotency-key <k> makes a mutation retry-safe\n"
        "  --reason <text>       recorded in provenance\n"
        "  --expect-revision <n> or 'any'; refuses a stale mutation (every <id> command)\n"
        "  --json                machine-readable output (list)\n"
        "  --limit <n>           maximum records listed (default 100)\n"
        "\n"
        "an option a command does not read, and one given twice, is refused; a value that\n"
        "starts with -- is written --option=value\n"
        "\n"
        "exit codes: 0 success, 1 the operation was refused, 2 usage error\n");
}

/// What one command reads: the number of words after the store directory, and its options.
struct CommandShape {
    std::string_view command;
    std::size_t operands;
    std::vector<std::string_view> options;
};

[[nodiscard]] const CommandShape* find_command(std::string_view command) {
    static const std::vector<CommandShape> kShapes = {
        {"info", 0, {}},
        {"list", 0, {"limit", "json"}},
        {"show", 1, {}},
        {"lineage", 1, {}},
        {"verify", 0, {}},
        {"states", 0, {}},
        {"classes", 0, {}},
        {"export", 0, {"out", "format"}},
        {"limits", 0, {}},
        {"register", 1, {"writer", "idempotency-key", "reason"}},
        {"set-metadata", 1,
         {"writer", "idempotency-key", "reason", "expect-revision", "name", "owner", "clear-owner", "site", "notes",
          "label", "remove-label"}},
        {"set-state", 1, {"writer", "idempotency-key", "reason", "expect-revision", "lifecycle", "installation"}},
        {"attach", 1,
         {"writer", "idempotency-key", "reason", "expect-revision", "capability", "location", "rack", "external",
          "evidence"}},
        {"detach", 1,
         {"writer", "idempotency-key", "reason", "expect-revision", "capability", "location", "rack", "external",
          "evidence"}},
        {"link-replacement", 1,
         {"writer", "idempotency-key", "reason", "expect-revision", "predecessor", "cause", "note"}},
    };
    for (const CommandShape& shape : kShapes) {
        if (shape.command == command) {
            return &shape;
        }
    }
    return nullptr;
}

/// Reads the command line. A word the command does not read is refused: ignoring it would
/// carry out something other than what was written, for example a mutation without the
/// revision check its author misspelled.
[[nodiscard]] std::optional<Arguments> parse_arguments(const std::vector<std::string>& words) {
    Arguments arguments;
    arguments.command = words[1];
    const CommandShape* shape = find_command(arguments.command);
    if (shape == nullptr) {
        fail("unrecognised command: " + arguments.command + " (run with --help for usage)");
        return std::nullopt;
    }
    if (words.size() < 3) {
        fail("usage: asset-registry " + arguments.command + " <store-directory> [options] (run with --help for usage)");
        return std::nullopt;
    }
    arguments.directory = words[2];
    for (std::size_t index = 3; index < words.size(); ++index) {
        const std::string_view token(words[index]);
        if (token.rfind("--", 0) != 0) {
            if (arguments.positional.size() == shape->operands) {
                fail("unexpected argument: " + words[index]);
                return std::nullopt;
            }
            arguments.positional.emplace_back(token);
            continue;
        }
        const std::size_t equals = token.find('=');
        const std::string name(token.substr(2, equals == std::string_view::npos ? equals : equals - 2));
        if (std::find(shape->options.begin(), shape->options.end(), name) == shape->options.end()) {
            fail(arguments.command + " has no option --" + name);
            return std::nullopt;
        }
        if (arguments.flag(name)) {
            fail("option --" + name + " is given more than once");
            return std::nullopt;
        }
        if (name == "json" || name == "clear-owner") {
            if (equals != std::string_view::npos) {
                fail("option --" + name + " takes no value");
                return std::nullopt;
            }
            arguments.options.emplace(name, "true");
            continue;
        }
        if (equals != std::string_view::npos) {
            arguments.options.emplace(name, std::string(token.substr(equals + 1)));
            continue;
        }
        if (index + 1 >= words.size() || words[index + 1].rfind("--", 0) == 0) {
            fail("option --" + name + " requires a value");
            return std::nullopt;
        }
        arguments.options.emplace(name, words[index + 1]);
        ++index;
    }
    return arguments;
}

/// The policy whose canonical rendering is `fingerprint`. The rendering is the only public
/// form in which a store names its policy, and a policy is nine rules of two values each.
[[nodiscard]] std::optional<RegistryPolicy> policy_from_fingerprint(const std::string& fingerprint) {
    for (unsigned bits = 0; bits < 512U; ++bits) {
        const auto rule = [bits](unsigned index) { return ((bits >> index) & 1U) != 0U; };
        RegistryPolicy policy;
        policy.serial_collision =
            rule(0) ? SerialCollisionPolicy::AllowReplacementOfTerminal : SerialCollisionPolicy::Reject;
        policy.identity_reuse = rule(1) ? IdentityReusePolicy::AllowAfterTerminal : IdentityReusePolicy::Forbid;
        policy.model_conflict = rule(2) ? ModelConflictPolicy::Reject : ModelConflictPolicy::Report;
        policy.revision_check = rule(3) ? RevisionCheckPolicy::RecordOnly : RevisionCheckPolicy::Enforce;
        policy.consistency.require_installed_for_active = rule(4);
        policy.consistency.require_installed_for_maintenance = rule(5);
        policy.consistency.require_staged_for_provisioned = rule(6);
        policy.consistency.require_terminal_for_superseded = rule(7);
        policy.require_terminal_before_supersede = rule(8);
        if (policy.to_canonical_string() == fingerprint) {
            return policy;
        }
    }
    return std::nullopt;
}

/// Opens the store under the policy it was written with. Opened under the default policy, a
/// store with other rules would be judged by rules it does not have, and the next mutation
/// would replace its policy.
[[nodiscard]] Outcome<std::shared_ptr<AssetRegistry>> open_store(const std::string& directory, StoreOpenMode mode,
                                                                 StoreOpenOptions options, RecoveryReport& report) {
    const std::filesystem::path path = path_from_text(directory);
    options.require_policy_match = true;
    auto registry = AssetRegistry::open(path, mode, options, report);
    if (registry || registry.error().code() != ErrorCode::InvalidConfiguration) {
        return registry;
    }
    RecoveryReport ignored;
    const auto reader = AssetRegistry::open(path, StoreOpenMode::ReadOnly, StoreOpenOptions{}, ignored);
    if (!reader) {
        return reader.error();
    }
    const auto policy = policy_from_fingerprint(reader.value()->store()->metadata().policy_fingerprint);
    if (!policy.has_value()) {
        return registry;
    }
    options.policy = *policy;
    return AssetRegistry::open(path, mode, options, report);
}

/// Says on the error stream that the answer comes from an older or repaired state.
void report_recovery(const RecoveryReport& report) {
    if (report.action == RecoveryAction::RolledBackToLastValid ||
        report.action == RecoveryAction::DamagedGenerationQuarantined) {
        std::fprintf(stderr, "warning: %s\n", report.detail.c_str());
    }
}

/// Opens the store read-only. A read-only open takes no lock, publishes no epoch,
/// and can run alongside a writer.
[[nodiscard]] std::shared_ptr<AssetRegistry> open_read_only(const std::string& directory, RecoveryReport& report) {
    auto registry = open_store(directory, StoreOpenMode::ReadOnly, StoreOpenOptions{}, report);
    if (!registry) {
        print_error(registry.error());
        return nullptr;
    }
    report_recovery(report);
    return registry.value();
}

/// Opens the store for reading and writing and arms one writer. The writer's
/// sequence continues from the recorded high-water mark for that identity, so a
/// command reissued with its idempotency key is recognised as a retry rather than
/// applied twice. Only a registration creates a store: every other mutation needs an
/// asset, and a mistyped directory must not become an empty store.
[[nodiscard]] std::shared_ptr<AssetRegistry> open_writer_store(const std::string& directory, StoreOpenMode mode,
                                                               RecoveryReport& report) {
    auto registry = open_store(directory, mode, StoreOpenOptions{}, report);
    if (!registry) {
        print_error(registry.error());
        return nullptr;
    }
    report_recovery(report);
    return registry.value();
}

/// The writer a mutation is attributed to. Checked before the store is opened, so that a
/// command without one leaves the store untouched.
[[nodiscard]] std::optional<WriterId> parse_writer(const Arguments& arguments) {
    const std::string writer_name = arguments.option_or("writer", "");
    if (writer_name.empty()) {
        fail("mutations require --writer <name> so the change is attributed and fenced");
        return std::nullopt;
    }
    const auto writer_id = WriterId::create(writer_name);
    if (!writer_id.has_value()) {
        fail("--writer is not a valid writer identity");
        return std::nullopt;
    }
    return *writer_id;
}

/// The envelope of mutation number `step` (counted from zero) of this command. A command
/// repeated with the key it carried before presents the sequence recorded for that key, so
/// the registry replays the recorded outcome; anything else presents the next sequence.
[[nodiscard]] MutationEnvelope envelope_for(const AssetRegistry& registry, WriterSession& session,
                                            const Arguments& arguments, std::size_t step) {
    const auto key = arguments.option("idempotency-key");
    if (key.has_value()) {
        const std::vector<MutationSequence> recorded = registry.recorded_sequences(session.writer(), *key);
        if (step < recorded.size()) {
            MutationEnvelope envelope;
            envelope.sequence = recorded[step];
            envelope.idempotency_key = key;
            envelope.reason = arguments.option_or("reason", "");
            return envelope;
        }
    }
    return session.advance(key, arguments.option_or("reason", ""));
}

[[nodiscard]] std::optional<AssetId> parse_identifier(std::string_view text) {
    const auto parsed = AssetId::parse(text);
    if (!parsed.has_value()) {
        fail("not a canonical asset identity (expected 8-4-4-4-12 lowercase hexadecimal): " + std::string(text));
        return std::nullopt;
    }
    return parsed;
}

[[nodiscard]] std::optional<RevisionExpectation> parse_expectation(const Arguments& arguments) {
    const auto value = arguments.option("expect-revision");
    if (!value.has_value() || *value == "any") {
        return RevisionExpectation{};
    }
    const auto parsed = AssetRevision::parse(*value);
    if (!parsed.has_value() || parsed->is_zero()) {
        fail("--expect-revision must be a canonical positive integer or 'any'");
        return std::nullopt;
    }
    return RevisionExpectation{*parsed};
}

/// Runs one mutation through the shared envelope so every mutating command has the
/// same authority, idempotency, and reporting behaviour.
void run_mutation(const Arguments& arguments,
                  const std::function<Outcome<MutationResult>(AssetRegistry&, WriterSession&,
                                                              const MutationEnvelope&)>& operation) {
    const auto writer_id = parse_writer(arguments);
    if (!writer_id.has_value()) {
        return;
    }
    RecoveryReport report;
    auto registry = open_writer_store(arguments.directory, StoreOpenMode::ReadWrite, report);
    if (registry == nullptr) {
        return;
    }
    auto session = registry->open_writer(*writer_id);
    if (!session) {
        print_error(session.error());
        return;
    }
    WriterSession armed = session.value();
    const MutationEnvelope envelope = envelope_for(*registry, armed, arguments, 0);
    auto result = operation(*registry, armed, envelope);
    if (!result) {
        print_error(result.error());
        (void)registry->close();
        return;
    }
    std::printf("applied revision=%s sequence=%s%s\n", result.value().revision.to_string().c_str(),
                result.value().published_sequence.has_value()
                    ? result.value().published_sequence->to_string().c_str()
                    : "replayed",
                result.value().idempotent_replay ? " (replayed from the recorded outcome)" : "");
    (void)registry->close();
}

void command_info(const Arguments& arguments) {
    RecoveryReport report;
    auto registry = open_read_only(arguments.directory, report);
    if (registry == nullptr) {
        return;
    }
    const Snapshot snapshot = registry->snapshot();
    const InventorySummary summary = snapshot.summary();
    const StoreMetadata metadata = registry->store() != nullptr ? registry->store()->metadata() : StoreMetadata{};
    std::printf("store:              %s\n", text_from_path(std::filesystem::absolute(path_from_text(arguments.directory))).c_str());
    std::printf("store format:       %s\n", metadata.format_version.to_string().c_str());
    std::printf("registry epoch:     %s\n", snapshot.epoch().to_string().c_str());
    std::printf("published sequence: %s\n", snapshot.published_sequence().to_string().c_str());
    std::printf("last writer:        %s\n", metadata.last_writer.empty() ? "(none)" : metadata.last_writer.c_str());
    std::printf("assets:             %llu\n", static_cast<unsigned long long>(summary.total_assets));
    std::printf("references:         %llu\n", static_cast<unsigned long long>(summary.total_references));
    std::printf("provenance steps:   %llu\n", static_cast<unsigned long long>(summary.total_provenance_steps));
    std::printf("estimated bytes:    %llu\n", static_cast<unsigned long long>(snapshot.estimated_bytes()));
    std::printf("last recovery:      %s\n", std::string(to_string(report.action)).c_str());
    if (!report.detail.empty()) {
        std::printf("recovery detail:    %s\n", report.detail.c_str());
    }
    for (const std::string& name : report.affected_files) {
        std::printf("affected file:      %s\n", name.c_str());
    }
    if (registry->store() != nullptr) {
        std::printf("retained generations: %s\n", registry->store()->retained_generations().size() == 0
                                                      ? "(none recorded)"
                                                      : registry->store()->retained_generations().back().c_str());
        std::printf("generations kept:   %u\n", registry->store()->retained_generation_count());
    }
    std::printf("policy fingerprint: %s\n", snapshot.policy().to_canonical_string().c_str());
    const RegistryLimits& bounds = registry->limits();
    std::printf("bounds:             max_assets=%llu max_registry_bytes=%llu max_retained_generations=%u (see limits)\n",
                static_cast<unsigned long long>(bounds.max_assets),
                static_cast<unsigned long long>(bounds.max_registry_bytes), bounds.max_retained_generations);
    (void)registry->close();
}

void command_list(const Arguments& arguments) {
    RecoveryReport report;
    auto registry = open_read_only(arguments.directory, report);
    if (registry == nullptr) {
        return;
    }
    const Snapshot snapshot = registry->snapshot();
    std::size_t limit = 100;
    if (const auto value = arguments.option("limit"); value.has_value()) {
        const auto parsed = parse_canonical_unsigned(*value);
        if (!parsed.has_value()) {
            fail("--limit must be a canonical non-negative integer");
            (void)registry->close();
            return;
        }
        limit = static_cast<std::size_t>(*parsed);
    }
    std::size_t shown = 0;
    // The machine-readable form is one JSON object per line and nothing else.
    std::FILE* const remarks = arguments.flag("json") ? stderr : stdout;
    const std::vector<AssetView> records = snapshot.records();
    for (const AssetView& view : records) {
        if (shown >= limit) {
            std::fprintf(remarks, "... %llu more record(s) not shown; raise --limit to see them\n",
                         static_cast<unsigned long long>(records.size() - shown));
            break;
        }
        if (arguments.flag("json")) {
            const std::string class_token(to_string(view.asset_class));
            const std::string lifecycle_token(to_string(view.state.lifecycle));
            const std::string installation_token(to_string(view.state.installation));
            std::printf("{\"asset_id\":\"%s\",\"display_name\":\"%s\",\"asset_class\":\"%s\","
                        "\"lifecycle\":\"%s\",\"installation\":\"%s\",\"revision\":%s,\"generation\":%s}\n",
                        view.id.to_string().c_str(), escape_json(view.metadata.display_name).c_str(),
                        class_token.c_str(), lifecycle_token.c_str(), installation_token.c_str(),
                        view.revision.to_string().c_str(), view.generation.to_string().c_str());
        } else {
            std::printf("%s  %-23.*s %-14.*s %-11.*s rev=%-4s gen=%s  %s\n", view.id.to_string().c_str(),
                        static_cast<int>(to_string(view.asset_class).size()), to_string(view.asset_class).data(),
                        static_cast<int>(to_string(view.state.lifecycle).size()),
                        to_string(view.state.lifecycle).data(),
                        static_cast<int>(to_string(view.state.installation).size()),
                        to_string(view.state.installation).data(), view.revision.to_string().c_str(),
                        view.generation.to_string().c_str(), view.metadata.display_name.c_str());
        }
        ++shown;
    }
    std::fprintf(remarks, "%llu record(s); %zu shown\n", static_cast<unsigned long long>(records.size()), shown);
    (void)registry->close();
}

void command_show(const Arguments& arguments) {
    if (arguments.positional.empty()) {
        fail("show requires an asset identity");
        return;
    }
    const auto identifier = parse_identifier(arguments.positional.front());
    if (!identifier.has_value()) {
        return;
    }
    RecoveryReport report;
    auto registry = open_read_only(arguments.directory, report);
    if (registry == nullptr) {
        return;
    }
    const Snapshot snapshot = registry->snapshot();
    const auto view = snapshot.find(*identifier);
    if (!view.has_value()) {
        refuse("asset is not present in this store: " + identifier->to_string());
        (void)registry->close();
        return;
    }
    std::printf("asset_id:        %s\n", view->id.to_string().c_str());
    std::printf("asset_class:     %.*s\n", static_cast<int>(to_string(view->asset_class).size()),
                to_string(view->asset_class).data());
    std::printf("generation:      %s\n", view->generation.to_string().c_str());
    std::printf("revision:        %s\n", view->revision.to_string().c_str());
    std::printf("last_sequence:   %s\n", view->last_sequence.to_string().c_str());
    std::printf("display_name:    %s\n", view->metadata.display_name.c_str());
    std::printf("owner:           %s\n",
                view->metadata.owner.has_value() ? view->metadata.owner->text().c_str() : "(unknown)");
    std::printf("site:            %s\n",
                view->metadata.site.has_value() ? view->metadata.site->text().c_str() : "(unknown)");
    std::printf("notes:           %s\n", view->metadata.notes.c_str());
    std::printf("manufacturer:    %s\n", view->serial_identity.manufacturer().name().c_str());
    std::printf("serial:          %s\n", view->serial_identity.serial().text().c_str());
    std::printf("model:           %s\n",
                view->serial_identity.model().has_value() ? view->serial_identity.model()->text().c_str()
                                                          : "(unknown)");
    std::printf("serial_key:      %s\n", view->serial_identity.canonical_key().c_str());
    std::printf("lifecycle:       %.*s\n", static_cast<int>(to_string(view->state.lifecycle).size()),
                to_string(view->state.lifecycle).data());
    std::printf("installation:    %.*s\n", static_cast<int>(to_string(view->state.installation).size()),
                to_string(view->state.installation).data());
    for (const auto& label : view->metadata.labels) {
        std::printf("label:           %s=%s\n", label.first.c_str(), label.second.c_str());
    }
    for (const Reference& reference : view->references) {
        std::printf("reference:       %s evidence=%.*s\n", reference.canonical().c_str(),
                    static_cast<int>(to_string(reference.evidence()).size()), to_string(reference.evidence()).data());
    }
    if (view->supersedes.has_value()) {
        std::printf("supersedes:      %s cause=%.*s\n", view->supersedes->predecessor.to_string().c_str(),
                    static_cast<int>(to_string(view->supersedes->cause).size()),
                    to_string(view->supersedes->cause).data());
        std::printf("supersede note:  %s\n", view->supersedes->note.c_str());
    }
    if (view->history != nullptr) {
        for (const AssetIncarnation& incarnation : *view->history) {
            std::printf("previous:        generation=%s serial=%s lifecycle=%.*s closed_at=%s\n",
                        incarnation.generation.to_string().c_str(), incarnation.serial_identity.to_string().c_str(),
                        static_cast<int>(to_string(incarnation.state.lifecycle).size()),
                        to_string(incarnation.state.lifecycle).data(), incarnation.closed_at.to_string().c_str());
        }
    }
    if (view->provenance != nullptr) {
        std::printf("provenance (%zu retained step(s)):\n", view->provenance->size());
        for (const ProvenanceStep& step : *view->provenance) {
            std::printf("  %s rev=%-4s %-24.*s %-10.*s %s %s\n", step.sequence.to_string().c_str(),
                        step.revision.to_string().c_str(), static_cast<int>(to_string(step.action).size()),
                        to_string(step.action).data(), static_cast<int>(to_string(step.origin).size()),
                        to_string(step.origin).data(),
                        step.recorded_at.has_value() ? step.recorded_at->to_rfc3339().c_str() : "(no timestamp)",
                        step.change.c_str());
        }
    }
    (void)registry->close();
}

void command_lineage(const Arguments& arguments) {
    if (arguments.positional.empty()) {
        fail("lineage requires an asset identity");
        return;
    }
    const auto identifier = parse_identifier(arguments.positional.front());
    if (!identifier.has_value()) {
        return;
    }
    RecoveryReport report;
    auto registry = open_read_only(arguments.directory, report);
    if (registry == nullptr) {
        return;
    }
    const Snapshot snapshot = registry->snapshot();
    auto chain = snapshot.lineage(*identifier);
    if (!chain) {
        print_error(chain.error());
        (void)registry->close();
        return;
    }
    std::printf("asset:        %s\n", identifier->to_string().c_str());
    std::printf("termination:  %.*s\n", static_cast<int>(to_string(chain.value().termination).size()),
                to_string(chain.value().termination).data());
    std::printf("predecessors (%zu, nearest first):\n", chain.value().predecessors.size());
    for (const AssetId& ancestor : chain.value().predecessors) {
        const auto view = snapshot.find(ancestor);
        std::printf("  %s  %s\n", ancestor.to_string().c_str(),
                    view.has_value() ? view->metadata.display_name.c_str() : "(not present in this store)");
    }
    std::printf("successors (%zu):\n", chain.value().successors.size());
    for (const AssetId& successor : chain.value().successors) {
        const auto view = snapshot.find(successor);
        std::printf("  %s  %s\n", successor.to_string().c_str(),
                    view.has_value() ? view->metadata.display_name.c_str() : "(not present in this store)");
    }
    if (chain.value().successors_truncated) {
        std::printf("note: the successor list was truncated at the configured fan-out bound\n");
    }
    (void)registry->close();
}

/// What the open for an audit found wrong with the store files, empty when nothing is.
[[nodiscard]] std::string file_finding(const Outcome<std::shared_ptr<AssetRegistry>>& opened,
                                       const RecoveryReport& report) {
    if (!opened) {
        return opened.error().to_string();
    }
    if (report.action != RecoveryAction::None) {
        return report.detail;
    }
    if (!opened.value()->published_sequence().is_zero() && opened.value()->store()->retained_generations().empty()) {
        return "the store has published transaction " + opened.value()->published_sequence().to_string() +
               ", and no generation file is left";
    }
    return std::string();
}

void command_verify(const Arguments& arguments) {
    RecoveryReport report;
    StoreOpenOptions options;
    options.deep_verify_all_generations = true;
    options.deep_verify_chain = true;
    auto opened = open_store(arguments.directory, StoreOpenMode::ReadOnly, options, report);
    std::string finding = file_finding(opened, report);
    // A writer may commit while the files are read, and then two of them do not belong
    // together for a moment. Damage is what a second look finds unchanged.
    for (int look = 0; look < 20 && !finding.empty(); ++look) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        report = RecoveryReport{};
        opened = open_store(arguments.directory, StoreOpenMode::ReadOnly, options, report);
        const std::string again = file_finding(opened, report);
        const bool unchanged = again == finding;
        finding = again;
        if (unchanged) {
            break;
        }
    }
    if (!opened) {
        print_error(opened.error());
        return;
    }
    const std::shared_ptr<AssetRegistry> registry = opened.value();
    const Snapshot snapshot = registry->snapshot();
    const ConflictReport conflicts = snapshot.audit_conflicts();
    std::printf("store:                 %s\n", text_from_path(std::filesystem::absolute(path_from_text(arguments.directory))).c_str());
    std::printf("recovery action:       %s\n", std::string(to_string(report.action)).c_str());
    std::printf("recovery modified:     %s\n", report.store_modified ? "yes" : "no");
    std::printf("content rolled back:   %s\n", report.content_rolled_back ? "yes" : "no");
    std::printf("epoch:                 %s\n", snapshot.epoch().to_string().c_str());
    std::printf("published sequence:    %s\n", snapshot.published_sequence().to_string().c_str());
    std::printf("assets:                %llu\n", static_cast<unsigned long long>(snapshot.size()));
    std::printf("duplicate serial keys: %zu\n", conflicts.duplicate_serial_keys.size());
    std::printf("model conflicts:       %zu\n", conflicts.model_conflicts.size());
    std::printf("dangling predecessors: %zu\n", conflicts.dangling_predecessors.size());
    std::printf("state inconsistencies: %zu\n", conflicts.state_inconsistencies.size());
    std::printf("supersession mismatch: %zu\n", conflicts.supersession_state_mismatches.size());

    std::size_t chain_failures = 0;
    for (const AssetId& identifier : snapshot.ids()) {
        const auto chain = snapshot.lineage(identifier, limits::kMaxLineageDepth);
        if (!chain) {
            std::printf("lineage failure:       %s: %s\n", identifier.to_string().c_str(),
                        chain.error().to_string().c_str());
            ++chain_failures;
        }
    }
    std::printf("lineage failures:      %zu\n", chain_failures);
    if (!finding.empty()) {
        std::printf("store files:           %s\n", finding.c_str());
        for (const std::string& name : report.affected_files) {
            std::printf("affected file:         %s\n", name.c_str());
        }
    }
    const bool clean = conflicts.clean() && chain_failures == 0 && finding.empty();
    std::printf("result:                %s\n", clean ? "consistent" : "INCONSISTENT");
    if (!clean) {
        g_exit_code = 1;
    }
    (void)registry->close();
}

void command_states(const Arguments&) {
    std::printf("lifecycle transitions (from -> permitted next):\n");
    for (std::size_t index = 0; index < lifecycle_state_count(); ++index) {
        const LifecycleState from = lifecycle_states()[index];
        std::printf("  %-16.*s ->", static_cast<int>(to_string(from).size()), to_string(from).data());
        const std::vector<LifecycleState> successors = legal_successors(from);
        if (successors.empty()) {
            std::printf(" (terminal)");
        }
        for (const LifecycleState target : successors) {
            std::printf(" %.*s", static_cast<int>(to_string(target).size()), to_string(target).data());
        }
        std::printf("\n");
    }
    std::printf("installation transitions (from -> permitted next):\n");
    for (std::size_t index = 0; index < installation_state_count(); ++index) {
        const InstallationState from = installation_states()[index];
        std::printf("  %-16.*s ->", static_cast<int>(to_string(from).size()), to_string(from).data());
        const std::vector<InstallationState> successors = legal_successors(from);
        if (successors.empty()) {
            std::printf(" (terminal)");
        }
        for (const InstallationState target : successors) {
            std::printf(" %.*s", static_cast<int>(to_string(target).size()), to_string(target).data());
        }
        std::printf("\n");
    }
    std::printf("cross-dimension consistency rules:\n");
    const StateConsistencyRules& rules = default_consistency_rules();
    std::printf("  active requires installed:        %s\n", rules.require_installed_for_active ? "yes" : "no");
    std::printf("  maintenance requires installed:   %s\n", rules.require_installed_for_maintenance ? "yes" : "no");
    std::printf("  provisioned requires staged:      %s\n", rules.require_staged_for_provisioned ? "yes" : "no");
    std::printf("  superseded requires terminal:     %s\n", rules.require_terminal_for_superseded ? "yes" : "no");
    std::printf("terminal lifecycle states: decommissioned, disposed\n");
}

void command_classes(const Arguments&) {
    for (std::size_t index = 0; index < known_asset_class_count(); ++index) {
        const AssetClass value = *known_asset_classes()[index];
        std::printf("%-32.*s %.*s\n", static_cast<int>(to_string(value).size()), to_string(value).data(),
                    static_cast<int>(describe(value).size()), describe(value).data());
    }
    std::printf("%-32s %s\n", "unknown", "(rejected at registration; never stored)");
}

void print_bound(const char* name, unsigned long long configured, unsigned long long fallback) {
    if (configured == fallback) {
        std::printf("%s=%llu\n", name, configured);
    } else {
        std::printf("%s=%llu (default %llu)\n", name, configured, fallback);
    }
}

void command_limits(const Arguments& arguments) {
    RecoveryReport report;
    auto registry = open_read_only(arguments.directory, report);
    if (registry == nullptr) {
        return;
    }
    const RegistryLimits& limits = registry->limits();
    const RegistryLimits& defaults = default_limits();
    print_bound("max_assets", limits.max_assets, defaults.max_assets);
    print_bound("max_references_per_asset", limits.max_references_per_asset, defaults.max_references_per_asset);
    print_bound("max_labels_per_asset", limits.max_labels_per_asset, defaults.max_labels_per_asset);
    print_bound("max_label_value_bytes", limits.max_label_value_bytes, defaults.max_label_value_bytes);
    print_bound("max_provenance_per_asset", limits.max_provenance_per_asset, defaults.max_provenance_per_asset);
    print_bound("max_generations_per_asset", limits.max_generations_per_asset, defaults.max_generations_per_asset);
    print_bound("max_display_name_bytes", limits.max_display_name_bytes, defaults.max_display_name_bytes);
    print_bound("max_document_bytes", limits.max_document_bytes, defaults.max_document_bytes);
    print_bound("max_import_records", limits.max_import_records, defaults.max_import_records);
    print_bound("max_export_records", limits.max_export_records, defaults.max_export_records);
    print_bound("max_registry_bytes", limits.max_registry_bytes, defaults.max_registry_bytes);
    print_bound("max_idempotency_records_per_writer", limits.max_idempotency_records_per_writer,
                defaults.max_idempotency_records_per_writer);
    print_bound("max_tracked_writers", limits.max_tracked_writers, defaults.max_tracked_writers);
    print_bound("max_orphan_temporaries", limits.max_orphan_temporaries, defaults.max_orphan_temporaries);
    print_bound("max_retained_generations", limits.max_retained_generations, defaults.max_retained_generations);
    print_bound("max_traversal_depth", limits.max_traversal_depth, defaults.max_traversal_depth);
    std::printf("max_lineage_depth=%zu\n", limits::kMaxLineageDepth);
    std::printf("max_lineage_fanout=%zu\n", limits::kMaxLineageFanout);
    (void)registry->close();
}

/// True when writing `file` would put it into the store directory or below it.
[[nodiscard]] bool lies_inside(const std::filesystem::path& file, const std::filesystem::path& directory) {
    std::error_code error;
    const std::filesystem::path full = std::filesystem::absolute(file, error);
    const std::filesystem::path resolved = std::filesystem::weakly_canonical(full, error);
    std::filesystem::path folder = (resolved.empty() ? full : resolved).parent_path();
    for (;;) {
        if (std::filesystem::equivalent(folder, directory, error)) {
            return true;
        }
        const std::filesystem::path above = folder.parent_path();
        if (above.empty() || above == folder) {
            return false;
        }
        folder = above;
    }
}

/// Writes `text` and answers whether every byte reached the file.
[[nodiscard]] bool write_whole(const std::filesystem::path& path, const std::string& text) {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream.write(text.data(), static_cast<std::streamsize>(text.size()));
    stream.close();
    return !stream.fail();
}

/// Puts the document at `target` in one step: written beside it first, it replaces a file of
/// an earlier export only when it is complete. False leaves an existing file as it was.
[[nodiscard]] bool write_output_file(const std::filesystem::path& target, const std::string& text) {
    std::error_code error;
    const std::filesystem::file_status status = std::filesystem::status(target, error);
    std::filesystem::path destination = target;
    if (std::filesystem::exists(status)) {
        if (!std::filesystem::is_regular_file(status)) {
            // A pipe or a device takes the bytes; it is never replaced by a file.
            return write_whole(target, text);
        }
        const std::filesystem::path resolved = std::filesystem::canonical(target, error);
        if (!error) {
            destination = resolved;
        }
        // A file that must not be written to is not replaced either.
        const std::ofstream probe(destination, std::ios::binary | std::ios::app);
        if (!probe) {
            return false;
        }
    }
#ifdef _WIN32
    const auto process = static_cast<unsigned long long>(::GetCurrentProcessId());
#else
    const auto process = static_cast<unsigned long long>(::getpid());
#endif
    std::filesystem::path staged = destination;
    staged += "." + std::to_string(process) + ".part";
    bool written = write_whole(staged, text);
    if (written && std::filesystem::exists(status)) {
        std::filesystem::permissions(staged, status.permissions(), error);
    }
    if (written) {
        std::filesystem::rename(staged, destination, error);
        written = !error;
    }
    if (!written) {
        std::filesystem::remove(staged, error);
    }
    return written;
}

void command_export(const Arguments& arguments) {
    if (const auto path = arguments.option("out");
        path.has_value() && lies_inside(path_from_text(*path), path_from_text(arguments.directory))) {
        fail("--out must not name a file inside the store directory: " + *path);
        return;
    }
    RecoveryReport report;
    auto registry = open_read_only(arguments.directory, report);
    if (registry == nullptr) {
        return;
    }
    ExportOptions options;
    if (const auto format = arguments.option("format"); format.has_value()) {
        const auto parsed = export_format_from_token(*format);
        if (!parsed.has_value()) {
            fail("--format must be canonical_json, compact_json, or newline_delimited_json");
            (void)registry->close();
            return;
        }
        options.format = *parsed;
    }
    ExportReport export_report;
    auto document = registry->export_document(options, export_report);
    if (!document) {
        print_error(document.error());
        (void)registry->close();
        return;
    }
    if (const auto path = arguments.option("out"); path.has_value()) {
        if (!write_output_file(path_from_text(*path), document.value())) {
            refuse("cannot write the output file: " + *path);
            (void)registry->close();
            return;
        }
        std::printf("wrote %llu record(s), %llu bytes to %s\n",
                    static_cast<unsigned long long>(export_report.records_exported),
                    static_cast<unsigned long long>(export_report.bytes_written), path->c_str());
    } else {
#ifdef _WIN32
        // The document has one form, byte for byte; text mode would change its line ends.
        (void)::_setmode(::_fileno(stdout), _O_BINARY);
#endif
        std::fwrite(document.value().data(), 1, document.value().size(), stdout);
    }
    (void)registry->close();
}

/// Reads a record file. A file above the document bound is not read to its end: the first
/// bytes past the bound are enough for the parser to refuse it.
[[nodiscard]] std::optional<std::string> read_record_file(const std::string& name) {
    std::ifstream stream(path_from_text(name), std::ios::binary);
    if (!stream) {
        return std::nullopt;
    }
    std::string text;
    std::vector<char> buffer(65536);
    while (text.size() <= default_limits().max_document_bytes) {
        stream.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        if (stream.gcount() <= 0) {
            break;
        }
        text.append(buffer.data(), static_cast<std::size_t>(stream.gcount()));
    }
    if (stream.bad()) {
        return std::nullopt;
    }
    return text;
}

void command_register(const Arguments& arguments) {
    if (arguments.positional.empty()) {
        fail("register requires a path to a canonical JSON asset record");
        return;
    }
    const auto writer_id = parse_writer(arguments);
    if (!writer_id.has_value()) {
        return;
    }
    const auto document = read_record_file(arguments.positional.front());
    if (!document.has_value()) {
        refuse("cannot read the asset record file: " + arguments.positional.front());
        return;
    }
    const auto parsed = parse_import_asset_json(*document, default_limits());
    if (!parsed) {
        print_error(parsed.error());
        return;
    }
    RecoveryReport report;
    auto registry = open_writer_store(arguments.directory, StoreOpenMode::CreateIfMissing, report);
    if (registry == nullptr) {
        return;
    }
    auto session = registry->open_writer(*writer_id);
    if (!session) {
        print_error(session.error());
        (void)registry->close();
        return;
    }
    WriterSession armed = session.value();
    const MutationEnvelope envelope = envelope_for(*registry, armed, arguments, 0);

    RegisterAssetRequest request;
    request.id_mode = AssetIdMode::CallerSupplied;
    request.id = parsed.value().id;
    request.asset_class = parsed.value().asset_class;
    request.serial_identity = parsed.value().serial_identity;
    request.metadata = parsed.value().metadata;
    request.references = parsed.value().references;
    request.lifecycle = parsed.value().state.lifecycle;
    request.installation = parsed.value().state.installation;
    request.supersedes = parsed.value().supersedes;
    request.supersession_cause = parsed.value().supersession_cause;

    auto result = registry->register_asset(armed, envelope, request);
    if (!result) {
        print_error(result.error());
        (void)registry->close();
        return;
    }
    std::printf("registered %s revision=%s%s\n", result.value().id.to_string().c_str(),
                result.value().revision.to_string().c_str(),
                result.value().idempotent_replay ? " (replayed from the recorded outcome)" : "");
    (void)registry->close();
}

void command_set_metadata(const Arguments& arguments) {
    if (arguments.positional.empty()) {
        fail("set-metadata requires an asset identity");
        return;
    }
    const auto identifier = parse_identifier(arguments.positional.front());
    if (!identifier.has_value()) {
        return;
    }
    const auto expectation = parse_expectation(arguments);
    if (!expectation.has_value()) {
        return;
    }
    MetadataPatch patch;
    if (const auto name = arguments.option("name"); name.has_value()) {
        patch.display_name = *name;
    }
    if (const auto value = arguments.option("owner"); value.has_value()) {
        const auto parsed = OwnerId::create(*value);
        if (!parsed.has_value()) {
            fail("--owner is not a valid owner identifier");
            return;
        }
        patch.owner = *parsed;
    }
    if (arguments.flag("clear-owner")) {
        if (patch.owner.has_value()) {
            fail("--owner and --clear-owner contradict each other");
            return;
        }
        patch.clear_owner = true;
    }
    if (const auto value = arguments.option("site"); value.has_value()) {
        const auto parsed = LocationId::create(*value);
        if (!parsed.has_value()) {
            fail("--site is not a valid location identifier");
            return;
        }
        patch.site = *parsed;
    }
    if (const auto value = arguments.option("notes"); value.has_value()) {
        patch.notes = *value;
    }
    if (const auto value = arguments.option("label"); value.has_value()) {
        const std::size_t equals = value->find('=');
        if (equals == std::string::npos) {
            fail("--label must be written key=value");
            return;
        }
        patch.set_labels.emplace_back(value->substr(0, equals), value->substr(equals + 1));
    }
    if (const auto value = arguments.option("remove-label"); value.has_value()) {
        patch.remove_labels.push_back(*value);
    }
    run_mutation(arguments, [&](AssetRegistry& registry, WriterSession& session,
                                const MutationEnvelope& envelope) {
        return registry.update_metadata(session, envelope, *identifier, *expectation, patch);
    });
}

void command_set_state(const Arguments& arguments) {
    if (arguments.positional.empty()) {
        fail("set-state requires an asset identity");
        return;
    }
    const auto identifier = parse_identifier(arguments.positional.front());
    if (!identifier.has_value()) {
        return;
    }
    const auto expectation = parse_expectation(arguments);
    if (!expectation.has_value()) {
        return;
    }
    const auto lifecycle_text = arguments.option("lifecycle");
    const auto installation_text = arguments.option("installation");
    if (!lifecycle_text.has_value() && !installation_text.has_value()) {
        fail("set-state requires --lifecycle and/or --installation");
        return;
    }
    std::optional<LifecycleState> lifecycle;
    if (lifecycle_text.has_value()) {
        lifecycle = lifecycle_state_from_token(*lifecycle_text);
        if (!lifecycle.has_value()) {
            fail("--lifecycle is not a recognised state token");
            return;
        }
    }
    std::optional<InstallationState> installation;
    if (installation_text.has_value()) {
        installation = installation_state_from_token(*installation_text);
        if (!installation.has_value()) {
            fail("--installation is not a recognised state token");
            return;
        }
    }
    // Two transitions are two publications, not one: the CLI performs them in
    // order and reports the final revision, so the recorded history shows both
    // steps exactly as the API recorded them.
    const auto writer_id = parse_writer(arguments);
    if (!writer_id.has_value()) {
        return;
    }
    RecoveryReport report;
    auto registry = open_writer_store(arguments.directory, StoreOpenMode::ReadWrite, report);
    if (registry == nullptr) {
        return;
    }
    auto session = registry->open_writer(*writer_id);
    if (!session) {
        print_error(session.error());
        (void)registry->close();
        return;
    }
    WriterSession armed = session.value();
    if (installation.has_value() && lifecycle.has_value()) {
        // A command that is refused changes nothing: when the second transition cannot
        // follow the first one, the first one is not made. A retry is left to its records.
        const auto key = arguments.option("idempotency-key");
        const bool retry = key.has_value() && !registry->recorded_sequences(*writer_id, *key).empty();
        const Snapshot snapshot = registry->snapshot();
        const auto view = snapshot.find(*identifier);
        if (!retry && view.has_value() &&
            is_legal_installation_transition(view->state.installation, *installation)) {
            std::optional<Error> refusal;
            if (!is_legal_lifecycle_transition(view->state.lifecycle, *lifecycle)) {
                refusal = Error(ErrorCode::IllegalLifecycleTransition,
                                explain_lifecycle_rejection(view->state.lifecycle, *lifecycle));
            } else if (const auto problem =
                           check_state_consistency(*lifecycle, *installation, registry->policy().consistency);
                       problem.has_value()) {
                refusal = Error(ErrorCode::LifecycleInvariantViolation,
                                "the transition would leave the record in an inconsistent state: " + *problem);
            }
            if (refusal.has_value()) {
                print_error(*refusal);
                (void)registry->close();
                return;
            }
        }
    }
    bool applied = false;
    bool replayed = true;
    AssetRevision last{};
    if (installation.has_value()) {
        const MutationEnvelope envelope = envelope_for(*registry, armed, arguments, 0);
        auto result = registry->transition_installation(armed, envelope, *identifier, *expectation, *installation);
        if (!result) {
            print_error(result.error());
            (void)registry->close();
            return;
        }
        last = result.value().revision;
        replayed = replayed && result.value().idempotent_replay;
        applied = true;
    }
    if (lifecycle.has_value()) {
        const MutationEnvelope envelope = envelope_for(*registry, armed, arguments, applied ? 1U : 0U);
        const RevisionExpectation next_expectation = applied ? RevisionExpectation{last} : *expectation;
        auto result = registry->transition_lifecycle(armed, envelope, *identifier, next_expectation, *lifecycle);
        if (!result) {
            print_error(result.error());
            (void)registry->close();
            return;
        }
        last = result.value().revision;
        replayed = replayed && result.value().idempotent_replay;
    }
    std::printf("applied revision=%s%s\n", last.to_string().c_str(),
                replayed ? " (replayed from the recorded outcome)" : "");
    (void)registry->close();
}

/// Builds the reference a command named, or reports which target was missing.
[[nodiscard]] std::optional<Reference> reference_from(const Arguments& arguments, bool& reported) {
    reported = false;
    ReferenceEvidence evidence = ReferenceEvidence::Unverified;
    if (const auto value = arguments.option("evidence"); value.has_value()) {
        const auto parsed = reference_evidence_from_token(*value);
        if (!parsed.has_value()) {
            fail("--evidence must be unverified, verified, or stale");
            reported = true;
            return std::nullopt;
        }
        evidence = *parsed;
    }
    int targets = 0;
    std::optional<Reference> reference;
    if (const auto value = arguments.option("capability"); value.has_value()) {
        ++targets;
        const auto parsed = CapabilityReference::create(*value);
        if (!parsed.has_value()) {
            fail("--capability is not a valid namespace:path reference");
            reported = true;
            return std::nullopt;
        }
        reference = Reference::capability(*parsed, evidence);
    }
    if (const auto value = arguments.option("location"); value.has_value()) {
        ++targets;
        const auto parsed = LocationId::create(*value);
        if (!parsed.has_value()) {
            fail("--location is not a valid location identifier");
            reported = true;
            return std::nullopt;
        }
        reference = Reference::location(*parsed, evidence);
    }
    if (const auto value = arguments.option("rack"); value.has_value()) {
        ++targets;
        const auto parsed = RackId::create(*value);
        if (!parsed.has_value()) {
            fail("--rack is not a valid rack identifier");
            reported = true;
            return std::nullopt;
        }
        reference = Reference::rack(*parsed, evidence);
    }
    if (const auto value = arguments.option("external"); value.has_value()) {
        ++targets;
        const std::size_t slash = value->find('/');
        if (slash == std::string::npos) {
            fail("--external must be written kind/id");
            reported = true;
            return std::nullopt;
        }
        const auto parsed = ExternalObjectReference::create(value->substr(0, slash), value->substr(slash + 1));
        if (!parsed.has_value()) {
            fail("--external is not a valid external object reference");
            reported = true;
            return std::nullopt;
        }
        reference = Reference::external_object(*parsed, evidence);
    }
    if (targets != 1) {
        fail("exactly one of --capability, --location, --rack, or --external is required");
        reported = true;
        return std::nullopt;
    }
    return reference;
}

void command_attach(const Arguments& arguments) {
    if (arguments.positional.empty()) {
        fail("attach requires an asset identity");
        return;
    }
    const auto identifier = parse_identifier(arguments.positional.front());
    if (!identifier.has_value()) {
        return;
    }
    const auto expectation = parse_expectation(arguments);
    if (!expectation.has_value()) {
        return;
    }
    bool reported = false;
    const auto reference = reference_from(arguments, reported);
    if (reported || !reference.has_value()) {
        return;
    }
    run_mutation(arguments, [&](AssetRegistry& registry, WriterSession& session,
                                const MutationEnvelope& envelope) {
        return registry.attach_reference(session, envelope, *identifier, *expectation, *reference);
    });
}

void command_detach(const Arguments& arguments) {
    if (arguments.positional.empty()) {
        fail("detach requires an asset identity");
        return;
    }
    const auto identifier = parse_identifier(arguments.positional.front());
    if (!identifier.has_value()) {
        return;
    }
    const auto expectation = parse_expectation(arguments);
    if (!expectation.has_value()) {
        return;
    }
    bool reported = false;
    const auto reference = reference_from(arguments, reported);
    if (reported || !reference.has_value()) {
        return;
    }
    run_mutation(arguments, [&](AssetRegistry& registry, WriterSession& session,
                                const MutationEnvelope& envelope) {
        return registry.detach_reference(session, envelope, *identifier, *expectation, *reference);
    });
}

void command_link_replacement(const Arguments& arguments) {
    if (arguments.positional.empty()) {
        fail("link-replacement requires the successor asset identity");
        return;
    }
    const auto successor = parse_identifier(arguments.positional.front());
    if (!successor.has_value()) {
        return;
    }
    const auto expectation = parse_expectation(arguments);
    if (!expectation.has_value()) {
        return;
    }
    const auto predecessor_text = arguments.option("predecessor");
    if (!predecessor_text.has_value()) {
        fail("link-replacement requires --predecessor <asset-id>");
        return;
    }
    const auto predecessor = AssetId::parse(*predecessor_text);
    if (!predecessor.has_value()) {
        fail("--predecessor is not a canonical asset identity");
        return;
    }
    ReplacementCause cause = ReplacementCause::Unknown;
    if (const auto value = arguments.option("cause"); value.has_value()) {
        const auto parsed = replacement_cause_from_token(*value);
        if (!parsed.has_value()) {
            fail("--cause is not a recognised replacement cause token");
            return;
        }
        cause = *parsed;
    }
    const std::string note = arguments.option_or("note", "");
    run_mutation(arguments, [&](AssetRegistry& registry, WriterSession& session,
                                const MutationEnvelope& envelope) {
        return registry.link_replacement(session, envelope, *successor, *expectation, *predecessor, cause, note);
    });
}

/// Output that did not arrive is no success, whatever the command did.
[[nodiscard]] int finish(int code) {
    if (std::fflush(stdout) != 0 || std::ferror(stdout) != 0) {
        std::fprintf(stderr, "error: the output could not be written\n");
        return code == 0 ? 1 : code;
    }
    return code;
}

[[nodiscard]] int run(int argc, char** argv) {
    const auto words = command_line(argc, argv);
    if (!words.has_value()) {
        fail("the command line is not valid text");
        return 2;
    }
    if (words->size() < 2) {
        print_usage();
        return 2;
    }
    if ((*words)[1] == "--help" || (words->size() == 2 && ((*words)[1] == "-h" || (*words)[1] == "help"))) {
        print_usage();
        return 0;
    }
    const auto arguments = parse_arguments(*words);
    if (!arguments.has_value()) {
        return 2;
    }
    const std::string& command = arguments->command;
    if (command == "info") {
        command_info(*arguments);
    } else if (command == "list") {
        command_list(*arguments);
    } else if (command == "show") {
        command_show(*arguments);
    } else if (command == "lineage") {
        command_lineage(*arguments);
    } else if (command == "verify") {
        command_verify(*arguments);
    } else if (command == "states") {
        command_states(*arguments);
    } else if (command == "classes") {
        command_classes(*arguments);
    } else if (command == "limits") {
        command_limits(*arguments);
    } else if (command == "export") {
        command_export(*arguments);
    } else if (command == "register") {
        command_register(*arguments);
    } else if (command == "set-metadata") {
        command_set_metadata(*arguments);
    } else if (command == "set-state") {
        command_set_state(*arguments);
    } else if (command == "attach") {
        command_attach(*arguments);
    } else if (command == "detach") {
        command_detach(*arguments);
    } else if (command == "link-replacement") {
        command_link_replacement(*arguments);
    }
    return g_exit_code;
}

}  // namespace

int main(int argc, char** argv) {
    try {
        return finish(run(argc, argv));
    } catch (const std::exception& error) {
        std::fprintf(stderr, "error: %s\n", error.what());
        return finish(1);
    }
}
