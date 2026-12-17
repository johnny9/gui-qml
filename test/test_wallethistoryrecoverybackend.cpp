// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/wallethistoryrecoverybackend.h>

#include <blockfilter.h>
#include <script/script.h>
#include <test/qt_test_registry.h>
#include <uint256.h>

#include <QtTest/QtTest>

#include <algorithm>
#include <chrono>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
using wallet_history::Checkpoint;
using wallet_history::Outcome;
using wallet_history::Phase;

uint256 BlockHash(int height)
{
    return uint256{static_cast<uint8_t>(height + 1)};
}

struct FakeRecoveryNode {
    bool pruned{true};
    bool index_enabled{true};
    bool index_synced{true};
    int index_height{2};
    bool initial_download{false};
    bool validated{true};
    bool locked{false};
    bool empty_scripts{false};
    bool unspendable_script{false};
    bool rpc_unlock_required{false};
    bool missing_blocks{false};
    bool archival_peer{false};
    bool multiple_archival_peers{false};
    bool filter_read_ok{true};
    bool short_filter_range{false};
    bool change_anchor_after_scan{false};
    bool null_rescan_stop{false};
    bool null_mempool_rescan_stop{false};
    bool fail_first_batch_rescan_pruned{false};
    bool mempool_spend_known{false};
    bool expand_scripts_after_scan{false};
    bool expand_scripts_after_mempool_rescan{false};
    bool cancel_during_scan{false};
    bool extend_chain_during_rescan{false};
    bool cancel_during_filter_catchup{false};
    bool use_fast_hooks{false};
    int chain_height{2};
    int rpc_calls{0};
    int getblock_rpc_calls{0};
    int getblockhash_rpc_calls{0};
    int getpeerinfo_rpc_calls{0};
    int filter_reads{0};
    std::optional<Checkpoint> stored_checkpoint;
    std::vector<Checkpoint> written_checkpoints;
    std::vector<int> rescanned;
    std::vector<std::pair<int, int>> rescan_calls;
    std::vector<int> mempool_rescans;
    std::vector<std::pair<int, int>> filter_ranges;
    std::vector<std::string> wallet_uris;
    std::vector<std::pair<std::string, int64_t>> requested_blocks_from_peers;
    std::vector<std::string> requested_blocks;
    std::set<std::string> downloaded_blocks;
    std::shared_ptr<wallet_history::Control> control{std::make_shared<wallet_history::Control>()};

    bool blockOnDisk(const std::string& hash) const
    {
        return !missing_blocks || downloaded_blocks.contains(hash);
    }

