// Copyright 2026 Summon Software Labs
// SPDX-License-Identifier: Apache-2.0
//
// The promises of the command line tool: what its usage text, its exit codes and the
// README say, asked of the program itself.

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#include "run_program.hpp"
#include "test_harness.hpp"
#include "test_support.hpp"

using namespace asset_registry;
using contract::Conditions;
using contract::Place;
using contract::Ran;
using contract::content;
using contract::everything_below;
using contract::text;
using contract::write;

namespace {

const std::string kFirst = "11111111-1111-4111-8111-111111111111";
const std::string kSecond = "22222222-2222-4222-8222-222222222222";
const std::string kThird = "33333333-3333-4333-8333-333333333333";

/// Greek, Japanese and a character beyond the basic plane: no single code page has them all.
const std::string kForeign = "\xCE\xA9\xCE\xBC-\xE6\xA3\x9A-\xF0\x9F\x97\x84";

Ran cli(const std::vector<std::string>& arguments, const Conditions& conditions = {}) {
    return contract::run(AR_CLI_PATH, arguments, conditions);
}

std::string record(const std::string& id, const std::string& name, const std::string& serial) {
    return "{\"asset_id\":\"" + id +
           "\",\"asset_class\":\"server\",\"serial_identity\":{\"manufacturer\":\"Acme\",\"serial\":\"" + serial +
           "\"},\"metadata\":{\"display_name\":\"" + name +
           "\",\"notes\":\"\",\"labels\":[]},\"state\":{\"lifecycle\":\"planned\",\"installation\":\"unknown\"},"
           "\"references\":[]}\n";
}

/// Registers one asset through the program.
Ran add(const Place& place, const std::string& store, const std::string& id, const std::string& name,
        const std::string& serial, const std::vector<std::string>& more = {}) {
    write(place / "record.json", record(id, name, serial));
    std::vector<std::string> arguments = {"register", store, text(place / "record.json"), "--writer", "tool"};
    arguments.insert(arguments.end(), more.begin(), more.end());
    return cli(arguments);
}

std::shared_ptr<AssetRegistry> look(const std::string& store) {
    RecoveryReport report;
    auto opened = AssetRegistry::open(std::filesystem::path(reinterpret_cast<const char8_t*>(store.c_str())),
                                      StoreOpenMode::ReadOnly, StoreOpenOptions{}, report);
    return opened ? opened.value() : nullptr;
}

/// Revision, state and name of an asset, "absent" when the store does not hold it.
std::string state_of(const std::string& store, const std::string& id) {
    const auto registry = look(store);
    if (registry == nullptr) {
        return "no store";
    }
    const Snapshot snapshot = registry->snapshot();
    const auto view = snapshot.find(AssetId::parse(id).value());
    if (!view.has_value()) {
        return "absent";
    }
    return "revision " + view->revision.to_string() + " " + std::string(to_string(view->state.lifecycle)) + " " +
           std::string(to_string(view->state.installation)) + " " + view->metadata.display_name;
}

bool has(const std::string& all, const std::string& part) { return all.find(part) != std::string::npos; }

std::string joined(const std::vector<std::string>& words) {
    std::string all;
    for (const std::string& word : words) {
        all += word + " ";
    }
    return all;
}

/// Every one of `lines` is refused as a usage error and changes nothing below the place.
void refused_as_usage(const Place& place, const std::vector<std::vector<std::string>>& lines) {
    for (const std::vector<std::string>& line : lines) {
        const auto before = everything_below(place.root());
        const Ran ran = cli(line);
        AR_CHECK_MSG(ran.code == 2, joined(line) + "-> " + ran.told());
        AR_CHECK_MSG(!ran.err.empty(), joined(line) + "says nothing");
        AR_CHECK_MSG(everything_below(place.root()) == before, joined(line) + "changed something on disk");
    }
}

}  // namespace

AR_TEST(contract, the_usage_text_names_every_command_and_the_exit_codes_hold) {
    const Ran help = cli({"--help"});
    AR_CHECK(help.code == 0);
    for (const char* command : {"info", "list", "show", "lineage", "verify", "states", "classes", "export", "limits",
                                "register", "set-metadata", "set-state", "attach", "detach", "link-replacement"}) {
        AR_CHECK_MSG(has(help.out, std::string("  ") + command), command);
    }
    AR_CHECK(cli({}).code == 2);
    AR_CHECK(cli({"frobnicate", "somewhere"}).code == 2);
}

