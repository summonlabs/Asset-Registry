// Copyright 2026 Summon Software Labs
// SPDX-License-Identifier: Apache-2.0
//
// What the store, file and recovery cases share.
#ifndef ASSET_REGISTRY_CONTRACT_STORE_CASES_HPP
#define ASSET_REGISTRY_CONTRACT_STORE_CASES_HPP

#include "asset_registry/asset_registry.hpp"
#include "asset_registry/persistence.hpp"
#include "fs_atomic.hpp"
#include "store_format.hpp"
#include "test_harness.hpp"
#include "test_support.hpp"

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace storecase {

using namespace asset_registry;
using namespace asset_test;
namespace fs = std::filesystem;

/// A scratch folder of this process alone.
class Folder {
public:
    explicit Folder(std::string_view label) {
        static std::uint64_t counter = 0;
#ifdef _WIN32
        const auto process = static_cast<unsigned long>(::_getpid());
#else
        const auto process = static_cast<unsigned long>(::getpid());
#endif
        path_ = fs::temp_directory_path() / ("ar_contract_" + std::string(label) + "_" + std::to_string(process) + "_" +
                                             std::to_string(counter++));
        std::error_code error;
        fs::remove_all(path_, error);
        fs::create_directories(path_, error);
    }
    ~Folder() {
        std::error_code error;
        fs::remove_all(path_, error);
    }
    Folder(const Folder&) = delete;
    Folder& operator=(const Folder&) = delete;

    [[nodiscard]] const fs::path& path() const noexcept { return path_; }
    [[nodiscard]] fs::path operator/(const fs::path& name) const { return path_ / name; }

private:
    fs::path path_;
};

inline std::string bytes_of(const fs::path& path) {
    std::ifstream stream(path, std::ios::binary);
    std::ostringstream buffer;
    buffer << stream.rdbuf();
    return buffer.str();
}

inline void put(const fs::path& path, std::string_view bytes) {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

/// Every file below a folder with its bytes, without the lock file.
inline std::map<fs::path, std::string> files_of(const fs::path& directory) {
    std::map<fs::path, std::string> files;
    for (const fs::directory_entry& entry : fs::recursive_directory_iterator(directory)) {
        const fs::path name = entry.path().lexically_relative(directory);
        if (entry.is_regular_file() && name != "lock") {
            files[name] = bytes_of(entry.path());
        }
    }
    return files;
}

inline fs::path generation_name(std::uint64_t sequence) {
    const std::string digits = std::to_string(sequence);
    return fs::path("generations") / ("gen-" + std::string(20 - digits.size(), '0') + digits + ".dat");
}

/// Registers one server and answers whether that was published.
inline bool add(OpenRegistry& context, const std::string& label) {
    const auto outcome = context.registry->register_asset(context.session, context.session.advance(),
                                                          make_request(label, AssetClass::Server, "Acme", "SN-" + label));
    if (!outcome) {
        log_line("not registered: " + outcome.error().to_string());
    }
    return outcome.has_value();
}

/// Opens the store, adds `count` assets, one generation each, and closes it.
inline bool fill(const fs::path& directory, int count, const RegistryLimits& bounds = default_limits(),
                 const std::string& prefix = "asset") {
    OpenRegistry context = open_registry(directory, default_policy(), bounds);
    bool complete = context.registry != nullptr;
    for (int index = 0; complete && index < count; ++index) {
        complete = add(context, prefix + "-" + std::to_string(index));
    }
    return complete && context.registry->close().has_value();
}

struct Opened {
    std::shared_ptr<AssetRegistry> registry;
    RecoveryReport report;
    std::optional<ErrorCode> refusal;
};

inline Opened open(const fs::path& directory, StoreOpenMode mode = StoreOpenMode::ReadWrite,
                   const StoreOpenOptions& options = {}) {
    Opened opened;
    auto outcome = AssetRegistry::open(directory, mode, options, opened.report);
    if (outcome) {
        opened.registry = outcome.value();
    } else {
        opened.refusal = outcome.error().code();
        opened.report.detail = outcome.error().to_string();
    }
    return opened;
}

}  // namespace storecase

#endif  // ASSET_REGISTRY_CONTRACT_STORE_CASES_HPP