    UniValue rpc(const std::string& method, const UniValue& params, const std::string& uri)
    {
        ++rpc_calls;
        if (method == "getblockchaininfo") {
            UniValue result{UniValue::VOBJ};
            result.pushKV("pruned", pruned);
            result.pushKV("initialblockdownload", initial_download);
            result.pushKV("blocks", chain_height);
            result.pushKV("bestblockhash", BlockHash(chain_height).GetHex());
            return result;
        }
        if (method == "getindexinfo") {
            if (cancel_during_filter_catchup && chain_height > index_height) control->cancel();
            UniValue result{UniValue::VOBJ};
            if (index_enabled) {
                UniValue index{UniValue::VOBJ};
                index.pushKV("synced", index_synced);
                index.pushKV("best_block_height", index_height);
                result.pushKV("basic block filter index", std::move(index));
            }
            return result;
        }
        if (method == "getchainstates") {
            UniValue state{UniValue::VOBJ};
            state.pushKV("validated", validated);
            state.pushKV("blocks", chain_height);
            state.pushKV("bestblockhash", BlockHash(chain_height).GetHex());
            UniValue states{UniValue::VARR};
            states.push_back(std::move(state));
            UniValue result{UniValue::VOBJ};
            result.pushKV("chainstates", std::move(states));
            return result;
        }
        if (method == "getwalletinfo") {
            wallet_uris.push_back(uri);
            UniValue result{UniValue::VOBJ};
            result.pushKV("descriptors", true);
            result.pushKV("scanning", false);
            if (locked) result.pushKV("unlocked_until", 0);
            return result;
        }
        if (method == "getblockhash") {
            ++getblockhash_rpc_calls;
            const int height{params[0].getInt<int>()};
            if (change_anchor_after_scan && filter_reads > 0 && height == 2) {
                return UniValue{uint256{uint8_t{99}}.GetHex()};
            }
            return UniValue{BlockHash(height).GetHex()};
        }
        if (method == "getblock") {
            ++getblock_rpc_calls;
            if (!blockOnDisk(params[0].get_str())) {
                UniValue error{UniValue::VOBJ};
                error.pushKV("code", -1);
                error.pushKV("message", "Block not available (pruned data)");
                throw error;
            }
            return UniValue{"00"};
        }
        if (method == "rescanblockchain") {
            wallet_uris.push_back(uri);
            if (rpc_unlock_required) {
                UniValue error{UniValue::VOBJ};
                error.pushKV("code", -13);
                error.pushKV("message", "Please enter the wallet passphrase first");
                throw error;
            }
            const int start{params[0].getInt<int>()};
            const bool include_mempool{params.size() == 1};
            if (include_mempool) {
                mempool_rescans.push_back(start);
                mempool_spend_known = std::find(rescanned.begin(), rescanned.end(), 1) != rescanned.end();
                UniValue result{UniValue::VOBJ};
                result.pushKV("start_height", start);
                result.pushKV("stop_height", null_mempool_rescan_stop ? UniValue{} : UniValue{chain_height});
                return result;
            }
            const int stop{params[1].getInt<int>()};
            if (stop < start) throw std::runtime_error("Invalid rescan range");
            if (fail_first_batch_rescan_pruned && stop > start) {
                fail_first_batch_rescan_pruned = false;
                downloaded_blocks.erase(BlockHash(stop).GetHex());
                UniValue error{UniValue::VOBJ};
                error.pushKV("code", -1);
                error.pushKV("message", "Can't rescan beyond pruned data");
                throw error;
            }
            rescan_calls.emplace_back(start, stop);
            if (extend_chain_during_rescan && chain_height == 2) {
                chain_height = 3;
                if (!cancel_during_filter_catchup) index_height = 3;
            }
            for (int height{start}; height <= stop; ++height) {
                rescanned.push_back(height);
            }
            UniValue result{UniValue::VOBJ};
            result.pushKV("start_height", start);
            result.pushKV("stop_height", null_rescan_stop ? UniValue{} : UniValue{stop});
            return result;
        }
        if (method == "getpeerinfo") {
            ++getpeerinfo_rpc_calls;
            UniValue peers{UniValue::VARR};
            auto add_peer = [&](int64_t id, bool witness) {
                UniValue services{UniValue::VARR};
                services.push_back("NETWORK");
                if (witness) services.push_back("WITNESS");
                UniValue peer{UniValue::VOBJ};
                peer.pushKV("id", id);
                peer.pushKV("servicesnames", std::move(services));
                peers.push_back(std::move(peer));
            };
            if (multiple_archival_peers) {
                add_peer(7, true);
                add_peer(9, true);
            } else if (archival_peer) {
                add_peer(7, false);
            }
            return peers;
        }
        if (method == "getblockfrompeer") {
            const int64_t peer_id{params[1].getInt<int64_t>()};
            const bool valid_peer{(archival_peer && peer_id == 7) ||
                                  (multiple_archival_peers && (peer_id == 7 || peer_id == 9))};
            if (!valid_peer) throw std::runtime_error("Unknown test peer");
            const auto& hash{params[0].get_str()};
            requested_blocks.push_back(hash);
            requested_blocks_from_peers.emplace_back(hash, peer_id);
            downloaded_blocks.insert(hash);
            return UniValue{UniValue::VOBJ};
        }
        throw std::runtime_error("Unexpected RPC: " + method);
    }

