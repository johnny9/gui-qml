// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/walletsigning.h>
#include <bitcoin-build-config.h> // IWYU pragma: keep
#include <qml/core_settings.h>
#include <qml/models/signertransaction.h>

#include <chainparams.h>
#include <common/args.h>
#include <common/settings.h>
#include <core_io.h>
#include <interfaces/node.h>
#include <streams.h>
#include <tinyformat.h>
#include <univalue.h>
#include <util/strencodings.h>
#include <util/string.h>
#include <util/subprocess.h>
#include <util/vector.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#ifdef _WIN32
#include <mutex>
#endif
#include <ranges>
#include <sstream>
#include <thread>
#include <utility>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#if !defined(__GLIBC__)
extern char** environ;
#endif
#endif

namespace walletsigning {
namespace {
constexpr size_t MAX_SUBPROCESS_OUTPUT_BYTES{16 * 1024 * 1024};

#ifndef _WIN32
bool SetFdFlags(int fd, int fd_flags, int status_flags) noexcept
{
    if (fd_flags) {
        const int cur = fcntl(fd, F_GETFD);
        if (cur < 0 || fcntl(fd, F_SETFD, cur | fd_flags) < 0) return false;
    }
    if (status_flags) {
        const int cur = fcntl(fd, F_GETFL);
        if (cur < 0 || fcntl(fd, F_SETFL, cur | status_flags) < 0) return false;
    }
    return true;
}

bool MakeCloexecPipe(int fds[2]) noexcept
{
    if (pipe(fds) != 0) {
        fds[0] = fds[1] = -1;
        return false;
    }
    if (!SetFdFlags(fds[0], FD_CLOEXEC, 0) || !SetFdFlags(fds[1], FD_CLOEXEC, 0)) {
        close(fds[0]);
        close(fds[1]);
        fds[0] = fds[1] = -1;
        return false;
    }
    return true;
}

void CloseFd(int& fd) noexcept
{
    if (fd >= 0) {
        close(fd);
        fd = -1;
    }
}

bool IsWouldBlock(int err) noexcept
{
    if (err == EAGAIN) return true;
#if defined(EWOULDBLOCK) && EWOULDBLOCK != EAGAIN
    if (err == EWOULDBLOCK) return true;
#endif
    return false;
}

void TerminateAndReapPosix(pid_t pid) noexcept
{
    if (pid <= 0) return;
    // Kill the child's entire process group (and direct pid as fallback).
    kill(-pid, SIGTERM);
    kill(pid, SIGTERM);
    int status{0};
    for (int i = 0; i < 20; ++i) {
        const pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid || (w < 0 && errno == ECHILD)) return;
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    kill(-pid, SIGKILL);
    kill(pid, SIGKILL);
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
}

#if defined(F_SETNOSIGPIPE)
ssize_t WritePipeNoSigpipe(int fd, const char* data, size_t len) noexcept
{
    return write(fd, data, len);
}
#else
ssize_t WritePipeNoSigpipe(int fd, const char* data, size_t len) noexcept
{
    sigset_t pipe_set;
    sigset_t prev_set;
    sigemptyset(&pipe_set);
    sigaddset(&pipe_set, SIGPIPE);
    const bool masked = pthread_sigmask(SIG_BLOCK, &pipe_set, &prev_set) == 0;
    const bool already_blocked = masked && sigismember(&prev_set, SIGPIPE) == 1;
    const ssize_t n = write(fd, data, len);
    const int saved_errno = errno;
    if (masked && !already_blocked) {
        if (n < 0 && saved_errno == EPIPE) {
            sigset_t pending;
            if (sigpending(&pending) == 0 && sigismember(&pending, SIGPIPE) == 1) {
                int sig{0};
                sigwait(&pipe_set, &sig);
            }
        }
        pthread_sigmask(SIG_SETMASK, &prev_set, nullptr);
    }
    errno = saved_errno;
    return n;
}
#endif
#else
std::wstring Utf8ToWide(const std::string& input)
{
    if (input.empty()) return {};
    const int needed = MultiByteToWideChar(CP_UTF8, 0, input.data(), static_cast<int>(input.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, input.data(), static_cast<int>(input.size()), out.data(), needed);
    return out;
}

std::wstring QuoteWin32Arg(const std::wstring& arg)
{
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) return arg;
    std::wstring quoted{L"\""};
    size_t backslashes{0};
    for (wchar_t ch : arg) {
        if (ch == L'\\') {
            ++backslashes;
        } else if (ch == L'"') {
            quoted.append(backslashes * 2 + 1, L'\\');
            quoted.push_back(L'"');
            backslashes = 0;
        } else {
            if (backslashes) quoted.append(backslashes, L'\\');
            backslashes = 0;
            quoted.push_back(ch);
        }
    }
    if (backslashes) quoted.append(backslashes * 2, L'\\');
    quoted.push_back(L'"');
    return quoted;
}
#endif

SubprocessResult CollectLineOutput(const std::vector<std::string>& cmd_args,
                                   const std::string& stdout_buf,
                                   const std::string& stderr_buf,
                                   int exit_code)
{
    SubprocessResult out;
    out.exit_code = exit_code;
    std::istringstream stdout_stream{stdout_buf};
    std::istringstream stderr_stream{stderr_buf};
    std::string first_stdout, first_stderr;
    std::getline(stdout_stream, first_stdout);
    std::getline(stderr_stream, first_stderr);
    if (!first_stdout.empty() && first_stdout.back() == '\r') first_stdout.pop_back();
    if (!first_stderr.empty() && first_stderr.back() == '\r') first_stderr.pop_back();

    if (exit_code != 0) {
        out.status = SubprocessStatus::NonZeroExit;
        out.error = strprintf("RunCommandParseJSON error: process(%s) returned %d: %s\n",
                              util::Join(cmd_args, " "), exit_code, first_stderr);
        return out;
    }
    out.stdout_line = std::move(first_stdout);
    out.status = SubprocessStatus::Ok;
    return out;
}

bool ParseSubprocessJson(const SubprocessResult& sub, UniValue& json_out, std::string& error_out)
{
    if (!json_out.read(sub.stdout_line)) {
        error_out = "Unable to parse JSON: " + sub.stdout_line;
        return false;
    }
    return true;
}
} // namespace

CancelToken::CancelToken()
{
#ifdef _WIN32
    m_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
#else
    if (MakeCloexecPipe(m_pipe)) {
        SetFdFlags(m_pipe[0], 0, O_NONBLOCK);
        SetFdFlags(m_pipe[1], 0, O_NONBLOCK);
    }
#endif
}

CancelToken::~CancelToken()
{
#ifdef _WIN32
    if (m_event) CloseHandle(static_cast<HANDLE>(m_event));
#else
    CloseFd(m_pipe[0]);
    CloseFd(m_pipe[1]);
#endif
}

void CancelToken::cancel() noexcept
{
    if (m_cancelled.exchange(true, std::memory_order_acq_rel)) return;
#ifdef _WIN32
    if (m_event) SetEvent(static_cast<HANDLE>(m_event));
#else
    if (m_pipe[1] >= 0) {
        const char byte{'x'};
        while (write(m_pipe[1], &byte, 1) < 0 && errno == EINTR) {}
    }
#endif
}

SubprocessResult RunCommandLine(const std::vector<std::string>& cmd_args,
                                const std::string& std_in,
                                const std::shared_ptr<CancelToken>& cancel)
{
    SubprocessResult result;
    if (cmd_args.empty()) {
        result.status = SubprocessStatus::Ok;
        return result;
    }
    if (cancel && cancel->cancelled()) {
        result.status = SubprocessStatus::Cancelled;
        result.error = "External signer command cancelled";
        return result;
    }

#ifndef _WIN32
    int in_pipe[2]{-1, -1};
    int out_pipe[2]{-1, -1};
    int err_pipe[2]{-1, -1};
    const auto close_all = [&] {
        CloseFd(in_pipe[0]); CloseFd(in_pipe[1]);
        CloseFd(out_pipe[0]); CloseFd(out_pipe[1]);
        CloseFd(err_pipe[0]); CloseFd(err_pipe[1]);
    };
    if (!MakeCloexecPipe(in_pipe) || !MakeCloexecPipe(out_pipe) || !MakeCloexecPipe(err_pipe)) {
        close_all();
        result.status = SubprocessStatus::SpawnFailed;
        result.error = "Failed to create subprocess pipes";
        return result;
    }

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, in_pipe[0], STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&actions, out_pipe[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, err_pipe[1], STDERR_FILENO);

    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
    posix_spawnattr_setpgroup(&attr, 0);

    std::vector<std::string> argv_storage = cmd_args;
    std::vector<char*> argv;
    argv.reserve(argv_storage.size() + 1);
    for (auto& arg : argv_storage) argv.push_back(arg.data());
    argv.push_back(nullptr);

    pid_t child_pid{-1};
    const int spawn_err = posix_spawnp(&child_pid, argv[0], &actions, &attr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);

    // Parent closes child ends immediately.
    CloseFd(in_pipe[0]);
    CloseFd(out_pipe[1]);
    CloseFd(err_pipe[1]);

    if (spawn_err != 0) {
        close_all();
        result.status = SubprocessStatus::SpawnFailed;
        result.error = strprintf("Failed to spawn '%s': %s", cmd_args[0], std::strerror(spawn_err));
        return result;
    }

    SetFdFlags(in_pipe[1], 0, O_NONBLOCK);
#if defined(F_SETNOSIGPIPE)
    fcntl(in_pipe[1], F_SETNOSIGPIPE, 1);
#endif
    SetFdFlags(out_pipe[0], 0, O_NONBLOCK);
    SetFdFlags(err_pipe[0], 0, O_NONBLOCK);

    size_t stdin_offset{0};
    if (std_in.empty()) CloseFd(in_pipe[1]);

    std::string stdout_buf;
    std::string stderr_buf;
    bool cancelled{false};
    bool output_too_large{false};
    bool poll_failed{false};
    int poll_errno{0};

    const int cancel_fd = cancel ? cancel->nativeFd() : -1;
    while (in_pipe[1] >= 0 || out_pipe[0] >= 0 || err_pipe[0] >= 0) {
        if (cancel && cancel->cancelled()) {
            cancelled = true;
            break;
        }
        struct pollfd pfds[4];
        nfds_t nfds{0};
        int idx_cancel{-1}, idx_in{-1}, idx_out{-1}, idx_err{-1};
        if (cancel_fd >= 0) {
            idx_cancel = static_cast<int>(nfds);
            pfds[nfds++] = {cancel_fd, POLLIN, 0};
        }
        if (in_pipe[1] >= 0) {
            idx_in = static_cast<int>(nfds);
            pfds[nfds++] = {in_pipe[1], POLLOUT, 0};
        }
        if (out_pipe[0] >= 0) {
            idx_out = static_cast<int>(nfds);
            pfds[nfds++] = {out_pipe[0], POLLIN, 0};
        }
        if (err_pipe[0] >= 0) {
            idx_err = static_cast<int>(nfds);
            pfds[nfds++] = {err_pipe[0], POLLIN, 0};
        }
        const int ready = poll(pfds, nfds, 100);
        if (ready < 0) {
            if (errno == EINTR) continue;
            poll_failed = true;
            poll_errno = errno;
            break;
        }
        if (idx_cancel >= 0 && (pfds[idx_cancel].revents & (POLLIN | POLLHUP | POLLERR))) {
            cancelled = true;
            break;
        }
        if (idx_in >= 0 && (pfds[idx_in].revents & (POLLOUT | POLLERR | POLLHUP))) {
            if (pfds[idx_in].revents & (POLLERR | POLLHUP)) {
                CloseFd(in_pipe[1]);
            } else {
                const ssize_t n = WritePipeNoSigpipe(in_pipe[1], std_in.data() + stdin_offset, std_in.size() - stdin_offset);
                if (n > 0) {
                    stdin_offset += static_cast<size_t>(n);
                    if (stdin_offset >= std_in.size()) CloseFd(in_pipe[1]);
                } else if (n < 0 && !IsWouldBlock(errno) && errno != EINTR) {
                    CloseFd(in_pipe[1]);
                }
            }
        }
        const auto drain_pipe = [&](int idx, int& fd, std::string& target) {
            if (idx < 0 || !(pfds[idx].revents & (POLLIN | POLLHUP | POLLERR))) return;
            char chunk[4096];
            for (;;) {
                const ssize_t n = read(fd, chunk, sizeof(chunk));
                if (n > 0) {
                    if (target.size() + static_cast<size_t>(n) > MAX_SUBPROCESS_OUTPUT_BYTES) {
                        output_too_large = true;
                        CloseFd(fd);
                        return;
                    }
                    target.append(chunk, static_cast<size_t>(n));
                } else if (n == 0) {
                    CloseFd(fd);
                    return;
                } else if (IsWouldBlock(errno)) {
                    return;
                } else if (errno == EINTR) {
                    continue;
                } else {
                    CloseFd(fd);
                    return;
                }
            }
        };
        drain_pipe(idx_out, out_pipe[0], stdout_buf);
        drain_pipe(idx_err, err_pipe[0], stderr_buf);
        if (output_too_large) break;
    }

    close_all();

    if (cancelled || (cancel && cancel->cancelled())) {
        TerminateAndReapPosix(child_pid);
        result.status = SubprocessStatus::Cancelled;
        result.error = "External signer command cancelled";
        return result;
    }
    if (output_too_large) {
        TerminateAndReapPosix(child_pid);
        result.status = SubprocessStatus::OutputTooLarge;
        result.error = "External signer output exceeded size limit";
        return result;
    }
    if (poll_failed) {
        TerminateAndReapPosix(child_pid);
        result.status = SubprocessStatus::SpawnFailed;
        result.error = strprintf("Failed polling '%s': %s", cmd_args[0], std::strerror(poll_errno));
        return result;
    }

    int status{0};
    pid_t waited{0};
    for (;;) {
        waited = waitpid(child_pid, &status, WNOHANG);
        if (waited == child_pid) break;
        if (waited < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (cancel && cancel->cancelled()) {
            TerminateAndReapPosix(child_pid);
            result.status = SubprocessStatus::Cancelled;
            result.error = "External signer command cancelled";
            return result;
        }
        if (cancel_fd >= 0) {
            struct pollfd wait_pfd{cancel_fd, POLLIN, 0};
            poll(&wait_pfd, 1, 10);
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
        }
    }
    const int exit_code = waited == child_pid
        ? (WIFEXITED(status) ? WEXITSTATUS(status) : (WIFSIGNALED(status) ? (128 + WTERMSIG(status)) : -1))
        : -1;
    return CollectLineOutput(cmd_args, stdout_buf, stderr_buf, exit_code);
#else
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE in_read{nullptr}, in_write{nullptr};
    HANDLE out_read{nullptr}, out_write{nullptr};
    HANDLE err_read{nullptr}, err_write{nullptr};
    const auto close_handle = [](HANDLE& h) {
        if (h) { CloseHandle(h); h = nullptr; }
    };
    const auto close_pipes = [&] {
        close_handle(in_read); close_handle(in_write);
        close_handle(out_read); close_handle(out_write);
        close_handle(err_read); close_handle(err_write);
    };

    std::wstring cmdline;
    for (size_t i = 0; i < cmd_args.size(); ++i) {
        if (i > 0) cmdline.push_back(L' ');
        cmdline += QuoteWin32Arg(Utf8ToWide(cmd_args[i]));
    }
    std::vector<wchar_t> cmdline_mut(cmdline.begin(), cmdline.end());
    cmdline_mut.push_back(L'\0');

    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
        info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &info, sizeof(info));
    }

