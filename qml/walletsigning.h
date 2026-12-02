// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_WALLETSIGNING_H
#define BITCOIN_QML_WALLETSIGNING_H

#include <psbt.h>

#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

class ArgsManager;
namespace interfaces {
class Node;
} // namespace interfaces

namespace walletsigning {

/** Cooperative and preemptive cancellation token for external signer subprocesses.
 * Calling cancel() is thread-safe and idempotent, waking any blocked subprocess
 * wait immediately so the child process tree is terminated and reaped cleanly
 * with zero detached threads or zombie processes.
 */
class CancelToken final
{
public:
    CancelToken();
    ~CancelToken();
    CancelToken(const CancelToken&) = delete;
    CancelToken& operator=(const CancelToken&) = delete;

    void cancel() noexcept;
    bool cancelled() const noexcept { return m_cancelled.load(std::memory_order_acquire); }

#ifdef _WIN32
    void* nativeEvent() const noexcept { return m_event; }
#else
    int nativeFd() const noexcept { return m_pipe[0]; }
#endif

private:
    std::atomic_bool m_cancelled{false};
#ifdef _WIN32
    void* m_event{nullptr};
#else
    int m_pipe[2]{-1, -1};
#endif
};

enum class SubprocessStatus {
    Ok,
    Cancelled,
    SpawnFailed,
    NonZeroExit,
    OutputTooLarge,
};

struct SubprocessResult {
    SubprocessStatus status{SubprocessStatus::Ok};
    int exit_code{0};
    std::string stdout_line{};
    std::string error{};
};

/** Run an external command with optional stdin and capture the first line of
 * stdout/stderr, mirroring Core's common/run_command.cpp while supporting
 * immediate cancellation via CancelToken without QProcess.
 */
SubprocessResult RunCommandLine(const std::vector<std::string>& cmd_args,
                                const std::string& std_in,
                                const std::shared_ptr<CancelToken>& cancel = {});

struct SignerDevice {
    std::vector<std::string> command_args;
    std::string fingerprint;
    std::string name;
};

struct EnumerateResult {
    bool ok{false};
    bool cancelled{false};
    bool not_configured{false};
    bool invalid_response{false};
    std::vector<SignerDevice> signers;
    std::string error;
};

/** True when `fingerprint` is exactly 8 hexadecimal characters (4-byte master fingerprint). */
inline bool IsValidFingerprint(const std::string& fingerprint) noexcept
{
    if (fingerprint.size() != 8) return false;
    for (const char ch : fingerprint) {
        const bool hex = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
        if (!hex) return false;
    }
    return true;
}

/** Enumerate external signers using the shared cancelable subprocess runner,
 * mirroring ExternalSigner::Enumerate (bitcoin/src/external_signer.cpp:27-68).
 */
EnumerateResult EnumerateSigners(const std::string& command,
                                 const std::shared_ptr<CancelToken>& cancel = {});

enum class ExternalSignStatus {
    Ok,
    Cancelled,
    NotFound,
    Failed,
    ChangedTx,
};

struct ExternalSignResult {
    ExternalSignStatus status{ExternalSignStatus::Failed};
    std::optional<PartiallySignedTransaction> psbt;
    std::string error;
};

/** Phase 2 of the three-phase external signing adapter (runs off the wallet
 * strand with no cs_wallet held): enumerates the signer, checks input master
 * fingerprint match, runs `<cmd> --stdin --fingerprint <fp> --chain <chain>`
 * with `signtx <base64>`, decodes the returned PSBT, and checks that the
 * unsigned transaction terms match before returning (stricter than Core's
 * ExternalSigner::SignTransaction).
 */
ExternalSignResult SignExternalPsbt(const std::string& command,
                                    const std::string& chain,
                                    const PartiallySignedTransaction& unsigned_psbt,
                                    const std::shared_ptr<CancelToken>& cancel = {});

using ExternalSignFn = std::function<ExternalSignResult(const PartiallySignedTransaction&,
                                                        const std::shared_ptr<CancelToken>&)>;

/** Production adapter reading `-signer` via QmlCoreSettings::DisplaySettingValue
 * and the active chain name from Params().GetChainTypeString(). Returns NotFound
 * when compiled without ENABLE_EXTERNAL_SIGNER.
 */
ExternalSignFn MakeCoreExternalSigner(interfaces::Node& node,
                                      ArgsManager& args);

} // namespace walletsigning

#endif // BITCOIN_QML_WALLETSIGNING_H