    bool readFilters(int start, int end, std::vector<BlockFilter>& filters)
    {
        ++filter_reads;
        filter_ranges.emplace_back(start, end);
        if (cancel_during_scan) control->cancel();
        if (!filter_read_ok) return false;
        filters.clear();
        for (int height{start}; height <= end; ++height) {
            const auto hash{BlockHash(height)};
            GCSFilter::ElementSet elements;
            if (height > 0) {
                elements.insert(GCSFilter::Element{static_cast<unsigned char>(
                    (expand_scripts_after_scan || expand_scripts_after_mempool_rescan) && height == 2 ? 0x52 : 0x51)});
            }
            const GCSFilter filter{
                {hash.GetUint64(0), hash.GetUint64(1), BASIC_FILTER_P, BASIC_FILTER_M}, elements};
            filters.emplace_back(BlockFilterType::BASIC, hash, filter.GetEncoded(), false);
        }
        if (short_filter_range && !filters.empty()) filters.pop_back();
        return true;
    }

    std::vector<CScript> currentScripts() const
    {
        if (empty_scripts) return {};
        std::vector<CScript> scripts{CScript{} << (unspendable_script ? OP_RETURN : OP_TRUE)};
        if ((expand_scripts_after_scan && filter_reads > 0) ||
            (expand_scripts_after_mempool_rescan && !mempool_rescans.empty())) {
            scripts.push_back(CScript{} << OP_2);
        }
        return scripts;
    }

    std::string currentScriptHash() const
    {
        GCSFilter::ElementSet set;
        for (const auto& script : currentScripts()) {
            set.emplace(script.begin(), script.end());
        }
        return wallet_history::ComputeScriptSetHash(set);
    }

    wallet_history::Result recover(const std::string& wallet_name = "test-wallet")
    {
        wallet_history::Backend backend;
        backend.rpc = [this](const std::string& method, const UniValue& params, const std::string& uri) {
            return rpc(method, params, uri);
        };
        backend.read_filters = [this](int start, int end, std::vector<BlockFilter>& filters) {
            return readFilters(start, end, filters);
        };
        backend.read_scripts = [this] { return currentScripts(); };
        if (use_fast_hooks) {
            backend.is_block_available = [this](const std::string& hash) -> std::optional<bool> {
                return blockOnDisk(hash);
            };
            backend.block_hash_at_height = [this](int height) -> std::optional<std::string> {
                if (height < 0 || height > chain_height) return std::nullopt;
                if (change_anchor_after_scan && filter_reads > 0 && height == 2) {
                    return uint256{uint8_t{99}}.GetHex();
                }
                return BlockHash(height).GetHex();
            };
        }
        backend.read_checkpoint = [this]() -> std::optional<Checkpoint> {
            return stored_checkpoint;
        };
        backend.write_checkpoint = [this](const Checkpoint& cp) -> bool {
            stored_checkpoint = cp;
            written_checkpoints.push_back(cp);
            return true;
        };
        return wallet_history::Recover(backend, wallet_name, control);
    }
};
} // namespace

class WalletHistoryRecoveryBackendTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void requiresPruningAndFilterIndex();
    void waitsForRequiredState();
    void honorsWalletUnlockState();
    void rejectsScriptsExcludedFromBasicFilters();
    void retrievesMissingBlocksBeforeRescanning();
    void rejectsFailedOrIncompleteFilterReads();
    void cancelsBeforeRescanning();
    void rescansMatchesInOrderAndEscapesWalletName();
    void rejectsChangedChainAnchor();
    void rejectsIncompleteWalletRescan();
    void repeatsDiscoveryAfterScriptExpansion();
    void repeatsDiscoveryAfterMempoolScriptExpansion();
    void catchesUpNewSpendsBeforeCompletion();
    void cancelsWhileNewBlockFiltersCatchUp();
    void replaysMempoolAfterFundingRecovery();
    void rejectsIncompleteMempoolRescan();
    void resumesFromValidatedCheckpointAndInvalidatesOnChange();
    void pipelinesPrefetchAndCoalescesContiguousRescans();
    void fallsBackToSingleBlockFetchWhenCoalescedBatchPruned();
    void fastHooksAvoidGetblockAndGetblockhashRpcs();
    void cancelWakesWaitForImmediately();
};

