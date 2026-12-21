// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/models/peercommandmodel.h>
#include <qml/models/peerdetailsmodel.h>

#include <interfaces/node.h>
#include <netbase.h>

#include <algorithm>
#include <optional>
#include <utility>

namespace {
bool MatchesConnection(const PeerConnection& expected, const CNodeStats& current)
{
    return expected.node_id == current.nodeid &&
           expected.connected == current.m_connected &&
           expected.endpoint == current.addr &&
           (expected.session.isEmpty() || expected.session == QString::fromStdString(current.m_session_id));
}

bool ConnectionPresent(const PeerConnection& target, const interfaces::Node::NodesStats& stats)
{
    return std::any_of(stats.begin(), stats.end(), [&](const auto& entry) {
        return MatchesConnection(target, std::get<0>(entry));
    });
}

bool ValidBanDuration(int64_t seconds)
{
    return seconds == int64_t(PeerCommandModel::BanDuration::Hour) ||
           seconds == int64_t(PeerCommandModel::BanDuration::Day) ||
           seconds == int64_t(PeerCommandModel::BanDuration::Week) ||
           seconds == int64_t(PeerCommandModel::BanDuration::Year);
}
} // namespace

PeerCommandModel::PeerCommandModel(interfaces::Node& node, std::shared_ptr<execution::WorkerQueue> node_queue,
                                   guithread::Post post, std::function<bool()> ready, QObject* parent)
    : QObject(parent),
      m_node(node),
      m_ready(std::move(ready)),
      m_task(std::make_unique<execution::AsyncTask>(
          std::move(node_queue),
          [this] { if (!m_closed) Q_EMIT changed(); },
          guithread::ReliablePost(std::move(post))))
{
}

PeerCommandModel::~PeerCommandModel() { close(); }

QString PeerCommandModel::banDurationText() const
{
    using Duration = BanDuration;
    if (m_ban_duration >= int64_t(Duration::Year)) return tr("1 year");
    if (m_ban_duration >= int64_t(Duration::Week)) return tr("1 week");
    if (m_ban_duration >= int64_t(Duration::Day)) return tr("1 day");
    return tr("1 hour");
}

bool PeerCommandModel::requestDisconnect(PeerDetailsModel* peer, QObject* owner)
{
    if (!peer || !peer->canDisconnect()) return false;
    return requestDisconnect(peer->commandTarget(), owner);
}

bool PeerCommandModel::requestBan(PeerDetailsModel* peer, int duration, QObject* owner)
{
    if (!peer || !peer->canBan()) return false;
    return requestBan(peer->commandTarget(), static_cast<int64_t>(duration), owner);
}

bool PeerCommandModel::requestDisconnect(const PeerConnection& target, QObject* owner)
{
    if (!canStart() || m_prompt != Prompt::None || target.node_id < 0) return false;
    m_prompt = Prompt::Disconnect;
    m_prompt_owner = owner;
    m_target = target;
    m_ban_duration = 0;
    m_error.clear();
    m_error_shown = false;
    m_error_owner.clear();
    Q_EMIT changed();
    return true;
}

bool PeerCommandModel::requestBan(const PeerConnection& target, int64_t duration, QObject* owner)
{
    if (!canStart() || m_prompt != Prompt::None || target.node_id < 0) return false;
    m_prompt = Prompt::Ban;
    m_prompt_owner = owner;
    m_target = target;
    m_ban_duration = duration;
    m_error.clear();
    m_error_shown = false;
    m_error_owner.clear();
    Q_EMIT changed();
    return true;
}