AR_TEST(contract, a_command_without_its_store_directory_is_a_usage_error) {
    for (const char* command : {"info", "list", "verify", "export", "register", "set-state"}) {
        const Ran ran = cli({command});
        AR_CHECK_MSG(ran.code == 2, std::string(command) + ": " + ran.told());
    }
}

AR_TEST(contract, a_word_or_option_the_command_does_not_read_is_refused) {
    Place place;
    const std::string store = text(place / "store");
    const Ran seeded = add(place, store, kFirst, "one", "S-1");
    AR_REQUIRE_CHECK_MSG(seeded.code == 0, seeded.told());
    refused_as_usage(
        place, {{"info", store, "--limit", "5"},
                {"list", store, "surplus"},
                {"show", store, kFirst, kFirst},
                {"verify", store, "--count", "5"},
                {"verify", store, "--json"},
                {"export", store, "--output", "x.json"},
                {"register", store, text(place / "record.json"), "--writer", "w", "--expect-revision", "1"},
                // The misspelled guard: applied without it, the mutation is exactly what it was to prevent.
                {"set-metadata", store, kFirst, "--name", "two", "--writer", "w", "--expect-revison", "9"},
                {"set-metadata", store, kFirst, "surplus", "--name", "two", "--writer", "w"},
                {"set-state", store, kFirst, "--installation", "not_installed", "--writer", "w", "--evidence",
                 "verified"}});
    AR_CHECK(state_of(store, kFirst) == "revision 1 planned unknown one");
}

AR_TEST(contract, an_option_given_twice_or_without_its_value_is_refused) {
    Place place;
    const std::string store = text(place / "store");
    const Ran seeded = add(place, store, kFirst, "one", "S-1");
    AR_REQUIRE_CHECK_MSG(seeded.code == 0, seeded.told());
    refused_as_usage(place, {{"list", store, "--limit"},
                             {"list", store, "--limit", "1", "--limit", "2"},
                             {"list", store, "--json=no"},
                             {"set-metadata", store, kFirst, "--label", "a=b", "--label", "c=d", "--writer", "w"},
                             {"set-metadata", store, kFirst, "--writer", "w", "--name", "x", "--name", "y"},
                             {"set-metadata", store, kFirst, "--writer", "w", "--reason", "--name=x"},
                             {"set-metadata", store, kFirst, "--name", "x", "--writer"}});
    AR_CHECK(state_of(store, kFirst) == "revision 1 planned unknown one");
}

AR_TEST(contract, numbers_have_one_spelling) {
    Place place;
    const std::string store = text(place / "store");
    const Ran seeded = add(place, store, kFirst, "one", "S-1");
    AR_REQUIRE_CHECK_MSG(seeded.code == 0, seeded.told());
    std::vector<std::vector<std::string>> lines;
    for (const char* number : {"-1", "+1", " 1", "1 ", "01", "1x", "0x1", "1.0", "", "18446744073709551616",
                               "99999999999999999999999"}) {
        lines.push_back({"list", store, "--limit", number});
        lines.push_back({"set-metadata", store, kFirst, "--name", "x", "--writer", "w", "--expect-revision", number});
    }
    lines.push_back({"set-metadata", store, kFirst, "--name", "x", "--writer", "w", "--expect-revision", "0"});
    refused_as_usage(place, lines);
    AR_CHECK(cli({"list", store, "--limit", "18446744073709551615"}).code == 0);
    AR_CHECK(cli({"set-metadata", store, kFirst, "--name", "x", "--writer", "w", "--expect-revision", "9"}).code == 1);
    AR_CHECK(cli({"set-metadata", store, kFirst, "--name", "x", "--writer", "w", "--expect-revision", "1"}).code == 0);
}

