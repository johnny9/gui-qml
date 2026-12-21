// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#ifndef BITCOIN_QML_TEST_MOCKS_RECEIVEEDITORTEST_H
#define BITCOIN_QML_TEST_MOCKS_RECEIVEEDITORTEST_H
#include <qml/models/walletreceivemodel.h>
#include <qml/offguideleter.h>
#include <test/mocks/manualexecutor.h>

#include <atomic>
#include <deque>
#include <limits>
#include <map>

/** Controlled public value ports, not a substitute request/editor reducer.
 * Production models make every validation, conflict, close and outcome choice.
 * This fixture records original effects and supplies explicit storage facts. */
struct ReceiveEditorCallbacks {
    using Source = requestedit::Source;
    using Values = requestedit::Editor::Values;
    using Error = walletrequests::Error;
    ManualExecutor execution;
    std::shared_ptr<execution::WorkerQueue> work_queue{
        std::make_shared<execution::WorkerQueue>(execution.executor().makeQueue(execution::WorkerKind::Priority))};
    std::shared_ptr<execution::WorkerQueue> file_io_queue{
        std::make_shared<execution::WorkerQueue>(execution.executor().makeQueue(execution::WorkerKind::Pool))};
    ManualExecutor editor_work;
    bool accepting_edits{true};
    std::deque<std::function<void()>> gui;
    const walletopening::Opening opening{std::make_shared<const walletopening::Identity>()};
    const std::shared_ptr<std::atomic<uint64_t>> epoch{std::make_shared<std::atomic<uint64_t>>(0)};
    static constexpr uint64_t CLOSED_EPOCH{std::numeric_limits<uint64_t>::max()};
    void advanceEpoch()
    {
        auto old = epoch->load();
        while (old != CLOSED_EPOCH && !epoch->compare_exchange_weak(old, old + 1)) {}
    }
    std::map<int64_t, Source> records;
    Source draft;
    std::shared_ptr<const walletrequests::AddressRequest> reservation;
    uint64_t request_id{0};
    int reads{0}, writes{0}, generations{0}, authorizations{0}, preferences{0}, clipboard{0}, file_writes{0}, inspections{0};
    Error next_write{Error::None}, next_generation{Error::None};
    bool save_request{true}, save_label{true}, preference_saves{true}, closed{false}, target_exists{false}, target_changed{false};
    bool label_conflict_after_write{false};
    QString clipboard_text, written_path;
    QImage clipboard_image, written_image;
    requestshare::Delivery delivery{requestshare::Delivery::Accepted};
    std::vector<requestedit::EditRequest> attempts;
    std::string target_version{"original-version"};
    ReceiveEditorCallbacks()
    {
        draft.view = 2; draft.loaded = draft.current = true;
        Source saved; saved.id = 17; saved.revision = 1; saved.loaded = saved.current = saved.exists = true; saved.view = 2;
        saved.address = QStringLiteral("bcrt1q-original"); saved.address_type = QStringLiteral("bech32");
        saved.created = QDateTime::fromSecsSinceEpoch(1'700'000'000);
        saved.values[requestedit::Label].text = QStringLiteral("original label");
        saved.values[requestedit::Message].text = QStringLiteral("original message");
        saved.values[requestedit::Note].text = QStringLiteral("original private note");
        saved.values[requestedit::Amount].amount = 100;
        records.emplace(17, saved);
    }
    Source snapshot(int64_t id, uint64_t view)
    {
        ++reads;
        auto value = id == 0 ? draft : records.contains(id) ? records.at(id) : Source{};
        value.view = view; value.loaded = true; value.closed = closed;
        if (id > 0 && !records.contains(id)) { value.id = id; value.current = true; }
        const auto captured = epoch->load();
        value.permission = [epoch = epoch, captured] { return captured != CLOSED_EPOCH && epoch->load() == captured; };
        return value;
    }
    static walletrequests::SharedRecord record(const Source& source)
    {
        walletrequests::Record result;
        result.entry.id = source.id; result.revision = source.revision;
        result.entry.recipient.address = source.address.toStdString();
        result.entry.recipient.label = source.values[requestedit::Label].text.toStdString();
        result.entry.recipient.message = source.values[requestedit::Message].text.toStdString();
        result.entry.recipient.noteSelf = source.values[requestedit::Note].text.toStdString();
        result.entry.recipient.amount = source.values[requestedit::Amount].amount;
        result.entry.payment_received = source.used;
        result.display.address = source.address; result.display.address_type = source.address_type;
        result.display.label = source.values[requestedit::Label].text; result.display.message = source.values[requestedit::Message].text;
        result.display.note = source.values[requestedit::Note].text;
        return std::make_shared<const walletrequests::Record>(std::move(result));
    }
    PaymentRequestEditorModel::Callbacks editors()
    {
        PaymentRequestEditorModel::Callbacks ports;
        ports.post = [this](auto turn) { gui.push_back(std::move(turn)); };
        ports.read = [this](int64_t id, uint64_t view, auto done) {
            const bool accepted = editor_work.outcomes.post([this, id, view, done = std::move(done)] {
                done(snapshot(id, view));
            });
            return execution::SubmitResult{accepted ? execution::Rejection::None : execution::Rejection::Transport};
        };
        ports.beginWrite = [this]() -> PaymentRequestEditorModel::Writer {
            if (!accepting_edits || closed) return {};
            return [this](const requestedit::EditRequest& intent, auto done) {
                const bool accepted = editor_work.core.post([this, intent, done = std::move(done)] {
                    ++writes; attempts.push_back(intent);
                    requestedit::Write write_result;
                    write_result.actual.id = intent.source.id > 0 ? intent.source.id : 47;
                    write_result.actual.error = std::exchange(next_write, Error::None);
                    if (write_result.actual.error == Error::None || write_result.actual.error == Error::LabelPersistence || write_result.actual.error == Error::Uncertain ||
                        (write_result.actual.error == Error::Changed && label_conflict_after_write)) {
                        write_result.actual.request_saved = save_request;
                        write_result.actual.label_saved = save_label;
                        if (write_result.actual.request_saved) {
                            auto saved = intent.source; saved.id = write_result.actual.id; ++saved.revision;
                            saved.exists = saved.current = saved.loaded = true;
                            saved.values = intent.edit.values; saved.values[requestedit::Mutation].intent = false;
                            saved.reservation.reset(); records[saved.id] = saved;
                            write_result.actual.record = record(saved);
                        }
                        advanceEpoch();
                    }
                    const bool started = editor_work.outcomes.post([done, write_result = std::move(write_result)] {
                        done(write_result);
                    });
                    Q_ASSERT(started);
                });
                return execution::SubmitResult{accepted ? execution::Rejection::None : execution::Rejection::Transport};
            };
        };
        return ports;
    }
    AddressReservationModel::Callbacks reservations()
    {
        AddressReservationModel::Callbacks ports;
        ports.post = [this](auto turn) { gui.push_back(std::move(turn)); };
        const auto submit = [this](walletrequests::Command command, std::function<void(const walletrequests::Result&)> done, bool authorized) {
            if (closed) return AddressReservationModel::StartResult{{}, {}, execution::Rejection::Closed};
            auto intent = command.resume;
            if (!intent) intent = std::make_shared<const walletrequests::AddressRequest>(walletrequests::AddressRequest{
                opening, ++request_id, command.view, command.view_revision, command.draft, command.next, command.explicit_type, false,
                command.kind == walletrequests::Kind::SelectAddress, command.remember_type});
            if (execution.outcomes.closed()) return AddressReservationModel::StartResult{intent, {}, execution::Rejection::Closed};
            const bool accepted = execution.core.post([this, command, intent, authorized, done = std::move(done)]() mutable {
                walletrequests::Result result;
                if (command.kind == walletrequests::Kind::ForgetAddress) {
                    reservation.reset(); draft.reservation.reset(); advanceEpoch();
                } else if (intent->revoked->load()) {
                    result.error = Error::Changed;
                } else {
                    if (authorized) ++authorizations;
                    result.error = std::exchange(next_generation, Error::None);
                    if (result.error == Error::None) {
                        QString type = command.draft.address_type;
                        if (command.resume) type = command.resume->draft.address_type;
                        if (type.isEmpty()) type = QStringLiteral("bech32");
                        if (command.kind == walletrequests::Kind::SelectAddress && command.draft.address == records.at(17).address) {
                            result.request_loaded = true; result.id = 17; result.record = record(records.at(17));
                        } else {
                            QString address = draft.address;
                            if (command.kind == walletrequests::Kind::SelectAddress) address = command.draft.address;
                            else if (command.next || address.isEmpty() || draft.address_type != type) address = QStringLiteral("bcrt1q-generated-%1").arg(++generations);
                            result.address = walletrequests::ReservedAddress{{}, address, type, {}, true};
                            if (command.remember_type) {
                                ++preferences; result.preference_requested = true; result.preference_saved = preference_saves;
                                if (!preference_saves) result.error = Error::PreferencePersistence;
                            }
                            reservation = intent; draft.reservation = intent; draft.address = address; draft.address_type = type;
                            draft.used = false; draft.current = true; advanceEpoch();
                        }
                    }
                }
                (void)execution.outcomes.post([done = std::move(done), result = std::move(result)] { done(result); });
            });
            return AddressReservationModel::StartResult{intent, {}, accepted ? execution::Rejection::None : execution::Rejection::Transport};
        };
        ports.submit = [submit](auto command, auto done) { return submit(std::move(command), std::move(done), false); };
        ports.authorize = [submit](auto command, const QString&, auto done) { return submit(std::move(command), std::move(done), true); };
        return ports;
    }
    requestshare::Services sharing()
    {
        requestshare::Services ports;
        ports.post = [this](auto turn) { gui.push_back(std::move(turn)); };
        ports.work_queue = work_queue;
        ports.file_io_queue = file_io_queue;
        ports.hold = [] { return std::make_shared<int>(); };
        ports.read = [this](int64_t id, auto done) {
            if (execution.outcomes.closed()) return execution::SubmitResult{execution::Rejection::Closed};
            const bool accepted = execution.outcomes.post([this, id, done = std::move(done)]() mutable {
                requestshare::Source result; result.opening = opening; result.request_id = id;
                const auto source = snapshot(id, 0); result.record_revision = source.revision; result.current = source.permission;
                if (closed) result.error = requestshare::Error::Closed;
                else if (!source.exists) result.error = requestshare::Error::Missing;
                else if (source.used) result.error = requestshare::Error::Used;
                else if (!source.current) result.error = requestshare::Error::Changed;
                // Opaque injected prepared payload. Production formatting and
                // independent QR decoding have separate Core/renderer oracles.
                else result.payload = QStringLiteral("bitcoin:bcrt1q-original?amount=0.000001&message=original%20message");
                done(std::move(result));
            });
            return execution::SubmitResult{accepted ? execution::Rejection::None : execution::Rejection::Transport};
        };
        ports.render = [](const QString&) { QImage image{21, 21, QImage::Format_RGB32}; image.fill(Qt::black); return image; };
        ports.deliver = [this](requestshare::Kind kind, const QString& text, const QImage& image) {
            ++clipboard;
            if (delivery == requestshare::Delivery::Accepted) { if (kind == requestshare::Kind::Uri) clipboard_text = text; else clipboard_image = image; }
            return delivery;
        };
        auto files = std::make_shared<requestimageexport::Services>();
        files->inspect = [this](const QUrl& url) {
            ++inspections;
            return backup::Proposal{url.toLocalFile().toStdString(), target_version, target_exists, false, backup::Error::None};
        };
        files->write = [this](const backup::Proposal& target, bool, const QImage& image, const std::shared_ptr<requestshare::Request>& share_request) {
            if (target_changed) return backup::WriteResult{backup::Error::Changed};
            if (!share_request->acceptWork()) return backup::WriteResult{backup::Error::Changed};
            ++file_writes; written_image = image; written_path = QString::fromStdString(target.path); return backup::WriteResult{};
        };
        ports.files = std::move(files); return ports;
    }
    WalletReceiveModel::Erase eraseCallback()
    {
        return [this](int64_t id, uint64_t /*revision*/, uint64_t /*view*/, std::function<void(walletrequests::Result)> done) {
            if (!accepting_edits || closed) return execution::SubmitResult{execution::Rejection::Closed};
            const bool accepted = editor_work.core.post([this, id, done = std::move(done)] {
                ++writes;
                walletrequests::Result actual;
                actual.id = id;
                actual.error = std::exchange(next_write, Error::None);
                if (actual.error == Error::None || actual.error == Error::Uncertain) {
                    actual.erased = save_request;
                    if (actual.erased) records.erase(id);
                    advanceEpoch();
                }
                const bool started = editor_work.outcomes.post([done, actual = std::move(actual)] {
                    done(actual);
                });
                Q_ASSERT(started);
            });
            return execution::SubmitResult{accepted ? execution::Rejection::None : execution::Rejection::Transport};
        };
    }
    WalletReceiveModel::Callbacks all() { return {editors(), reservations(), sharing(), {}, eraseCallback()}; }
    void publish() { for (size_t turns{0}; !gui.empty() && turns < 1000; ++turns) { auto turn = std::move(gui.front()); gui.pop_front(); turn(); } }
    void drainWorkers()
    {
        do {
            execution.drain();
            editor_work.drain();
        } while (!execution.quiescent() || !editor_work.quiescent());
    }
    void drain() { for (size_t turns{0}; turns < 1000; ++turns) { drainWorkers(); if (gui.empty()) return; publish(); } }
    void domain()
    {
        while (execution.step(execution::WorkerKind::Priority) ||
               editor_work.step(execution::WorkerKind::Priority)) {}
        publish();
    }
    bool quiescent() { return execution.quiescent() && editor_work.quiescent(); }
    void useDraft() { draft.used = true; advanceEpoch(); }
    void useSaved(int64_t id) { records.at(id).used = true; ++records.at(id).revision; advanceEpoch(); }
};
#endif // BITCOIN_QML_TEST_MOCKS_RECEIVEEDITORTEST_H