    PROCESS_INFORMATION pi{};
    BOOL created{FALSE};
    {
        // Serialize inheritable pipe creation + CreateProcessW + child-end close so
        // concurrent signer/discovery spawns cannot inherit each other's pipe handles.
        static std::mutex win32_spawn_mutex;
        std::lock_guard spawn_lock{win32_spawn_mutex};
        if (!CreatePipe(&in_read, &in_write, &sa, 0) ||
            !CreatePipe(&out_read, &out_write, &sa, 0) ||
            !CreatePipe(&err_read, &err_write, &sa, 0)) {
            close_pipes();
            close_handle(job);
            result.status = SubprocessStatus::SpawnFailed;
            result.error = "Failed to create subprocess pipes";
            return result;
        }
        SetHandleInformation(in_write, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(out_read, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(err_read, HANDLE_FLAG_INHERIT, 0);

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = in_read;
        si.hStdOutput = out_write;
        si.hStdError = err_write;
        const DWORD flags = CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP | (job ? CREATE_SUSPENDED : 0);
        created = CreateProcessW(nullptr, cmdline_mut.data(), nullptr, nullptr, TRUE, flags, nullptr, nullptr, &si, &pi);
        close_handle(in_read);
        close_handle(out_write);
        close_handle(err_write);
    }
    if (!created) {
        close_pipes();
        close_handle(job);
        result.status = SubprocessStatus::SpawnFailed;
        result.error = strprintf("Failed to spawn '%s'", cmd_args[0]);
        return result;
    }
    if (job) {
        if (!AssignProcessToJobObject(job, pi.hProcess)) {
            close_handle(job);
        }
        ResumeThread(pi.hThread);
    }
    close_handle(pi.hThread);

    HANDLE abort_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::string stdout_buf, stderr_buf;
    std::atomic_bool output_too_large{false};
    auto read_all = [&](HANDLE h, std::string& target) {
        char chunk[4096];
        DWORD n{0};
        while (ReadFile(h, chunk, sizeof(chunk), &n, nullptr) && n > 0) {
            if (target.size() + n > MAX_SUBPROCESS_OUTPUT_BYTES) {
                output_too_large.store(true);
                if (abort_event) SetEvent(abort_event);
                break;
            }
            target.append(chunk, n);
        }
    };
    std::thread out_reader{[&] { read_all(out_read, stdout_buf); }};
    std::thread err_reader{[&] { read_all(err_read, stderr_buf); }};
    std::thread in_writer;
    if (!std_in.empty()) {
        in_writer = std::thread{[&] {
            size_t offset{0};
            while (offset < std_in.size() && !(cancel && cancel->cancelled()) && !output_too_large.load()) {
                DWORD written{0};
                const DWORD chunk = static_cast<DWORD>(std::min<size_t>(std_in.size() - offset, 65536));
                if (!WriteFile(in_write, std_in.data() + offset, chunk, &written, nullptr) || written == 0) break;
                offset += written;
            }
            close_handle(in_write);
        }};
    } else {
        close_handle(in_write);
    }

    HANDLE waits[3];
    DWORD wait_count{0};
    waits[wait_count++] = pi.hProcess;
    if (abort_event) waits[wait_count++] = abort_event;
    HANDLE cancel_event = cancel ? static_cast<HANDLE>(cancel->nativeEvent()) : nullptr;
    if (cancel_event) waits[wait_count++] = cancel_event;
    const DWORD wait_res = WaitForMultipleObjects(wait_count, waits, FALSE, INFINITE);
    const bool cancelled = (cancel && cancel->cancelled()) ||
        (cancel_event && wait_res == WAIT_OBJECT_0 + wait_count - 1);
    const bool too_large = output_too_large.load();
    if (cancelled || too_large) {
        if (job) TerminateJobObject(job, 1);
        else TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, INFINITE);
    }

    DWORD exit_code{1};
    GetExitCodeProcess(pi.hProcess, &exit_code);
    close_handle(pi.hProcess);
    close_handle(job);
    if (in_writer.joinable()) in_writer.join();
    out_reader.join();
    err_reader.join();
    close_handle(in_write);
    close_handle(out_read);
    close_handle(err_read);
    close_handle(abort_event);

    if (cancelled) {
        result.status = SubprocessStatus::Cancelled;
        result.error = "External signer command cancelled";
        return result;
    }
    if (too_large) {
        result.status = SubprocessStatus::OutputTooLarge;
        result.error = "External signer output exceeded size limit";
        return result;
    }
    return CollectLineOutput(cmd_args, stdout_buf, stderr_buf, static_cast<int>(exit_code));
#endif
}

EnumerateResult EnumerateSigners(const std::string& command,
                                 const std::shared_ptr<CancelToken>& cancel)
{
    EnumerateResult out;
    std::vector<std::string> base_args = subprocess::util::split(command);
    std::erase_if(base_args, [](const std::string& arg) { return arg.empty(); });
    if (base_args.empty()) {
        out.not_configured = true;
        out.error = "Error: restart bitcoind with -signer=<cmd>";
        return out;
    }

    const std::vector<std::string> cmd_args = Cat(base_args, std::vector<std::string>{"enumerate"});
    const SubprocessResult sub = RunCommandLine(cmd_args, "", cancel);
    if (sub.status == SubprocessStatus::Cancelled) {
        out.cancelled = true;
        out.error = sub.error;
        return out;
    }
    if (sub.status != SubprocessStatus::Ok) {
        out.error = sub.error;
        return out;
    }
    UniValue json;
    if (!ParseSubprocessJson(sub, json, out.error)) {
        out.invalid_response = true;
        return out;
    }
    if (!json.isArray()) {
        out.invalid_response = true;
        out.error = strprintf("'%s' received invalid response, expected array of signers", command);
        return out;
    }
    for (const UniValue& entry : json.getValues()) {
        const UniValue& error = entry.find_value("error");
        if (!error.isNull()) {
            if (!error.isStr()) {
                out.error = strprintf("'%s' error", command);
            } else {
                out.error = strprintf("'%s' error: %s", command, error.getValStr());
            }
            return out;
        }
        const UniValue& fingerprint = entry.find_value("fingerprint");
        if (fingerprint.isNull() || !fingerprint.isStr()) {
            out.invalid_response = true;
            out.error = strprintf("'%s' received invalid response, missing signer fingerprint", command);
            return out;
        }
        const std::string fp = ToLower(fingerprint.get_str());
        if (!IsValidFingerprint(fp)) {
            out.invalid_response = true;
            out.error = strprintf("'%s' received invalid fingerprint, must be 8 hex characters", command);
            return out;
        }
        bool duplicate{false};
        for (const auto& existing : out.signers) {
            if (existing.fingerprint == fp) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) continue;
        std::string name;
        const UniValue& model_field = entry.find_value("model");
        if (model_field.isStr() && !model_field.getValStr().empty()) {
            name = model_field.getValStr();
        }
        out.signers.emplace_back(SignerDevice{base_args, fp, std::move(name)});
    }
    out.ok = true;
    return out;
}

ExternalSignResult SignExternalPsbt(const std::string& command,
                                    const std::string& chain,
                                    const PartiallySignedTransaction& unsigned_psbt,
                                    const std::shared_ptr<CancelToken>& cancel)
{
    ExternalSignResult out;
    if (cancel && cancel->cancelled()) {
        out.status = ExternalSignStatus::Cancelled;
        out.error = "External signer approval cancelled";
        return out;
    }

    const auto expected_tx = unsigned_psbt.GetUnsignedTx();
    if (!expected_tx) {
        out.status = ExternalSignStatus::Failed;
        out.error = "Unsigned transaction unavailable in PSBT";
        return out;
    }

    const EnumerateResult enumerated = EnumerateSigners(command, cancel);
    if (enumerated.cancelled) {
        out.status = ExternalSignStatus::Cancelled;
        out.error = enumerated.error;
        return out;
    }
    if (enumerated.not_configured) {
        out.status = ExternalSignStatus::NotFound;
        out.error = enumerated.error;
        return out;
    }
    if (!enumerated.ok) {
        out.status = ExternalSignStatus::Failed;
        out.error = enumerated.error;
        return out;
    }
    if (enumerated.signers.empty()) {
        out.status = ExternalSignStatus::NotFound;
        out.error = "No external signers found";
        return out;
    }
    if (enumerated.signers.size() > 1) {
        out.status = ExternalSignStatus::NotFound;
        out.error = "More than one external signer found. Please connect only one at a time.";
        return out;
    }

    const SignerDevice& signer = enumerated.signers.front();

    DataStream ss_tx{};
    ss_tx << unsigned_psbt;

    const std::vector<unsigned char> parsed_fp = ParseHex(signer.fingerprint);
    const auto matches_signer_fingerprint = [&](const PSBTInput& input) {
        for (const auto& entry : input.hd_keypaths) {
            if (std::ranges::equal(parsed_fp, entry.second.fingerprint)) return true;
        }
        for (const auto& entry : input.m_tap_bip32_paths) {
            if (std::ranges::equal(parsed_fp, entry.second.second.fingerprint)) return true;
        }
        return false;
    };
    if (!std::any_of(unsigned_psbt.inputs.begin(), unsigned_psbt.inputs.end(), matches_signer_fingerprint)) {
        out.status = ExternalSignStatus::Failed;
        out.error = "Signer fingerprint " + signer.fingerprint + " does not match any of the inputs:\n" + EncodeBase64(ss_tx.str());
        return out;
    }

    const std::vector<std::string> cmd_args = Cat(signer.command_args, std::vector<std::string>{
        "--stdin", "--fingerprint", signer.fingerprint, "--chain", chain
    });
    const std::string stdin_str = "signtx " + EncodeBase64(ss_tx.str());

    const SubprocessResult sub = RunCommandLine(cmd_args, stdin_str, cancel);
    if (sub.status == SubprocessStatus::Cancelled) {
        out.status = ExternalSignStatus::Cancelled;
        out.error = sub.error;
        return out;
    }
    if (sub.status != SubprocessStatus::Ok) {
        out.status = ExternalSignStatus::Failed;
        out.error = sub.error;
        return out;
    }

    UniValue json;
    if (!ParseSubprocessJson(sub, json, out.error)) {
        out.status = ExternalSignStatus::Failed;
        return out;
    }

    const UniValue& error_val = json.find_value("error");
    if (error_val.isStr()) {
        out.status = ExternalSignStatus::Failed;
        out.error = error_val.get_str();
        return out;
    }
    const UniValue& psbt_val = json.find_value("psbt");
    if (!psbt_val.isStr()) {
        out.status = ExternalSignStatus::Failed;
        out.error = "Unexpected result from signer";
        return out;
    }

    util::Result<PartiallySignedTransaction> decoded = DecodeBase64PSBT(psbt_val.get_str());
    if (!decoded) {
        out.status = ExternalSignStatus::Failed;
        out.error = strprintf("TX decode failed %s", util::ErrorString(decoded).original);
        return out;
    }

    // Stricter than Core's ExternalSigner::SignTransaction (which replaces psbtx unconditionally):
    // verify the returned PSBT encodes the exact same unsigned transaction before returning it.
    const auto returned_tx = decoded->GetUnsignedTx();
    if (!returned_tx || !MatchesUnsignedTransaction(*expected_tx, *returned_tx)) {
        out.status = ExternalSignStatus::ChangedTx;
        out.error = "External signer changed the reviewed transaction";
        return out;
    }

    out.status = ExternalSignStatus::Ok;
    out.psbt = std::move(*decoded);
    return out;
}

ExternalSignFn MakeCoreExternalSigner(interfaces::Node& node,
                                      ArgsManager& args)
{
#ifdef ENABLE_EXTERNAL_SIGNER
    return [&node, &args](
               const PartiallySignedTransaction& unsigned_psbt,
               const std::shared_ptr<CancelToken>& cancel) {
        const auto setting = QmlCoreSettings::DisplaySettingValue(node, args, QStringLiteral("signer"));
        const std::string command = SettingToString(setting).value_or("");
        const std::string chain = Params().GetChainTypeString();
        return SignExternalPsbt(command, chain, unsigned_psbt, cancel);
    };
#else
    (void)node;
    (void)args;
    return [](const PartiallySignedTransaction&, const std::shared_ptr<CancelToken>&) {
        return ExternalSignResult{ExternalSignStatus::NotFound, std::nullopt,
                                  "External signer support is unavailable in this build."};
    };
#endif
}

} // namespace walletsigning