AR_TEST(contract, a_mutation_without_a_usable_writer_leaves_the_store_as_it_was) {
    Place place;
    const std::string store = text(place / "store");
    const Ran seeded = add(place, store, kFirst, "one", "S-1");
    AR_REQUIRE_CHECK_MSG(seeded.code == 0, seeded.told());
    const std::string file = text(place / "record.json");
    std::vector<std::vector<std::string>> lines;
    for (const std::string& where : {store, text(place / "elsewhere")}) {
        for (const std::vector<std::string>& writer :
             {std::vector<std::string>{}, {"--writer="}, {"--writer", "not a writer!"}}) {
            for (std::vector<std::string> line :
                 {std::vector<std::string>{"register", where, file},
                  {"set-metadata", where, kFirst, "--name", "x"},
                  {"set-state", where, kFirst, "--installation", "not_installed"},
                  {"attach", where, kFirst, "--rack", "site.rack-1"},
                  {"link-replacement", where, kFirst, "--predecessor", kSecond}}) {
                line.insert(line.end(), writer.begin(), writer.end());
                lines.push_back(line);
            }
        }
    }
    refused_as_usage(place, lines);
}

AR_TEST(contract, only_a_registration_creates_a_store) {
    Place place;
    std::filesystem::create_directories(place / "documents");
    write(place / "documents" / "letter.txt", "not a store");
    for (const std::string& where : {text(place / "nowhere"), text(place / "documents")}) {
        const auto before = everything_below(place.root());
        for (const std::vector<std::string>& line :
             {std::vector<std::string>{"info", where},
              {"list", where},
              {"show", where, kFirst},
              {"verify", where},
              {"export", where},
              {"limits", where},
              {"set-metadata", where, kFirst, "--name", "x", "--writer", "w"},
              {"set-state", where, kFirst, "--installation", "staged", "--writer", "w"},
              {"attach", where, kFirst, "--rack", "site.rack-1", "--writer", "w"},
              {"detach", where, kFirst, "--rack", "site.rack-1", "--writer", "w"},
              {"link-replacement", where, kFirst, "--predecessor", kSecond, "--writer", "w"}}) {
            const Ran ran = cli(line);
            AR_CHECK_MSG(ran.code == 1, joined(line) + "-> " + ran.told());
            AR_CHECK_MSG(everything_below(place.root()) == before, joined(line) + "changed something on disk");
        }
    }
}

AR_TEST(contract, read_commands_change_nothing_on_disk) {
    Place place;
    const std::string store = text(place / "store");
    AR_REQUIRE_CHECK(add(place, store, kFirst, "one", "S-1").code == 0);
    AR_REQUIRE_CHECK(add(place, store, kSecond, "two", "S-2").code == 0);
    const auto before = everything_below(place.root());
    for (const std::vector<std::string>& line : {std::vector<std::string>{"info", store},
                                                 {"list", store},
                                                 {"list", store, "--json", "--limit", "1"},
                                                 {"show", store, kFirst},
                                                 {"lineage", store, kFirst},
                                                 {"verify", store},
                                                 {"states", store},
                                                 {"classes", store},
                                                 {"export", store},
                                                 {"limits", store}}) {
        const Ran ran = cli(line);
        AR_CHECK_MSG(ran.code == 0, joined(line) + "-> " + ran.told());
        AR_CHECK_MSG(!ran.out.empty(), joined(line) + "says nothing");
        AR_CHECK_MSG(everything_below(place.root()) == before, joined(line) + "changed something on disk");
    }
    // A store that is initialised and has lost its empty folder of generations.
    {
        RecoveryReport report;
        auto created = AssetRegistry::open(place / "fresh", StoreOpenMode::CreateIfMissing, StoreOpenOptions{}, report);
        AR_REQUIRE_OK(registry, created);
        AR_CHECK(registry->close().has_value());
    }
    std::filesystem::remove_all(place / "fresh" / "generations");
    const auto fresh = everything_below(place.root());
    (void)cli({"info", text(place / "fresh")});
    AR_CHECK_MSG(everything_below(place.root()) == fresh, "a read command wrote into the store");
}

