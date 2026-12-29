// Copyright 2026 Summon Software Labs
// SPDX-License-Identifier: Apache-2.0
//
// Starts a program of this repository with UTF-8 arguments and keeps what it wrote.

#ifndef ASSET_REGISTRY_CONTRACT_RUN_PROGRAM_HPP
#define ASSET_REGISTRY_CONTRACT_RUN_PROGRAM_HPP

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <csignal>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace contract {

inline std::string process_number() {
#if defined(_WIN32)
    return std::to_string(::GetCurrentProcessId());
#else
    return std::to_string(::getpid());
#endif
}

/// A folder of its own for one case, removed at the end.
class Place {
public:
    Place() {
        static std::atomic<unsigned> counter{0};
        root_ = std::filesystem::temp_directory_path() /
                ("asset-registry-contract-" + process_number() + "-" + std::to_string(counter.fetch_add(1)));
        std::error_code error;
        std::filesystem::remove_all(root_, error);
        std::filesystem::create_directories(root_);
    }
    ~Place() {
        std::error_code error;
        std::filesystem::remove_all(root_, error);
    }
    Place(const Place&) = delete;
    Place& operator=(const Place&) = delete;

    [[nodiscard]] const std::filesystem::path& root() const { return root_; }
    [[nodiscard]] std::filesystem::path operator/(const std::string& name) const {
        return root_ / std::filesystem::path(reinterpret_cast<const char8_t*>(name.c_str()));
    }

private:
    std::filesystem::path root_;
};

/// The path as the UTF-8 text a program is started with.
inline std::string text(const std::filesystem::path& path) {
    const std::u8string value = path.u8string();
    return std::string(reinterpret_cast<const char*>(value.c_str()), value.size());
}

inline std::string content(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    std::ostringstream all;
    all << stream.rdbuf();
    return all.str();
}

inline void write(const std::filesystem::path& path, const std::string& bytes) {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

/// Every file and folder below `root` with its content: equal before and after means that
/// nothing on disk changed.
inline std::map<std::string, std::string> everything_below(const std::filesystem::path& root) {
    std::map<std::string, std::string> found;
    std::error_code error;
    if (!std::filesystem::exists(root, error)) {
        return found;
    }
    for (const auto& entry : std::filesystem::recursive_directory_iterator(root)) {
        found[text(entry.path())] = entry.is_directory() ? std::string("(folder)") : content(entry.path());
    }
    return found;
}

struct Conditions {
    /// The output stream is open and takes no byte.
    bool refuse_output = false;
    /// POSIX only: the program can write no file beyond this many bytes (0: no bound).
    std::uint64_t file_bound = 0;
};

class Program {
public:
    Program(const std::string& program, const std::vector<std::string>& arguments, const Conditions& conditions = {}) {
        static Place outputs;
        static std::atomic<unsigned> counter{0};
        const std::string number = std::to_string(counter.fetch_add(1));
        out_ = outputs / ("out-" + number);
        err_ = outputs / ("err-" + number);
        write(out_, "");
        write(err_, "");
#if defined(_WIN32)
        std::wstring command = quoted(wide(program));
        for (const std::string& argument : arguments) {
            command += L' ';
            command += quoted(wide(argument));
        }
        SECURITY_ATTRIBUTES inherit{};
        inherit.nLength = sizeof(inherit);
        inherit.bInheritHandle = TRUE;
        const DWORD shared = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
        const HANDLE none =
            ::CreateFileW(L"NUL", GENERIC_READ, shared, &inherit, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        const HANDLE out = ::CreateFileW(out_.c_str(), conditions.refuse_output ? GENERIC_READ : GENERIC_WRITE, shared,
                                         &inherit, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        const HANDLE err =
            ::CreateFileW(err_.c_str(), GENERIC_WRITE, shared, &inherit, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = none;
        startup.hStdOutput = out;
        startup.hStdError = err;
        started_ = ::CreateProcessW(wide(program).c_str(), command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                                    nullptr, nullptr, &startup, &process_) != 0;
        ::CloseHandle(none);
        ::CloseHandle(out);
        ::CloseHandle(err);
#else
        std::vector<std::string> words;
        words.push_back(program);
        words.insert(words.end(), arguments.begin(), arguments.end());
        std::vector<char*> argv;
        for (std::string& word : words) {
            argv.push_back(word.data());
        }
        argv.push_back(nullptr);
        const std::string out_name = out_.string();
        const std::string err_name = err_.string();
        child_ = ::fork();
        if (child_ == 0) {
            const int out = ::open(out_name.c_str(), conditions.refuse_output ? O_RDONLY : O_WRONLY);
            const int err = ::open(err_name.c_str(), O_WRONLY);
            (void)::dup2(out, 1);
            (void)::dup2(err, 2);
            if (conditions.file_bound != 0) {
                rlimit bound{};
                bound.rlim_cur = static_cast<rlim_t>(conditions.file_bound);
                bound.rlim_max = bound.rlim_cur;
                (void)::signal(SIGXFSZ, SIG_IGN);
                (void)::setrlimit(RLIMIT_FSIZE, &bound);
            }
            ::execv(argv[0], argv.data());
            ::_exit(127);
        }
        started_ = child_ > 0;
#endif
    }

    ~Program() {
        kill();
        (void)wait();
    }
    Program(const Program&) = delete;
    Program& operator=(const Program&) = delete;

    /// Ends the program where it stands, without any chance to tidy up.
    void kill() {
        if (!started_) {
            return;
        }
#if defined(_WIN32)
        (void)::TerminateProcess(process_.hProcess, 137);
#else
        (void)::kill(child_, SIGKILL);
#endif
    }

    /// The exit code; -1 for a program that could not be started or was killed by a signal.
    int wait() {
        if (!started_) {
            return code_;
        }
        started_ = false;
#if defined(_WIN32)
        DWORD code = 0;
        (void)::WaitForSingleObject(process_.hProcess, INFINITE);
        (void)::GetExitCodeProcess(process_.hProcess, &code);
        ::CloseHandle(process_.hThread);
        ::CloseHandle(process_.hProcess);
        code_ = static_cast<int>(code);
#else
        int status = 0;
        (void)::waitpid(child_, &status, 0);
        code_ = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
        return code_;
    }

    [[nodiscard]] bool running() const {
        if (!started_) {
            return false;
        }
#if defined(_WIN32)
        return ::WaitForSingleObject(process_.hProcess, 0) == WAIT_TIMEOUT;
#else
        siginfo_t info{};
        return ::waitid(P_PID, static_cast<id_t>(child_), &info, WEXITED | WNOHANG | WNOWAIT) == 0 && info.si_pid == 0;
#endif
    }

    /// Waits until the program has written `words`; false when it ended without them.
    [[nodiscard]] bool said(const std::string& words) const {
        for (;;) {
            const bool alive = running();
            if (output().find(words) != std::string::npos) {
                return true;
            }
            if (!alive) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }

    [[nodiscard]] std::string output() const { return content(out_); }
    [[nodiscard]] std::string errors() const { return content(err_); }

private:
#if defined(_WIN32)
    [[nodiscard]] static std::wstring wide(const std::string& value) {
        const int size = static_cast<int>(value.size());
        const int units = ::MultiByteToWideChar(CP_UTF8, 0, value.data(), size, nullptr, 0);
        std::wstring result(static_cast<std::size_t>(units), L'\0');
        (void)::MultiByteToWideChar(CP_UTF8, 0, value.data(), size, result.data(), units);
        return result;
    }

    [[nodiscard]] static std::wstring quoted(const std::wstring& word) {
        std::wstring result = L"\"";
        std::size_t backslashes = 0;
        for (const wchar_t unit : word) {
            if (unit == L'\\') {
                ++backslashes;
                continue;
            }
            result.append(unit == L'"' ? backslashes * 2 + 1 : backslashes, L'\\');
            backslashes = 0;
            result += unit;
        }
        result.append(backslashes * 2, L'\\');
        result += L'"';
        return result;
    }

    PROCESS_INFORMATION process_{};
#else
    pid_t child_ = -1;
#endif
    bool started_ = false;
    int code_ = -1;
    std::filesystem::path out_;
    std::filesystem::path err_;
};

struct Ran {
    int code = -1;
    std::string out;
    std::string err;

    [[nodiscard]] std::string told() const { return "exit code " + std::to_string(code) + "; " + out + err; }
};

inline Ran run(const std::string& program, const std::vector<std::string>& arguments,
               const Conditions& conditions = {}) {
    Program started(program, arguments, conditions);
    Ran result;
    result.code = started.wait();
    result.out = started.output();
    result.err = started.errors();
    return result;
}

}  // namespace contract

#endif  // ASSET_REGISTRY_CONTRACT_RUN_PROGRAM_HPP
