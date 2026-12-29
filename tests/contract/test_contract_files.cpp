// Copyright 2026 Summon Software Labs
// SPDX-License-Identifier: Apache-2.0
//
// What fs_atomic.hpp promises about names, listings and failures.
#include "store_cases.hpp"

using namespace storecase;

AR_TEST(contract, names_of_every_script_are_read_written_and_listed) {
    Folder folder("names");
    const std::vector<fs::path> names = {fs::path(u8"\u6771\u4eac.dat"), fs::path(u8"\u041f\u043b\u0430\u043d"),
                                         fs::path(u8"caf\u00e9"), fs::path("plain")};
    for (const fs::path& name : names) {
        AR_CHECK(internal::write_file_flushed(folder / name, "content").has_value());
        AR_REQUIRE_OK(content, internal::read_file_bounded(folder / name, 100));
        AR_CHECK(content == "content");
        AR_REQUIRE_ERROR(large, internal::read_file_bounded(folder / name, 3), ErrorCode::StoreIntegrityFailed);
        fs::path missing = name;
        missing += ".missing";
        AR_REQUIRE_ERROR(absent, internal::read_file_bounded(folder / missing, 100), ErrorCode::StoreNotFound);
    }
    AR_REQUIRE_OK(listed, internal::list_files(folder.path()));
    AR_CHECK(listed.size() == names.size());
    AR_CHECK(std::is_sorted(listed.begin(), listed.end()));
    for (const fs::path& name : names) {
        const std::u8string text = name.u8string();
        AR_CHECK(std::find(listed.begin(), listed.end(), std::string(text.begin(), text.end())) != listed.end());
    }
}

AR_TEST(contract, a_failed_operation_reports_the_error_of_the_operating_system) {
    Folder folder("errors");
    fs::create_directory(folder / "directory");
    put(folder / "file", "x");
    const auto replaced = internal::publish_replace(folder / "file", folder / "directory");
    AR_REQUIRE_CHECK(!replaced);
    AR_CHECK(replaced.error().code() == ErrorCode::StorePublishFailed);
    // Error zero is what errno holds when nothing has failed.
    AR_CHECK_MSG(replaced.error().message().find("(system error 0)") == std::string::npos, replaced.error().message());
    AR_CHECK(fs::exists(folder / "file"));
    const auto listed = internal::list_files(folder / "missing");
    AR_CHECK(listed.has_value() && listed.value().empty());
}