AR_TEST(contract, a_command_repeated_with_its_key_is_applied_once) {
    Place place;
    const std::string store = text(place / "store");
    AR_REQUIRE_CHECK(add(place, store, kFirst, "one", "S-1", {"--idempotency-key", "add-1"}).code == 0);
    const Ran again = add(place, store, kFirst, "one", "S-1", {"--idempotency-key", "add-1"});
    AR_CHECK_MSG(again.code == 0 && has(again.out, "replayed"), again.told());

    const std::vector<std::string> rename = {"set-metadata", store,      kFirst, "--name",
                                             "two",          "--writer", "tool", "--idempotency-key", "rename-1"};
    AR_CHECK(cli(rename).code == 0);
    AR_CHECK(cli({"set-metadata", store, kFirst, "--name", "three", "--writer", "tool"}).code == 0);
    // The answer to the first rename was lost and its author asks again: the later name stays.
    const Ran repeated = cli(rename);
    AR_CHECK_MSG(repeated.code == 0 && has(repeated.out, "revision=2") && has(repeated.out, "replayed"),
                 repeated.told());
    AR_CHECK_MSG(state_of(store, kFirst) == "revision 3 planned unknown three", state_of(store, kFirst));

    // The key belongs to that request; another one under it is refused and the store lives on.
    const Ran other =
        cli({"set-metadata", store, kFirst, "--name", "four", "--writer", "tool", "--idempotency-key", "rename-1"});
    AR_CHECK_MSG(other.code == 1, other.told());
    AR_CHECK_MSG(state_of(store, kFirst) == "revision 3 planned unknown three", state_of(store, kFirst));
    AR_CHECK(cli({"verify", store}).code == 0);
    AR_CHECK(cli({"set-metadata", store, kFirst, "--name", "five", "--writer", "tool"}).code == 0);
    AR_CHECK_MSG(state_of(store, kFirst) == "revision 4 planned unknown five", state_of(store, kFirst));
}

AR_TEST(contract, two_transitions_repeated_with_their_key_are_applied_once) {
    Place place;
    const std::string store = text(place / "store");
    AR_REQUIRE_CHECK(add(place, store, kFirst, "one", "S-1").code == 0);
    AR_REQUIRE_CHECK(cli({"set-state", store, kFirst, "--installation", "not_installed", "--writer", "tool"}).code == 0);
    const std::vector<std::string> prepare = {"set-state",  store,         kFirst,     "--installation", "staged",
                                              "--lifecycle", "provisioned", "--writer", "tool",           "--idempotency-key",
                                              "prepare"};
    const Ran first = cli(prepare);
    AR_CHECK_MSG(first.code == 0 && has(first.out, "revision=4"), first.told());
    AR_CHECK(cli({"set-state", store, kFirst, "--installation", "installed", "--lifecycle", "active", "--writer", "tool"})
                 .code == 0);
    const Ran repeated = cli(prepare);
    AR_CHECK_MSG(repeated.code == 0 && has(repeated.out, "revision=4"), repeated.told());
    AR_CHECK_MSG(state_of(store, kFirst) == "revision 6 active installed one", state_of(store, kFirst));
}

AR_TEST(contract, a_refusal_is_the_answer_to_every_repetition_with_its_key) {
    Place place;
    const std::string store = text(place / "store");
    AR_REQUIRE_CHECK(add(place, store, kFirst, "one", "S-1").code == 0);
    const std::vector<std::string> activate = {"set-state", store,  kFirst,              "--lifecycle", "active",
                                               "--writer",  "tool", "--idempotency-key", "go"};
    AR_CHECK(cli(activate).code == 1);
    AR_CHECK(cli({"set-state", store, kFirst, "--installation", "not_installed", "--writer", "tool"}).code == 0);
    AR_CHECK(cli({"set-state", store, kFirst, "--installation", "staged", "--lifecycle", "provisioned", "--writer",
                  "tool"})
                 .code == 0);
    AR_CHECK(cli({"set-state", store, kFirst, "--installation", "installed", "--writer", "tool"}).code == 0);
    const Ran repeated = cli(activate);
    AR_CHECK_MSG(repeated.code == 1, repeated.told());
    AR_CHECK_MSG(has(state_of(store, kFirst), "provisioned installed"), state_of(store, kFirst));
}

AR_TEST(contract, two_transitions_are_made_together_or_not_at_all) {
    Place place;
    const std::string store = text(place / "store");
    AR_REQUIRE_CHECK(add(place, store, kFirst, "one", "S-1").code == 0);
    // Staging is possible, going from planned to active is not.
    const Ran refused = cli({"set-state", store, kFirst, "--installation", "not_installed", "--lifecycle", "active",
                             "--writer", "tool"});
    AR_CHECK_MSG(refused.code == 1, refused.told());
    AR_CHECK_MSG(state_of(store, kFirst) == "revision 1 planned unknown one", state_of(store, kFirst));
    // Provisioned needs the asset staged at least.
    const Ran inconsistent = cli({"set-state", store, kFirst, "--installation", "not_installed", "--lifecycle",
                                  "provisioned", "--writer", "tool"});
    AR_CHECK_MSG(inconsistent.code == 1, inconsistent.told());
    AR_CHECK_MSG(state_of(store, kFirst) == "revision 1 planned unknown one", state_of(store, kFirst));
}