void WalletHistoryRecoveryBackendTests::requiresPruningAndFilterIndex()
{
    FakeRecoveryNode unpruned;
    unpruned.pruned = false;
    QCOMPARE(unpruned.recover().outcome, Outcome::Disabled);
    QCOMPARE(unpruned.filter_reads, 0);

    FakeRecoveryNode without_filters;
    without_filters.index_enabled = false;
    QCOMPARE(without_filters.recover().outcome, Outcome::Disabled);
    QCOMPARE(without_filters.filter_reads, 0);
}

void WalletHistoryRecoveryBackendTests::waitsForRequiredState()
{
    for (int scenario{0}; scenario < 6; ++scenario) {
        FakeRecoveryNode node;
        switch (scenario) {
        case 0: node.index_synced = false; break;
        case 1: node.index_height = 1; break;
        case 2: node.initial_download = true; break;
        case 3: node.validated = false; break;
        case 4: node.locked = true; break;
        case 5: node.empty_scripts = true; break;
        }
        const auto result{node.recover()};
        QCOMPARE(result.outcome, Outcome::Retry);
        QCOMPARE(node.filter_reads, 0);
        QVERIFY(node.rescanned.empty());
        QVERIFY(node.control->snapshot().phase != Phase::Complete);
    }
}

void WalletHistoryRecoveryBackendTests::honorsWalletUnlockState()
{
    FakeRecoveryNode locked;
    locked.locked = true;
    QCOMPARE(locked.recover().outcome, Outcome::Retry);
    QCOMPARE(locked.control->snapshot().phase, Phase::WaitingForWallet);
    QVERIFY(locked.control->snapshot().needs_unlock);
    QVERIFY(locked.rescanned.empty());

    FakeRecoveryNode unlocked_by_interface;
    unlocked_by_interface.locked = true;
    unlocked_by_interface.control->wallet_unlocked = true;
    QCOMPARE(unlocked_by_interface.recover().outcome, Outcome::Complete);
    QCOMPARE(unlocked_by_interface.rescanned, (std::vector<int>{1, 2}));

    FakeRecoveryNode relocked;
    relocked.locked = true;
    relocked.control->wallet_unlocked = true;
    relocked.rpc_unlock_required = true;
    QCOMPARE(relocked.recover().outcome, Outcome::Retry);
    QVERIFY(relocked.control->snapshot().needs_unlock);
    QVERIFY(relocked.rescanned.empty());
}

void WalletHistoryRecoveryBackendTests::rejectsScriptsExcludedFromBasicFilters()
{
    FakeRecoveryNode node;
    node.unspendable_script = true;
    QCOMPARE(node.recover().outcome, Outcome::Failed);
    QCOMPARE(node.filter_reads, 0);
    QVERIFY(node.rescanned.empty());
}

void WalletHistoryRecoveryBackendTests::retrievesMissingBlocksBeforeRescanning()
{
    FakeRecoveryNode no_peer;
    no_peer.missing_blocks = true;
    QCOMPARE(no_peer.recover().outcome, Outcome::Failed);
    QVERIFY(no_peer.rescanned.empty());
    QVERIFY(no_peer.requested_blocks.empty());

    FakeRecoveryNode with_peer;
    with_peer.missing_blocks = true;
    with_peer.archival_peer = true;
    QCOMPARE(with_peer.recover().outcome, Outcome::Complete);
    QCOMPARE(with_peer.requested_blocks, (std::vector<std::string>{BlockHash(1).GetHex(), BlockHash(2).GetHex()}));
    QCOMPARE(with_peer.rescanned, (std::vector<int>{1, 2}));
    QCOMPARE(with_peer.getpeerinfo_rpc_calls, 1);
}

void WalletHistoryRecoveryBackendTests::rejectsFailedOrIncompleteFilterReads()
{
    for (bool short_range : {false, true}) {
        FakeRecoveryNode node;
        node.filter_read_ok = short_range;
        node.short_filter_range = short_range;
        QCOMPARE(node.recover().outcome, Outcome::Failed);
        QVERIFY(node.rescanned.empty());
        QCOMPARE(node.control->snapshot().phase, Phase::Failed);
    }
}

