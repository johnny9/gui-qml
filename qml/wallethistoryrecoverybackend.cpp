// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/wallethistoryrecoverybackend.h>

#include <blockfilter.h>
#include <chain.h>
#include <crypto/sha256.h>
#include <index/blockfilterindex.h>
#include <interfaces/node.h>
#include <interfaces/wallet.h>
#include <node/context.h>
#include <rpc/protocol.h>
#include <script/script.h>
#include <sync.h>
#include <uint256.h>
#include <util/strencodings.h>
#include <validation.h>
#include <wallet/scriptpubkeyman.h>
#include <wallet/wallet.h>
#include <wallet/walletdb.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <stdexcept>
#include <utility>

namespace wallet_history {
namespace {
constexpr int FILTER_BATCH_SIZE{1024};
constexpr int MAX_SCRIPT_PASSES{8};
constexpr int MAX_COALESCED_SPAN{64};
constexpr std::size_t PREFETCH_WINDOW{6};
constexpr std::size_t MAX_DOWNLOAD_PEERS{4};
constexpr auto DOWNLOAD_TIMEOUT{std::chrono::seconds{15}};
constexpr auto DOWNLOAD_POLL_INTERVAL{std::chrono::milliseconds{50}};
constexpr auto FILTER_SYNC_TIMEOUT{std::chrono::seconds{30}};
constexpr uint32_t CHECKPOINT_VERSION{1};
const std::string RECOVERY_CHECKPOINT_KEY{"qml_compact_filter_recovery_v1"};

struct Cancelled {};

class RpcFailure : public std::runtime_error
{
public:
    const int code;
    RpcFailure(int code_in, const std::string& message) : std::runtime_error(message), code{code_in} {}
};

struct CandidateBlock {
    int height{0};
    std::string hash{};
};

struct ScanRange {
    int start_height{0};
    int end_height{0};
    const GCSFilter::ElementSet* scripts{nullptr};
};

struct InFlightDownload {
    std::size_t next_peer_attempt{0};
    bool requested{false};
    std::chrono::steady_clock::time_point deadline{};
};

template <typename... Args>
UniValue Params(Args&&... args)
{
    UniValue params{UniValue::VARR};
    (params.push_back(UniValue{std::forward<Args>(args)}), ...);
    return params;
}

UniValue Call(const Backend& backend, const std::string& command, const UniValue& params = UniValue{UniValue::VARR}, const std::string& uri = {})
{
    try {
        return backend.rpc(command, params, uri);
    } catch (const UniValue& error) {
        throw RpcFailure{error["code"].getInt<int>(), error["message"].get_str()};
    }
}

void CheckCancelled(const Control& control)
{
    if (control.cancelled.load()) throw Cancelled{};
}

std::string WalletUri(const std::string& name)
{
    constexpr char HEX[]{"0123456789ABCDEF"};
    std::string uri{"/wallet/"};
    for (const unsigned char character : name) {
        if ((character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') ||
            (character >= '0' && character <= '9') || character == '-' || character == '_' || character == '.' || character == '~') {
            uri += character;
        } else {
            uri += '%';
            uri += HEX[character >> 4];
            uri += HEX[character & 15];
        }
    }
    return uri;
}

Result Finish(const std::shared_ptr<Control>& control, Outcome outcome, Phase phase, std::string error = {}, bool needs_unlock = false)
{
    auto progress = control->snapshot();
    progress.phase = phase;
    progress.detail = error;
    progress.needs_unlock = needs_unlock;
    if (phase == Phase::Complete) {
        progress.current = 1;
        progress.total = 1;
    }
    control->update(std::move(progress));
    return {outcome, std::move(error)};
}

GCSFilter::ElementSet ReadScripts(const Backend& backend, const Control& control)
{
    GCSFilter::ElementSet scripts;
    CheckCancelled(control);
    for (const auto& script : backend.read_scripts()) {
        CheckCancelled(control);
        if (script.empty() || script.front() == OP_RETURN) {
            throw std::runtime_error{"Compact block filters do not cover an unspendable wallet descriptor."};
        }
        scripts.emplace(script.begin(), script.end());
    }
    return scripts;
}

bool SameScripts(const GCSFilter::ElementSet& first, const GCSFilter::ElementSet& second)
{
    // Each set has an independently salted hasher. Compare membership without
    // relying on unordered_set equality to handle different hash functions.
    return first.size() == second.size() && std::all_of(first.begin(), first.end(), [&](const auto& script) {
        return second.contains(script);
    });
}

GCSFilter::ElementSet DeltaScripts(const GCSFilter::ElementSet& previous, const GCSFilter::ElementSet& updated)
{
    GCSFilter::ElementSet delta;
    for (const auto& script : updated) {
        if (!previous.contains(script)) {
            delta.insert(script);
        }
    }
    return delta;
}

std::optional<std::string> BlockHashAtHeight(const Backend& backend, int height)
{
    if (height < 0) return std::nullopt;
    if (backend.block_hash_at_height) {
        return backend.block_hash_at_height(height);
    }
    try {
        return Call(backend, "getblockhash", Params(height)).get_str();
    } catch (const RpcFailure&) {
        return std::nullopt;
    }
}

void CheckAnchor(const Backend& backend, int height, const std::string& hash, const Control& control)
{
    CheckCancelled(control);
    const auto actual{BlockHashAtHeight(backend, height)};
    if (!actual || *actual != hash) {
        throw std::runtime_error{"The blockchain changed during recovery. Retry wallet history recovery."};
    }
}

void WaitForFilters(const Backend& backend, int height, const std::string& hash, const std::shared_ptr<Control>& control)
{
    const auto deadline{std::chrono::steady_clock::now() + FILTER_SYNC_TIMEOUT};
    while (true) {
        CheckAnchor(backend, height, hash, *control);
        const auto indexes{Call(backend, "getindexinfo")};
        if (!indexes.exists("basic block filter index")) {
            throw std::runtime_error{"The compact block filter index is no longer available. Wallet history recovery is incomplete."};
        }
        const auto& index{indexes["basic block filter index"]};
        const int indexed_height{index["best_block_height"].getInt<int>()};
        if (index["synced"].get_bool() && indexed_height >= height) return;
        Progress progress = control->snapshot();
        progress.phase = Phase::WaitingForFilters;
        progress.current = indexed_height;
        progress.total = height;
        progress.detail = "Waiting for compact filters for new blocks.";
        control->update(std::move(progress));
        CheckCancelled(*control);
        if (std::chrono::steady_clock::now() >= deadline) {
            throw std::runtime_error{"Compact block filters did not catch up with new blocks. Retry wallet history recovery."};
        }
        if (!control->waitFor(DOWNLOAD_POLL_INTERVAL)) throw Cancelled{};
    }
}

bool BlockAvailable(const Backend& backend, const std::string& hash)
{
    if (backend.is_block_available) {
        if (const auto available{backend.is_block_available(hash)}) {
            return *available;
        }
    }
    try {
        Call(backend, "getblock", Params(hash, 0));
        return true;
    } catch (const RpcFailure& error) {
        if (error.code == RPC_MISC_ERROR && std::string{error.what()}.find("pruned") != std::string::npos) return false;
        throw;
    }
}

std::vector<int64_t> QueryArchivalPeers(const Backend& backend)
{
    std::vector<int64_t> witness_peers;
    std::vector<int64_t> network_peers;
    const auto peer_info{Call(backend, "getpeerinfo")};
    for (const auto& peer : peer_info.getValues()) {
        const auto& services{peer["servicesnames"].getValues()};
        bool has_network{false};
        bool has_witness{false};
        for (const auto& service : services) {
            const auto& name{service.get_str()};
            if (name == "NETWORK") has_network = true;
            if (name == "WITNESS") has_witness = true;
        }
        if (!has_network) continue;
        const int64_t id{peer["id"].getInt<int64_t>()};
        if (has_witness) {
            witness_peers.push_back(id);
        } else {
            network_peers.push_back(id);
        }
    }
    std::vector<int64_t> peers;
    peers.reserve(MAX_DOWNLOAD_PEERS);
    for (const auto id : witness_peers) {
        if (peers.size() == MAX_DOWNLOAD_PEERS) break;
        peers.push_back(id);
    }
    for (const auto id : network_peers) {
        if (peers.size() == MAX_DOWNLOAD_PEERS) break;
        peers.push_back(id);
    }
    return peers;
}

void FetchBlock(const Backend& backend, const std::string& hash, const Control& control, std::vector<int64_t>& cached_peers)
{
    CheckCancelled(control);
    if (BlockAvailable(backend, hash)) return;

    if (cached_peers.empty()) {
        cached_peers = QueryArchivalPeers(backend);
    }
    if (cached_peers.empty()) {
        throw std::runtime_error{"No connected peer can supply historical blocks. Connect to the network and retry wallet history recovery."};
    }

    for (const auto peer : cached_peers) {
        CheckCancelled(control);
        try {
            Call(backend, "getblockfrompeer", Params(hash, peer));
        } catch (const RpcFailure&) {
            if (BlockAvailable(backend, hash)) return;
            continue;
        }
        const auto deadline{std::chrono::steady_clock::now() + DOWNLOAD_TIMEOUT};
        while (std::chrono::steady_clock::now() < deadline) {
            CheckCancelled(control);
            if (BlockAvailable(backend, hash)) return;
            if (!control.waitFor(DOWNLOAD_POLL_INTERVAL)) throw Cancelled{};
        }
    }
    cached_peers.clear();
    throw std::runtime_error{"Historical block download did not complete. Check the connection and retry wallet history recovery."};
}

void RescanHeightRange(const Backend& backend, const std::string& uri, int start_height, int stop_height)
{
    const auto scanned{Call(backend, "rescanblockchain", Params(start_height, stop_height), uri)};
    if (!scanned["start_height"].isNum() || !scanned["stop_height"].isNum() ||
        scanned["start_height"].getInt<int>() != start_height || scanned["stop_height"].getInt<int>() != stop_height) {
        throw std::runtime_error{"The wallet did not finish scanning a historical block. Retry wallet history recovery."};
    }
}

void DownloadAndRescanCandidates(const Backend& backend,
                                 const std::string& uri,
                                 const std::vector<CandidateBlock>& candidates,
                                 int end_height,
                                 const std::string& anchor,
                                 const std::shared_ptr<Control>& control,
                                 Progress& progress,
                                 std::vector<int64_t>& cached_peers)
{
    const int total{static_cast<int>(candidates.size())};
    if (total == 0) return;

    progress.matched_blocks += total;
    std::map<int, InFlightDownload> inflight;

    auto schedule_next_peer = [&](int index, InFlightDownload& state) -> bool {
        if (cached_peers.empty()) {
            cached_peers = QueryArchivalPeers(backend);
        }
        if (cached_peers.empty()) return false;

        const std::size_t peer_count{cached_peers.size()};
        while (state.next_peer_attempt < peer_count) {
            CheckCancelled(*control);
            const std::size_t peer_slot{(static_cast<std::size_t>(index) + state.next_peer_attempt) % peer_count};
            const int64_t peer{cached_peers[peer_slot]};
            ++state.next_peer_attempt;
            try {
                Call(backend, "getblockfrompeer", Params(candidates[index].hash, peer));
                state.requested = true;
                state.deadline = std::chrono::steady_clock::now() + DOWNLOAD_TIMEOUT;
                return true;
            } catch (const RpcFailure&) {
                if (BlockAvailable(backend, candidates[index].hash)) {
                    state.requested = false;
                    return true;
                }
            }
        }
        return false;
    };

    auto top_up_prefetch = [&](int pos) {
        const int window_end{std::min(total, pos + static_cast<int>(PREFETCH_WINDOW))};
        for (int idx{pos}; idx < window_end; ++idx) {
            CheckCancelled(*control);
            if (BlockAvailable(backend, candidates[idx].hash)) {
                inflight.erase(idx);
                continue;
            }
            auto& state{inflight[idx]};
            if (state.requested) continue;
            if (!schedule_next_peer(idx, state)) {
                // Only fail immediately if the current head block has no peers.
                // Later window entries can wait until we advance to them.
                if (idx == pos && cached_peers.empty()) {
                    throw std::runtime_error{"No connected peer can supply historical blocks. Connect to the network and retry wallet history recovery."};
                }
                break;
            }
        }
    };

    int completed{0};
    for (int pos{0}; pos < total;) {
        CheckAnchor(backend, end_height, anchor, *control);
        CheckAnchor(backend, candidates[pos].height, candidates[pos].hash, *control);

        top_up_prefetch(pos);

        if (!BlockAvailable(backend, candidates[pos].hash)) {
            progress.phase = Phase::Downloading;
            progress.current = completed;
            progress.total = total;
            progress.detail.clear();
            control->update(progress);

            while (!BlockAvailable(backend, candidates[pos].hash)) {
                CheckCancelled(*control);
                CheckAnchor(backend, end_height, anchor, *control);
                auto& state{inflight[pos]};
                const auto now{std::chrono::steady_clock::now()};
                if (!state.requested || now >= state.deadline) {
                    state.requested = false;
                    if (!schedule_next_peer(pos, state)) {
                        cached_peers.clear();
                        if (state.next_peer_attempt == 0) {
                            throw std::runtime_error{"No connected peer can supply historical blocks. Connect to the network and retry wallet history recovery."};
                        }
                        throw std::runtime_error{"Historical block download did not complete. Check the connection and retry wallet history recovery."};
                    }
                    if (BlockAvailable(backend, candidates[pos].hash)) break;
                }
                if (!control->waitFor(DOWNLOAD_POLL_INTERVAL)) throw Cancelled{};
            }
        }
        if (inflight.erase(pos) > 0) {
            ++progress.downloaded_blocks;
        }

        // Coalesce contiguous already-available candidate blocks into a single rescan call.
        int run_end{pos};
        while (run_end + 1 < total &&
               (run_end - pos + 1) < MAX_COALESCED_SPAN &&
               candidates[run_end + 1].height == candidates[run_end].height + 1 &&
               BlockAvailable(backend, candidates[run_end + 1].hash)) {
            ++run_end;
            if (inflight.erase(run_end) > 0) {
                ++progress.downloaded_blocks;
            }
        }

        CheckAnchor(backend, end_height, anchor, *control);
        for (int idx{pos}; idx <= run_end; ++idx) {
            CheckAnchor(backend, candidates[idx].height, candidates[idx].hash, *control);
        }

        progress.phase = Phase::Rescanning;
        progress.current = completed;
        progress.total = total;
        progress.detail.clear();
        control->update(progress);

        bool batch_scanned{false};
        try {
            RescanHeightRange(backend, uri, candidates[pos].height, candidates[run_end].height);
            batch_scanned = true;
        } catch (const RpcFailure& error) {
            if (std::string{error.what()}.find("pruned") == std::string::npos) {
                throw;
            }
        }

        if (!batch_scanned) {
            // A block in the coalesced span was re-pruned before rescanning.
            // Re-fetch and rescan each block in the span individually.
            for (int idx{pos}; idx <= run_end; ++idx) {
                const auto& candidate{candidates[idx]};
                for (int attempt{0}; attempt < 2; ++attempt) {
                    progress.phase = Phase::Downloading;
                    progress.current = completed + (idx - pos);
                    progress.total = total;
                    control->update(progress);
                    FetchBlock(backend, candidate.hash, *control, cached_peers);
                    CheckAnchor(backend, end_height, anchor, *control);
                    CheckAnchor(backend, candidate.height, candidate.hash, *control);
                    progress.phase = Phase::Rescanning;
                    control->update(progress);
                    try {
                        RescanHeightRange(backend, uri, candidate.height, candidate.height);
                        break;
                    } catch (const RpcFailure& error) {
                        if (attempt == 0 && std::string{error.what()}.find("pruned") != std::string::npos) continue;
                        throw;
                    }
                }
            }
        }

        const int span{run_end - pos + 1};
        completed += span;
        progress.rescanned_blocks += span;
        CheckAnchor(backend, end_height, anchor, *control);
        progress.phase = Phase::Rescanning;
        progress.current = completed;
        progress.total = total;
        control->update(progress);

        pos = run_end + 1;
    }
}

Result Run(const Backend& backend, const std::string& wallet_name, const std::shared_ptr<Control>& control)
{
    CheckCancelled(*control);
    control->update({Phase::Checking});
    const std::string uri{WalletUri(wallet_name)};
    const auto chain{Call(backend, "getblockchaininfo")};
    if (!chain["pruned"].get_bool()) return Finish(control, Outcome::Disabled, Phase::Disabled);
    const auto indexes{Call(backend, "getindexinfo")};
    if (!indexes.exists("basic block filter index")) return Finish(control, Outcome::Disabled, Phase::Disabled);

    const auto wallet_info{Call(backend, "getwalletinfo", Params(), uri)};
    if (!wallet_info["descriptors"].get_bool()) {
        return Finish(control, Outcome::Disabled, Phase::Disabled);
    }
    if (chain["initialblockdownload"].get_bool()) {
        return Finish(control, Outcome::Retry, Phase::WaitingForNode, "Waiting for the node to finish synchronizing.");
    }
    const auto chainstates{Call(backend, "getchainstates")};
    const auto& states{chainstates["chainstates"].getValues()};
    if (states.empty() || !states.back()["validated"].get_bool()) {
        return Finish(control, Outcome::Retry, Phase::WaitingForNode, "Waiting for background blockchain validation.");
    }
    int end_height{chain["blocks"].getInt<int>()};
    const auto& index{indexes["basic block filter index"]};
    if (!index["synced"].get_bool() || index["best_block_height"].getInt<int>() < end_height) {
        return Finish(control, Outcome::Retry, Phase::WaitingForFilters, "Waiting for compact block filters.");
    }
    if (!control->wallet_unlocked && wallet_info.exists("unlocked_until") && wallet_info["unlocked_until"].getInt<int64_t>() == 0) {
        return Finish(control, Outcome::Retry, Phase::WaitingForWallet, "Unlock the wallet to recover its history.", true);
    }
    if (wallet_info["scanning"].isObject() || wallet_info["scanning"].isTrue()) {
        return Finish(control, Outcome::Retry, Phase::WaitingForWallet, "Waiting for the current wallet scan.");
    }
    const auto anchor_opt{BlockHashAtHeight(backend, end_height)};
    if (!anchor_opt) {
        throw std::runtime_error{"The blockchain changed during recovery. Retry wallet history recovery."};
    }
    std::string anchor{*anchor_opt};
    auto scripts{ReadScripts(backend, *control)};
    if (scripts.empty()) {
        return Finish(control, Outcome::Retry, Phase::WaitingForWallet, "Waiting for wallet descriptors.");
    }

    // Resume from a validated checkpoint when the anchor is still on the active
    // chain and the wallet's script set has not changed.
    int start_height{0};
    if (backend.read_checkpoint) {
        if (const auto checkpoint{backend.read_checkpoint()}) {
            const std::string script_hash{ComputeScriptSetHash(scripts)};
            if (checkpoint->version == CHECKPOINT_VERSION &&
                checkpoint->height >= 0 &&
                checkpoint->height <= end_height &&
                checkpoint->script_set_hash == script_hash) {
                if (const auto hash_at_cp{BlockHashAtHeight(backend, checkpoint->height)};
                    hash_at_cp && *hash_at_cp == checkpoint->block_hash) {
                    start_height = checkpoint->height + 1;
                }
            }
        }
    }

    Progress progress{};
    std::vector<int64_t> cached_peers;
    GCSFilter::ElementSet delta_scripts;
    std::vector<ScanRange> scan_ranges;
    if (start_height <= end_height) {
        scan_ranges.push_back({start_height, end_height, &scripts});
    }

    int script_passes{1};
    while (true) {
        int blocks_to_scan{0};
        for (const auto& range : scan_ranges) {
            if (range.start_height <= range.end_height) {
                blocks_to_scan += range.end_height - range.start_height + 1;
            }
        }

        std::vector<CandidateBlock> candidates;
        if (blocks_to_scan > 0) {
            int scanned_in_pass{0};
            progress.phase = Phase::Scanning;
            progress.current = 0;
            progress.total = blocks_to_scan;
            progress.total_blocks += blocks_to_scan;
            progress.detail.clear();
            control->update(progress);

            for (const auto& range : scan_ranges) {
                for (int start{range.start_height}; start <= range.end_height;) {
                    CheckAnchor(backend, end_height, anchor, *control);
                    const int last{static_cast<int>(std::min<int64_t>(range.end_height, int64_t{start} + FILTER_BATCH_SIZE - 1))};
                    std::vector<BlockFilter> filters;
                    if (!backend.read_filters(start, last, filters) || filters.size() != static_cast<std::size_t>(last - start + 1)) {
                        throw std::runtime_error{"Compact block filters could not be read. Wallet history recovery is incomplete."};
                    }
                    for (std::size_t offset{0}; offset < filters.size(); ++offset) {
                        CheckCancelled(*control);
                        const auto& filter{filters[offset]};
                        if (filter.GetFilterType() != BlockFilterType::BASIC) {
                            throw std::runtime_error{"Unexpected block filter type during wallet history recovery."};
                        }
                        if (filter.GetFilter().MatchAny(*range.scripts)) {
                            candidates.push_back({start + static_cast<int>(offset), filter.GetBlockHash().GetHex()});
                        }
                    }
                    CheckAnchor(backend, end_height, anchor, *control);
                    const int batch_count{last - start + 1};
                    scanned_in_pass += batch_count;
                    progress.scanned_blocks += batch_count;
                    progress.phase = Phase::Scanning;
                    progress.current = scanned_in_pass;
                    progress.total = blocks_to_scan;
                    control->update(progress);
                    if (last == range.end_height) break;
                    start = last + 1;
                }
            }
        }

        DownloadAndRescanCandidates(backend, uri, candidates, end_height, anchor, control, progress, cached_peers);

        CheckAnchor(backend, end_height, anchor, *control);
        auto updated_scripts{ReadScripts(backend, *control)};
        auto current_chain{Call(backend, "getblockchaininfo")};
        CheckAnchor(backend, end_height, anchor, *control);
        if (SameScripts(scripts, updated_scripts) && current_chain["blocks"].getInt<int>() == end_height) {
            progress.phase = Phase::Rescanning;
            progress.current = 0;
            progress.total = 1;
            progress.detail = "Checking current wallet activity.";
            control->update(progress);
            FetchBlock(backend, anchor, *control, cached_peers);
            CheckAnchor(backend, end_height, anchor, *control);
            const auto scanned{Call(backend, "rescanblockchain", Params(end_height), uri)};
            if (!scanned["start_height"].isNum() || !scanned["stop_height"].isNum() ||
                scanned["start_height"].getInt<int>() != end_height || scanned["stop_height"].getInt<int>() < end_height) {
                throw std::runtime_error{"The wallet did not finish checking current activity. Retry wallet history recovery."};
            }
            updated_scripts = ReadScripts(backend, *control);
            current_chain = Call(backend, "getblockchaininfo");
            CheckAnchor(backend, end_height, anchor, *control);
        }
        if (updated_scripts.empty()) {
            throw std::runtime_error{"Wallet descriptors disappeared during recovery. Retry wallet history recovery."};
        }
        const bool scripts_changed{!SameScripts(scripts, updated_scripts)};
        const int current_height{current_chain["blocks"].getInt<int>()};
        if (current_height < end_height) {
            throw std::runtime_error{"The blockchain changed during recovery. Retry wallet history recovery."};
        }
        if (!scripts_changed && current_height == end_height) {
            CheckCancelled(*control);
            if (backend.write_checkpoint) {
                backend.write_checkpoint(Checkpoint{
                    CHECKPOINT_VERSION,
                    end_height,
                    anchor,
                    ComputeScriptSetHash(scripts),
                });
            }
            return Finish(control, Outcome::Complete, Phase::Complete);
        }

        const int previous_end{end_height};
        scan_ranges.clear();
        if (scripts_changed) {
            if (++script_passes > MAX_SCRIPT_PASSES) {
                throw std::runtime_error{"The wallet address range kept expanding. Retry recovery to scan the additional addresses."};
            }
            delta_scripts = DeltaScripts(scripts, updated_scripts);
            scripts = std::move(updated_scripts);
            if (!delta_scripts.empty() && previous_end >= 0) {
                scan_ranges.push_back({0, previous_end, &delta_scripts});
            }
            if (current_height > previous_end) {
                scan_ranges.push_back({previous_end + 1, current_height, &scripts});
            }
        } else {
            scan_ranges.push_back({previous_end + 1, current_height, &scripts});
        }
        end_height = current_height;
        anchor = current_chain["bestblockhash"].get_str();
        WaitForFilters(backend, end_height, anchor, control);
    }
}
} // namespace

std::string ComputeScriptSetHash(const GCSFilter::ElementSet& scripts)
{
    std::vector<GCSFilter::Element> sorted;
    sorted.reserve(scripts.size());
    for (const auto& script : scripts) {
        sorted.push_back(script);
    }
    std::sort(sorted.begin(), sorted.end());

    CSHA256 hasher;
    const uint64_t count{static_cast<uint64_t>(sorted.size())};
    std::array<unsigned char, 8> count_le{};
    for (std::size_t i{0}; i < 8; ++i) {
        count_le[i] = static_cast<unsigned char>((count >> (8 * i)) & 0xffU);
    }
    hasher.Write(count_le.data(), count_le.size());

    for (const auto& script : sorted) {
        const uint32_t len{static_cast<uint32_t>(script.size())};
        std::array<unsigned char, 4> len_le{};
        for (std::size_t i{0}; i < 4; ++i) {
            len_le[i] = static_cast<unsigned char>((len >> (8 * i)) & 0xffU);
        }
        hasher.Write(len_le.data(), len_le.size());
        if (!script.empty()) {
            hasher.Write(script.data(), script.size());
        }
    }

    std::array<unsigned char, CSHA256::OUTPUT_SIZE> digest{};
    hasher.Finalize(digest.data());
    return HexStr(digest);
}

void Control::update(Progress value)
{
    std::function<void()> callback;
    {
        const std::lock_guard lock{mutex};
        if (progress == value) return;
        progress = std::move(value);
        callback = on_progress;
    }
    if (callback) callback();
}

void Control::setOnProgress(std::function<void()> callback)
{
    const std::lock_guard lock{mutex};
    on_progress = std::move(callback);
}

void Control::cancel()
{
    {
        const std::lock_guard lock{mutex};
        cancelled.store(true);
    }
    cv.notify_all();
}

void Control::notify()
{
    {
        const std::lock_guard lock{mutex};
        ++wake_generation;
    }
    cv.notify_all();
}

bool Control::waitFor(std::chrono::milliseconds duration) const
{
    std::unique_lock lock{mutex};
    const uint64_t gen{wake_generation};
    cv.wait_for(lock, duration, [this, gen] {
        return cancelled.load() || wake_generation != gen;
    });
    return !cancelled.load();
}

Progress Control::snapshot() const
{
    const std::lock_guard lock{mutex};
    return progress;
}

Result Recover(const Backend& backend, const std::string& wallet_name, const std::shared_ptr<Control>& control)
{
    try {
        return Run(backend, wallet_name, control);
    } catch (const Cancelled&) {
        return Finish(control, Outcome::Cancelled, Phase::Cancelled);
    } catch (const RpcFailure& error) {
        if (error.code == RPC_WALLET_UNLOCK_NEEDED) {
            return Finish(control, Outcome::Retry, Phase::WaitingForWallet, "Unlock the wallet to recover its history.", true);
        }
        if (error.code == RPC_WALLET_ERROR && std::string{error.what()}.find("currently rescanning") != std::string::npos) {
            return Finish(control, Outcome::Retry, Phase::WaitingForWallet, "Waiting for the current wallet scan.");
        }
        return Finish(control, Outcome::Failed, Phase::Failed, error.what());
    } catch (const UniValue& error) {
        return Finish(control, Outcome::Failed, Phase::Failed, error["message"].get_str());
    } catch (const std::exception& error) {
        return Finish(control, Outcome::Failed, Phase::Failed, error.what());
    }
}

Result Recover(interfaces::Node& node, interfaces::Wallet& wallet, const std::string& wallet_name, const std::shared_ptr<Control>& control)
{
    Backend backend;
    backend.rpc = [&node](const std::string& command, const UniValue& params, const std::string& uri) {
        return node.executeRpc(command, params, uri);
    };
    backend.read_scripts = [&wallet, &control] {
        auto* loaded_wallet{wallet.wallet()};
        if (!loaded_wallet) throw std::runtime_error{"The wallet is not available for history recovery."};
        std::vector<CScript> scripts;
        LOCK(loaded_wallet->cs_wallet);
        for (const auto* spkm : loaded_wallet->GetAllScriptPubKeyMans()) {
            CheckCancelled(*control);
            // Public descriptors cannot derive hardened children. Use the same
            // cached scripts as the wallet rescan, including inactive managers.
            for (const auto& script : spkm->GetScriptPubKeys()) {
                CheckCancelled(*control);
                scripts.push_back(script);
            }
        }
        return scripts;
    };
    backend.read_filters = [&node](int start, int end, std::vector<BlockFilter>& filters) {
        auto* context{node.context()};
        auto* index{GetBlockFilterIndex(BlockFilterType::BASIC)};
        if (!context || !context->chainman || !index) return false;
        auto& chainman{*context->chainman};
        const CBlockIndex* stop;
        {
            LOCK(cs_main);
            if (chainman.ActiveChainstate().m_assumeutxo != Assumeutxo::VALIDATED) return false;
            stop = chainman.ActiveChain()[end];
            if (!stop) return false;
            const auto summary{index->GetSummary()};
            const auto* indexed{chainman.m_blockman.LookupBlockIndex(summary.best_block_hash)};
            if (!summary.synced || !indexed || indexed->GetAncestor(end) != stop) return false;
        }
        return index->LookupFilterRange(start, stop, filters);
    };
    backend.is_block_available = [&node](const std::string& hash_hex) -> std::optional<bool> {
        auto* context{node.context()};
        if (!context || !context->chainman) return std::nullopt;
        const auto hash{uint256::FromHex(hash_hex)};
        if (!hash) return false;
        LOCK(cs_main);
        const CBlockIndex* pindex{context->chainman->m_blockman.LookupBlockIndex(*hash)};
        return pindex != nullptr && (pindex->nStatus & BLOCK_HAVE_DATA) != 0;
    };
    backend.block_hash_at_height = [&node](int height) -> std::optional<std::string> {
        auto* context{node.context()};
        if (!context || !context->chainman || height < 0) return std::nullopt;
        LOCK(cs_main);
        const CBlockIndex* pindex{context->chainman->ActiveChain()[height]};
        if (!pindex) return std::nullopt;
        return pindex->GetBlockHash().GetHex();
    };
    backend.read_checkpoint = [&wallet]() -> std::optional<Checkpoint> {
        auto* loaded_wallet{wallet.wallet()};
        if (!loaded_wallet) return std::nullopt;
        LOCK(loaded_wallet->cs_wallet);
        Checkpoint checkpoint;
        if (!loaded_wallet->GetDatabase().MakeBatch()->Read(RECOVERY_CHECKPOINT_KEY, checkpoint)) {
            return std::nullopt;
        }
        return checkpoint;
    };
    backend.write_checkpoint = [&wallet](const Checkpoint& checkpoint) -> bool {
        auto* loaded_wallet{wallet.wallet()};
        if (!loaded_wallet) return false;
        LOCK(loaded_wallet->cs_wallet);
        return loaded_wallet->GetDatabase().MakeBatch()->Write(RECOVERY_CHECKPOINT_KEY, checkpoint);
    };
    return Recover(backend, wallet_name, control);
}
} // namespace wallet_history