bool PeerCommandModel::confirm(QObject* owner)
{
    if (m_closed || m_prompt == Prompt::None) return false;
    if (owner && m_prompt_owner && owner != m_prompt_owner) return false;

    const Prompt kind = std::exchange(m_prompt, Prompt::None);
    const QPointer<QObject> command_owner = std::exchange(m_prompt_owner, {});
    const PeerConnection target = m_target;
    const int64_t duration = m_ban_duration;

    if (!canStart()) {
        complete(command_owner, {Outcome::Rejected, tr("The node is busy or closing. The peer command did not run.")});
        return false;
    }

    const bool started = m_task->tryRun(
        [node = &m_node, kind, target, duration]() -> ExecutionResult {
            std::optional<CNetAddr> address;
            try {
                if (target.node_id < 0) {
                    return {Outcome::Rejected, tr("The peer connection is invalid.")};
                }
                if (kind == Prompt::Ban) {
                    if (!ValidBanDuration(duration) || target.raw_address.isEmpty() || target.raw_address.size() > 512) {
                        return {Outcome::Rejected, tr("The ban duration or address is invalid.")};
                    }
                    address = LookupHost(target.raw_address.toStdString(), false);
                    if (!address) return {Outcome::Rejected, tr("The peer address is invalid.")};
                    if (!CSubNet{*address}.IsValid()) {
                        return {Outcome::Rejected, tr("The peer network does not support an IP-subnet ban.")};
                    }
                }
                interfaces::Node::NodesStats stats;
                if (!node->getNodesStats(stats)) {
                    return {Outcome::Rejected, tr("This peer's connection could not be checked.")};
                }
                if (!ConnectionPresent(target, stats)) {
                    return {Outcome::Rejected, tr("This peer is no longer connected.")};
                }
            } catch (...) {
                return {Outcome::Rejected, tr("This peer's connection could not be checked.")};
            }

            bool ban_applied{false};
            try {
                if (kind == Prompt::Disconnect) {
                    if (!node->disconnectById(target.node_id)) {
                        return {Outcome::Rejected, tr("The peer could not be disconnected. It may already be disconnected.")};
                    }
                    return {Outcome::Succeeded, {}};
                }
                ban_applied = node->ban(*address, duration);
                if (!ban_applied) return {Outcome::Rejected, tr("The peer could not be banned.")};
                if (!node->disconnectByAddress(*address)) {
                    return {Outcome::PartiallyApplied, tr("The ban was applied, but disconnecting the peer was not confirmed.")};
                }
                return {Outcome::Succeeded, {}};
            } catch (...) {
                if (ban_applied) {
                    return {Outcome::PartiallyApplied, tr("The peer was banned but may still be connected.")};
                }
                return {Outcome::Rejected, tr("The peer command failed. Check the peer and the ban list before trying again.")};
            }
        },
        [this, command_owner](ExecutionResult result) { complete(command_owner, std::move(result)); },
        [this, command_owner](std::exception_ptr) {
            complete(command_owner, {Outcome::Rejected, tr("The peer command could not start. Try again.")});
        });

    if (!started) {
        complete(command_owner, {Outcome::Rejected, tr("The peer command could not start. Try again.")});
        return false;
    }
    Q_EMIT changed();
    return true;
}

bool PeerCommandModel::cancel(QObject* owner)
{
    if (m_prompt == Prompt::None) return false;
    if (owner && m_prompt_owner && owner != m_prompt_owner) return false;
    m_prompt = Prompt::None;
    m_prompt_owner.clear();
    m_last_outcome = Outcome::Cancelled;
    if (!m_closed) Q_EMIT changed();
    return true;
}

void PeerCommandModel::dismissError(QObject* owner)
{
    if (!m_error_shown) return;
    if (owner && m_error_owner && owner != m_error_owner) return;
    m_error_shown = false;
    m_error_owner.clear();
    if (!m_closed) Q_EMIT changed();
}

void PeerCommandModel::readinessChanged()
{
    if (!m_closed) Q_EMIT changed();
}

void PeerCommandModel::close()
{
    if (std::exchange(m_closed, true)) return;
    m_prompt = Prompt::None;
    m_prompt_owner.clear();
    if (m_task) m_task->close();
    Q_EMIT changed();
}

void PeerCommandModel::complete(QPointer<QObject> owner, ExecutionResult result)
{
    m_last_outcome = result.outcome;
    m_error = result.error;
    m_error_shown = !result.error.isEmpty();
    m_error_owner = m_error_shown ? owner : QPointer<QObject>{};
    if (m_closed) return;
    const QPointer<PeerCommandModel> guard{this};
    Q_EMIT changed();
    if (guard && !m_closed) Q_EMIT finished(result.outcome, result.error);
}