void WalletHistoryRecoveryBackendTests::cancelsBeforeRescanning()
{
    FakeRecoveryNode before;
    before.control->cancel();
    QCOMPARE(before.recover().outcome, Outcome::Cancelled);
    QCOMPARE(before.rpc_calls, 0);

    FakeRecoveryNode during;
    during.cancel_during_scan = true;
    QCOMPARE(during.recover().outcome, Outcome::Cancelled);
    QVERIFY(during.rescanned.empty());
    QCOMPARE(during.control->snapshot().phase, Phase::Cancelled);
}

void WalletHistoryRecoveryBackendTests::rescansMatchesInOrderAndEscapesWalletName()
{
    FakeRecoveryNode node;
    const auto result{node.recover("wallet /#%")};
    QVERIFY2(result.outcome == Outcome::Complete, result.error.c_str());
    QCOMPARE(node.filter_reads, 1);
    QCOMPARE(node.rescanned, (std::vector<int>{1, 2}));
    QCOMPARE(node.rescan_calls, (std::vector<std::pair<int, int>>{{1, 2}}));
    QVERIFY(!node.wallet_uris.empty());
    for (const auto& uri : node.wallet_uris) {
        QCOMPARE(uri, std::string{"/wallet/wallet%20%2F%23%25"});
    }
    QCOMPARE(node.control->snapshot().phase, Phase::Complete);
}

void WalletHistoryRecoveryBackendTests::rejectsChangedChainAnchor()
{
    FakeRecoveryNode node;
    node.change_anchor_after_scan = true;
    const auto result{node.recover()};
    QVERIFY(result.outcome != Outcome::Complete);
    QVERIFY(node.rescanned.empty());
    QVERIFY(node.control->snapshot().phase != Phase::Complete);
}

void WalletHistoryRecoveryBackendTests::rejectsIncompleteWalletRescan()
{
    FakeRecoveryNode node;
    node.null_rescan_stop = true;
    QCOMPARE(node.recover().outcome, Outcome::Failed);
    QCOMPARE(node.rescanned, (std::vector<int>{1, 2}));
    QCOMPARE(node.control->snapshot().phase, Phase::Failed);
}

void WalletHistoryRecoveryBackendTests::repeatsDiscoveryAfterScriptExpansion()
{
    FakeRecoveryNode node;
    node.expand_scripts_after_scan = true;
    const auto result{node.recover()};
    QVERIFY2(result.outcome == Outcome::Complete, result.error.c_str());
    QCOMPARE(node.filter_reads, 2);
    // Pass 1 matches block 1 with old script; pass 2 matches ONLY delta script (block 2).
    QCOMPARE(node.rescanned, (std::vector<int>{1, 2}));
    QCOMPARE(node.control->snapshot().phase, Phase::Complete);
}

void WalletHistoryRecoveryBackendTests::repeatsDiscoveryAfterMempoolScriptExpansion()
{
    FakeRecoveryNode node;
    node.expand_scripts_after_mempool_rescan = true;
    const auto result{node.recover()};
    QVERIFY2(result.outcome == Outcome::Complete, result.error.c_str());
    QCOMPARE(node.filter_ranges, (std::vector<std::pair<int, int>>{{0, 2}, {0, 2}}));
    // Delta-script matching in pass 2 avoids re-rescanning block 1.
    QCOMPARE(node.rescanned, (std::vector<int>{1, 2}));
    QCOMPARE(node.mempool_rescans, (std::vector<int>{2, 2}));
    QCOMPARE(node.control->snapshot().phase, Phase::Complete);
}

void WalletHistoryRecoveryBackendTests::catchesUpNewSpendsBeforeCompletion()
{
    FakeRecoveryNode node;
    node.extend_chain_during_rescan = true;
    const auto result{node.recover()};
    QVERIFY2(result.outcome == Outcome::Complete, result.error.c_str());
    QCOMPARE(node.rescanned, (std::vector<int>{1, 2, 3}));
    QCOMPARE(node.filter_ranges, (std::vector<std::pair<int, int>>{{0, 2}, {3, 3}}));
    QCOMPARE(node.mempool_rescans, (std::vector<int>{3}));
    QCOMPARE(node.control->snapshot().phase, Phase::Complete);
}