AR_TEST(contract, names_outside_the_system_code_page_arrive_as_written) {
    Place place;
    const std::string store = text(place / "store");
    AR_REQUIRE_CHECK(add(place, store, kFirst, "one", "S-1").code == 0);
    const Ran renamed = cli({"set-metadata", store, kFirst, "--name", kForeign, "--writer", "tool", "--reason",
                             "called " + kForeign});
    AR_CHECK_MSG(renamed.code == 0, renamed.told());
    AR_CHECK_MSG(state_of(store, kFirst) == "revision 2 planned unknown " + kForeign,
                 state_of(store, kFirst));
    AR_CHECK(has(cli({"list", store}).out, kForeign));
    AR_CHECK(has(cli({"list", store, "--json"}).out, "\"display_name\":\"" + kForeign + "\""));
}

AR_TEST(contract, paths_outside_the_system_code_page_work_everywhere) {
    Place place;
    const std::string store = text(place / (kForeign + " store"));
    const std::string file = text(place / (kForeign + ".json"));
    write(place / (kForeign + ".json"), record(kFirst, "one", "S-1"));
    const Ran registered = cli({"register", store, file, "--writer", "tool"});
    AR_CHECK_MSG(registered.code == 0, registered.told());
    const Ran info = cli({"info", store});
    AR_CHECK_MSG(info.code == 0 && has(info.out, kForeign + " store"), info.told());
    const Ran verify = cli({"verify", store});
    AR_CHECK_MSG(verify.code == 0 && has(verify.out, kForeign + " store"), verify.told());
    const std::string out = text(place / ("export " + kForeign + ".json"));
    const Ran exported = cli({"export", store, "--out", out});
    AR_CHECK_MSG(exported.code == 0, exported.told());
    AR_CHECK(has(content(place / ("export " + kForeign + ".json")), kFirst));
    // Refusals name such paths as well.
    const Ran absent = cli({"info", text(place / (kForeign + " elsewhere"))});
    AR_CHECK_MSG(absent.code == 1 && has(absent.err, kForeign), absent.told());
    const Ran unread = cli({"register", store, text(place / (kForeign + ".missing")), "--writer", "tool"});
    AR_CHECK_MSG(unread.code == 1 && has(unread.err, kForeign), unread.told());
}

AR_TEST(contract, output_that_cannot_be_written_is_no_success) {
    Place place;
    const std::string store = text(place / "store");
    AR_REQUIRE_CHECK(add(place, store, kFirst, "one", "S-1").code == 0);
    Conditions closed;
    closed.refuse_output = true;
    for (const std::vector<std::string>& line : {std::vector<std::string>{"export", store},
                                                 {"list", store},
                                                 {"info", store},
                                                 {"verify", store},
                                                 {"show", store, kFirst},
                                                 {"classes", store},
                                                 {"--help"}}) {
        const Ran ran = cli(line, closed);
        AR_CHECK_MSG(ran.code == 1, joined(line) + "-> " + ran.told());
    }
}

AR_TEST(contract, the_document_is_the_same_on_the_output_stream_and_in_a_file) {
    Place place;
    const std::string store = text(place / "store");
    AR_REQUIRE_CHECK(add(place, store, kFirst, "one", "S-1").code == 0);
    AR_REQUIRE_CHECK(add(place, store, kSecond, "two", "S-2").code == 0);
    for (const char* format : {"canonical_json", "compact_json", "newline_delimited_json"}) {
        const Ran streamed = cli({"export", store, "--format", format});
        AR_CHECK(streamed.code == 0);
        const Ran filed = cli({"export", store, "--format", format, "--out", text(place / "out.json")});
        AR_CHECK_MSG(filed.code == 0, filed.told());
        AR_CHECK_MSG(!streamed.out.empty() && streamed.out == content(place / "out.json"), format);
    }
}