void WalletHistoryRecoveryBackendTests::cancelsWhileNewBlockFiltersCatchUp()
{
    FakeRecoveryNode node;
    node.extend_chain_during_rescan = true;
    node.cancel_during_filter_catchup = true;
    const auto result{node.recover()};
    QCOMPARE(result.outcome, Outcome::Cancelled);
    QCOMPARE(node.rescanned, (std::vector<int>{1, 2}));
    QCOMPARE(node.control->snapshot().phase, Phase::Cancelled);
}

void WalletHistoryRecoveryBackendTests::replaysMempoolAfterFundingRecovery()
{
    FakeRecoveryNode node;
    QVERIFY(!node.mempool_spend_known);
    const auto result{node.recover()};
    QVERIFY2(result.outcome == Outcome::Complete, result.error.c_str());
    QCOMPARE(node.mempool_rescans, (std::vector<int>{2}));
    QVERIFY(node.mempool_spend_known);
    QCOMPARE(node.control->snapshot().phase, Phase::Complete);
}

void WalletHistoryRecoveryBackendTests::rejectsIncompleteMempoolRescan()
{
    FakeRecoveryNode node;
    node.null_mempool_rescan_stop = true;
    const auto result{node.recover()};
    QCOMPARE(result.outcome, Outcome::Failed);
    QCOMPARE(node.rescanned, (std::vector<int>{1, 2}));
    QCOMPARE(node.mempool_rescans, (std::vector<int>{2}));
    QCOMPARE(node.control->snapshot().phase, Phase::Failed);
}

void WalletHistoryRecoveryBackendTests::resumesFromValidatedCheckpointAndInvalidatesOnChange()
{
    // First pass writes a validated checkpoint at tip height 2.
    FakeRecoveryNode node;
    QCOMPARE(node.recover().outcome, Outcome::Complete);
    QCOMPARE(node.written_checkpoints.size(), std::size_t{1});
    const Checkpoint saved{node.written_checkpoints.front()};
    QCOMPARE(saved.height, 2);
    QCOMPARE(saved.block_hash, BlockHash(2).GetHex());
    QCOMPARE(saved.script_set_hash, node.currentScriptHash());

    // Reopening at the same tip skips all historical filters even if blocks 1..2 are pruned offline.
    FakeRecoveryNode same_tip;
    same_tip.stored_checkpoint = saved;
    same_tip.missing_blocks = true;
    same_tip.downloaded_blocks.insert(BlockHash(2).GetHex()); // tip is unpruned
    QCOMPARE(same_tip.recover().outcome, Outcome::Complete);
    QCOMPARE(same_tip.filter_reads, 0);
    QVERIFY(same_tip.rescanned.empty());
    QCOMPARE(same_tip.mempool_rescans, (std::vector<int>{2}));

    // Advancing the chain only scans the new height [3, 3].
    FakeRecoveryNode advanced;
    advanced.stored_checkpoint = saved;
    advanced.chain_height = 3;
    advanced.index_height = 3;
    QCOMPARE(advanced.recover().outcome, Outcome::Complete);
    QCOMPARE(advanced.filter_ranges, (std::vector<std::pair<int, int>>{{3, 3}}));
    QCOMPARE(advanced.rescanned, (std::vector<int>{3}));
    QCOMPARE(advanced.stored_checkpoint->height, 3);

    // A mismatched checkpoint block hash (reorg) forces a full scan from genesis.
    FakeRecoveryNode reorged;
    reorged.stored_checkpoint = Checkpoint{1, 2, uint256{uint8_t{77}}.GetHex(), saved.script_set_hash};
    QCOMPARE(reorged.recover().outcome, Outcome::Complete);
    QCOMPARE(reorged.filter_ranges, (std::vector<std::pair<int, int>>{{0, 2}}));
    QCOMPARE(reorged.rescanned, (std::vector<int>{1, 2}));

    // A changed script set invalidates the checkpoint and rescans from genesis.
    FakeRecoveryNode scripts_changed;
    scripts_changed.stored_checkpoint = Checkpoint{1, 2, BlockHash(2).GetHex(), "stale-script-hash"};
    QCOMPARE(scripts_changed.recover().outcome, Outcome::Complete);
    QCOMPARE(scripts_changed.filter_ranges, (std::vector<std::pair<int, int>>{{0, 2}}));
    QCOMPARE(scripts_changed.rescanned, (std::vector<int>{1, 2}));
}

void WalletHistoryRecoveryBackendTests::pipelinesPrefetchAndCoalescesContiguousRescans()
{
    FakeRecoveryNode node;
    node.chain_height = 4;
    node.index_height = 4;
    node.missing_blocks = true;
    node.multiple_archival_peers = true;
    const auto result{node.recover()};
    QVERIFY2(result.outcome == Outcome::Complete, result.error.c_str());
    // All 4 contiguous candidate blocks (1..4) prefetched across peers and rescanned in one call.
    QCOMPARE(node.getpeerinfo_rpc_calls, 1);
    QCOMPARE(node.requested_blocks_from_peers.size(), std::size_t{4});
    QCOMPARE(node.requested_blocks_from_peers[0].second, 7);
    QCOMPARE(node.requested_blocks_from_peers[1].second, 9);
    QCOMPARE(node.rescan_calls, (std::vector<std::pair<int, int>>{{1, 4}}));
    QCOMPARE(node.rescanned, (std::vector<int>{1, 2, 3, 4}));
    const auto snap{node.control->snapshot()};
    QCOMPARE(snap.matched_blocks, 4);
    QCOMPARE(snap.downloaded_blocks, 4);
    QCOMPARE(snap.rescanned_blocks, 4);
}

void WalletHistoryRecoveryBackendTests::fallsBackToSingleBlockFetchWhenCoalescedBatchPruned()
{
    FakeRecoveryNode node;
    node.missing_blocks = true;
    node.archival_peer = true;
    node.fail_first_batch_rescan_pruned = true;
    const auto result{node.recover()};
    QVERIFY2(result.outcome == Outcome::Complete, result.error.c_str());
    // Fallback re-fetches block 2 and rescans heights 1 and 2 individually.
    QCOMPARE(node.rescan_calls, (std::vector<std::pair<int, int>>{{1, 1}, {2, 2}}));
    QCOMPARE(node.rescanned, (std::vector<int>{1, 2}));
}

void WalletHistoryRecoveryBackendTests::fastHooksAvoidGetblockAndGetblockhashRpcs()
{
    FakeRecoveryNode node;
    node.use_fast_hooks = true;
    const auto result{node.recover()};
    QVERIFY2(result.outcome == Outcome::Complete, result.error.c_str());
    QCOMPARE(node.getblock_rpc_calls, 0);
    QCOMPARE(node.getblockhash_rpc_calls, 0);
    QCOMPARE(node.rescanned, (std::vector<int>{1, 2}));
}

void WalletHistoryRecoveryBackendTests::cancelWakesWaitForImmediately()
{
    auto control = std::make_shared<wallet_history::Control>();
    const auto started = std::chrono::steady_clock::now();
    std::thread canceller([control] {
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
        control->cancel();
    });
    const bool completed_wait = control->waitFor(std::chrono::milliseconds{5000});
    canceller.join();
    const auto elapsed = std::chrono::steady_clock::now() - started;
    QVERIFY(!completed_wait);
    QVERIFY(elapsed < std::chrono::milliseconds{1000});
}

#ifdef BITCOINQML_NO_TEST_MAIN
BITCOINQML_REGISTER_QT_TEST(WalletHistoryRecoveryBackendTests)
#else
QTEST_MAIN(WalletHistoryRecoveryBackendTests)
#endif
#include "test_wallethistoryrecoverybackend.moc"