AR_TEST(contract, an_export_never_writes_into_the_store) {
    Place place;
    const std::string store = text(place / "store");
    AR_REQUIRE_CHECK(add(place, store, kFirst, "one", "S-1").code == 0);
    const auto before = everything_below(place / "store");
    for (const std::filesystem::path& target :
         {place / "store" / "CURRENT", place / "store" / "meta", place / "store" / "new.json",
          place / "store" / "generations" / "gen-00000000000000000001.dat",
          place / "store" / "tmp" / ".." / "CURRENT"}) {
        const Ran ran = cli({"export", store, "--out", text(target)});
        AR_CHECK_MSG(ran.code == 2, text(target) + " -> " + ran.told());
        AR_CHECK_MSG(everything_below(place / "store") == before, text(target) + " changed the store");
    }
    AR_CHECK(cli({"verify", store}).code == 0);
}

AR_TEST(contract, an_export_leaves_the_earlier_file_or_a_whole_new_one) {
    Place place;
    const std::string store = text(place / "store");
    for (int index = 0; index < 8; ++index) {
        const std::string digit = std::to_string(index);
        AR_REQUIRE_CHECK(
            add(place, store, "44444444-4444-4444-8444-44444444444" + digit, "asset " + digit, "S-" + digit).code == 0);
    }
    const std::string earlier = "the export of last week\n";
    write(place / "out.json", earlier);
    // Writing stops in the middle of the document.
    Conditions conditions;
#if defined(_WIN32)
    const HANDLE held = ::CreateFileW((place / "out.json").c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    AR_REQUIRE_CHECK(held != INVALID_HANDLE_VALUE);
    OVERLAPPED from{};
    from.Offset = 200;
    AR_REQUIRE_CHECK(::LockFileEx(held, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1000, 0, &from) != 0);
#else
    conditions.file_bound = 200;
#endif
    const Ran stopped = cli({"export", store, "--out", text(place / "out.json")}, conditions);
#if defined(_WIN32)
    ::CloseHandle(held);
#endif
    const Ran whole = cli({"export", store});
    AR_CHECK_MSG(stopped.code == 0 ? content(place / "out.json") == whole.out : content(place / "out.json") == earlier,
                 stopped.told() + content(place / "out.json").substr(0, 80));
    AR_CHECK_MSG(stopped.code == 0 || stopped.code == 1, stopped.told());
    // Nothing of the attempt is left beside it, and the next one works.
    std::size_t files = 0;
    for (const auto& entry : std::filesystem::directory_iterator(place.root())) {
        files += entry.is_regular_file() ? 1U : 0U;
    }
    AR_CHECK_MSG(files == 2, "files beside the export: " + std::to_string(files));
    AR_CHECK(cli({"export", store, "--out", text(place / "out.json")}).code == 0);
    AR_CHECK(content(place / "out.json") == whole.out);
    // A place that takes no file.
    AR_CHECK(cli({"export", store, "--out", text(place / "missing" / "out.json")}).code == 1);
    AR_CHECK(cli({"export", store, "--out", text(place.root())}).code == 1);
}

AR_TEST(contract, the_machine_readable_list_is_json_on_every_line) {
    Place place;
    const std::string store = text(place / "store");
    AR_REQUIRE_CHECK(add(place, store, kFirst, "a \\\"quoted\\\" back\\\\slash", "S-1").code == 0);
    AR_REQUIRE_CHECK(add(place, store, kSecond, "two", "S-2").code == 0);
    AR_REQUIRE_CHECK(add(place, store, kThird, "three", "S-3").code == 0);
    for (const auto& [limit, wanted] : {std::pair<std::string, std::size_t>{"1", 1}, {"3", 3}, {"0", 0}}) {
        const Ran ran = cli({"list", store, "--json", "--limit", limit});
        AR_CHECK(ran.code == 0);
        std::istringstream lines(ran.out);
        std::string line;
        std::size_t objects = 0;
        while (std::getline(lines, line)) {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            ++objects;
            AR_CHECK_MSG(!line.empty() && line.front() == '{' && line.back() == '}', line);
        }
        AR_CHECK_MSG(objects == wanted, limit + ": " + ran.out);
    }
    AR_CHECK(has(cli({"list", store, "--json"}).out, "\"display_name\":\"a \\\"quoted\\\" back\\\\slash\""));
}

AR_TEST(contract, what_is_not_there_is_a_refusal_and_not_a_usage_error) {
    Place place;
    const std::string store = text(place / "store");
    AR_REQUIRE_CHECK(add(place, store, kFirst, "one", "S-1").code == 0);
    AR_CHECK(cli({"show", store, kSecond}).code == 1);
    AR_CHECK(cli({"lineage", store, kSecond}).code == 1);
    AR_CHECK(cli({"show", store, "not-an-identity"}).code == 2);
    AR_CHECK(cli({"show", store}).code == 2);
    AR_CHECK(cli({"set-metadata", store, kSecond, "--name", "x", "--writer", "tool"}).code == 1);
}

AR_TEST(contract, a_record_file_that_is_no_record_is_refused_and_creates_no_store) {
    Place place;
    const std::string store = text(place / "store");
    const std::string good = record(kFirst, "one", "S-1");
    std::filesystem::create_directories(place / "folder");
    write(place / "empty.json", "");
    write(place / "half.json", good.substr(0, good.size() / 2));
    write(place / "twice.json", good + good);
    write(place / "mark.json", "\xEF\xBB\xBF" + good);
    write(place / "bytes.json", record(kFirst, "o\xFFne", "S-1"));
    write(place / "zeros.json", std::string(100000, '\0'));
    write(place / "deep.json", std::string(100000, '['));
    write(place / "nil.json", record("00000000-0000-0000-0000-000000000000", "one", "S-1"));
    const auto before = everything_below(place.root());
    for (const char* name : {"missing.json", "folder", "empty.json", "half.json", "twice.json", "mark.json",
                             "bytes.json", "zeros.json", "deep.json"}) {
        const Ran ran = cli({"register", store, text(place / name), "--writer", "tool"});
        AR_CHECK_MSG(ran.code == 1 && !ran.err.empty(), std::string(name) + " -> " + ran.told());
        AR_CHECK_MSG(everything_below(place.root()) == before, std::string(name) + " left something behind");
    }
    AR_CHECK(cli({"register", store, text(place / "nil.json"), "--writer", "tool"}).code == 1);
}

namespace {

/// A store of several generations, written by several commands.
std::string seasoned(const Place& place) {
    const std::string store = text(place / "store");
    AR_CHECK(add(place, store, kFirst, "one", "S-1").code == 0);
    AR_CHECK(add(place, store, kSecond, "two", "S-2").code == 0);
    AR_CHECK(add(place, store, kThird, "three", "S-3").code == 0);
    AR_CHECK(cli({"set-metadata", store, kFirst, "--name", "four", "--writer", "tool"}).code == 0);
    return store;
}

void flip(const std::filesystem::path& file) {
    std::string bytes = content(file);
    bytes[bytes.size() / 2] = static_cast<char>(bytes[bytes.size() / 2] ^ 0x10);
    write(file, bytes);
}

std::filesystem::path generation(const Place& place, int sequence) {
    return place / "store" / "generations" / ("gen-0000000000000000000" + std::to_string(sequence) + ".dat");
}

/// `verify` on an undamaged store says so; after `damage` it does not, and touches nothing.
template <typename Damage>
void verify_notices(const char* what, const Damage& damage) {
    Place place;
    const std::string store = seasoned(place);
    const Ran sound = cli({"verify", store});
    AR_CHECK_MSG(sound.code == 0, sound.told());
    AR_CHECK_MSG(std::filesystem::exists(generation(place, 4)), "the store has not the generations it should have");
    damage(place);
    const auto before = everything_below(place.root());
    const Ran ran = cli({"verify", store});
    AR_CHECK_MSG(ran.code == 1, std::string(what) + " -> " + ran.told());
    AR_CHECK_MSG(!has(ran.out, ": consistent") && !has(ran.out, " consistent\n"), std::string(what) + ran.out);
    AR_CHECK_MSG(everything_below(place.root()) == before, std::string(what) + ": verify wrote something");
}

}  // namespace

AR_TEST(contract, verify_notices_a_damaged_newest_generation) {
    verify_notices("newest", [](const Place& place) { flip(generation(place, 4)); });
}

AR_TEST(contract, verify_notices_a_damaged_older_generation) {
    verify_notices("oldest", [](const Place& place) { flip(generation(place, 1)); });
    verify_notices("second cut short", [](const Place& place) {
        const std::string bytes = content(generation(place, 2));
        write(generation(place, 2), bytes.substr(0, bytes.size() / 2));
    });
}

AR_TEST(contract, verify_notices_missing_generations) {
    verify_notices("newest", [](const Place& place) { std::filesystem::remove(generation(place, 4)); });
    verify_notices("one before", [](const Place& place) { std::filesystem::remove(generation(place, 3)); });
    verify_notices("all", [](const Place& place) {
        for (int sequence = 1; sequence <= 4; ++sequence) {
            std::filesystem::remove(generation(place, sequence));
        }
    });
}

AR_TEST(contract, verify_notices_a_damaged_pointer_or_metadata_record) {
    verify_notices("pointer empty", [](const Place& place) { write(place / "store" / "CURRENT", ""); });
    verify_notices("pointer to an older generation", [](const Place& place) {
        write(place / "store" / "CURRENT", "asset-registry-current/1\nsequence=2\n");
    });
    verify_notices("metadata", [](const Place& place) { flip(place / "store" / "meta"); });
}

AR_TEST(contract, verify_accepts_a_store_past_its_retention_bound) {
    Place place;
    const std::string store = text(place / "store");
    const Ran filled = contract::run(AR_HELPER_PATH, {"register", store, "filler", "fill", "70"});
    AR_REQUIRE_CHECK_MSG(filled.code == 0, filled.told());
    AR_CHECK(!std::filesystem::exists(generation(place, 1)));
    const Ran ran = cli({"verify", store});
    AR_CHECK_MSG(ran.code == 0, ran.told());
    AR_CHECK(cli({"set-metadata", store, kFirst, "--name", "x", "--writer", "tool"}).code == 1);
    const Ran reopened = cli({"verify", store});
    AR_CHECK_MSG(reopened.code == 0, reopened.told());
}

AR_TEST(contract, an_answer_from_an_older_state_is_announced) {
    Place place;
    const std::string store = seasoned(place);
    flip(generation(place, 4));
    for (const std::vector<std::string>& line :
         {std::vector<std::string>{"list", store}, {"show", store, kFirst}, {"export", store}}) {
        const Ran ran = cli(line);
        AR_CHECK_MSG(ran.code != 0 || !ran.err.empty(), joined(line) + "-> " + ran.told());
    }
}

AR_TEST(contract, a_store_keeps_the_policy_it_was_written_with) {
    Place place;
    const std::string store = text(place / "store");
    RegistryPolicy relaxed;
    relaxed.consistency.require_staged_for_provisioned = false;
    {
        auto context = asset_test::open_registry(place / "store", relaxed);
        RegisterAssetRequest request = asset_test::make_request("one", AssetClass::Server, "Acme", "S-1");
        request.id = AssetId::parse(kFirst).value();
        AR_CHECK(context.registry->register_asset(context.session, context.session.advance(), request).has_value());
        AR_CHECK(context.registry->close().has_value());
    }
    // The rule this store does not have must not refuse the change.
    const Ran changed = cli({"set-state", store, kFirst, "--lifecycle", "provisioned", "--writer", "tool"});
    AR_CHECK_MSG(changed.code == 0, changed.told());
    AR_CHECK_MSG(has(content(place / "store" / "meta"), relaxed.to_canonical_string()),
                 "the command replaced the policy of the store");
    const Ran info = cli({"info", store});
    AR_CHECK_MSG(has(info.out, relaxed.to_canonical_string()), info.told());
    const Ran verify = cli({"verify", store});
    AR_CHECK_MSG(verify.code == 0, verify.told());
}

AR_TEST(contract, limits_shows_the_bounds_of_the_store) {
    Place place;
    RegistryLimits bounds = default_limits();
    bounds.max_assets = 7;
    bounds.max_retained_generations = 5;
    {
        auto context = asset_test::open_registry(place / "store", default_policy(), bounds);
        AR_CHECK(context.registry
                     ->register_asset(context.session, context.session.advance(),
                                      asset_test::make_request("one", AssetClass::Server, "Acme", "S-1"))
                     .has_value());
        AR_CHECK(context.registry->close().has_value());
    }
    const Ran ran = cli({"limits", text(place / "store")});
    AR_CHECK_MSG(ran.code == 0, ran.told());
    AR_CHECK_MSG(has(ran.out, "max_assets=7 ") && has(ran.out, "max_retained_generations=5 "), ran.out);
}
