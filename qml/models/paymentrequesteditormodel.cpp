// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#include <qml/models/paymentrequesteditormodel.h>
#include <qml/guithread.h>

#include <QPointer>
#include <QUuid>

#include <algorithm>
#include <array>
#include <limits>
#include <utility>

namespace {
constexpr uint64_t CLOSED_EPOCH{std::numeric_limits<uint64_t>::max()};
constexpr std::array<const char*, 4> FIELD_IDS{"label", "message", "note", "amount"};

QString ErrorText(walletrequests::Error error, bool saved = false) { return walletrequests::ErrorText(error, saved); }

TextEditError Failure(walletrequests::Error error, bool saved = false)
{
    if (error == walletrequests::Error::None) return {};
    const auto code = error == walletrequests::Error::Closed ? TextEditError::Closed :
        error == walletrequests::Error::Uncertain ? TextEditError::Unknown :
        (error == walletrequests::Error::Changed || error == walletrequests::Error::Missing || error == walletrequests::Error::Paid) ? TextEditError::Changed :
        error == walletrequests::Error::Invalid ? TextEditError::Invalid :
        error == walletrequests::Error::Rejected ? TextEditError::Refused : TextEditError::Persistence;
    return {code, ErrorText(error, saved)};
}

bool ValidValues(const requestedit::Editor::Values& values)
{
    using namespace requestedit;
    size_t bytes{2048};
    for (size_t i{Label}; i <= Note; ++i) {
        if (values[i].text.size() > 16'384) return false;
        bytes += static_cast<size_t>(values[i].text.size()) * sizeof(QChar);
    }
    return bytes <= 60'000 && values[Amount].acceptable && MoneyRange(values[Amount].amount);
}

QString FieldText(const requestedit::Value& value, size_t field)
{
    return field == requestedit::Amount && value.acceptable ? BitcoinAmount::satsToBtcString(value.amount) : value.text;
}
} // namespace

requestedit::Source requestedit::PrepareSource(const walletrequests::SharedRecord& record, uint64_t view)
{
    Source source; source.view = view; source.loaded = source.current = true;
    if (!record) return source;
    source.id = record->entry.id; source.revision = record->revision; source.exists = true;
    source.address = record->display.address; source.address_type = record->display.address_type;
    source.created = record->display.created;
    source.values[Label].text = record->display.label; source.values[Message].text = record->display.message;
    source.values[Note].text = record->display.note; source.values[Amount].amount = record->entry.recipient.amount;
    source.used = record->entry.payment_received;
    if (source.id <= 0 || source.revision == 0 || source.address.size() > 128 || source.address_type.size() > 16 || !ValidValues(source.values)) {
        source.error = walletrequests::Error::Invalid; source.values = {}; source.address.clear(); source.address_type.clear(); source.created = {}; return source;
    }
    source.uri = source.used ? QString{} : record->display.uri;
    return source;
}

PaymentRequestEditorModel::PaymentRequestEditorModel(int64_t id, uint64_t view, Callbacks callbacks,
    std::optional<requestedit::Editor::Values> initial, QObject* parent)
    : QObject(parent),
      m_editor_id(QUuid::createUuid().toString(QUuid::WithoutBraces)),
      m_target_id(id > 0 ? QStringLiteral("request/%1").arg(id) : QStringLiteral("draft/%1").arg(m_editor_id)),
      m_id(id),
      m_view(view),
      m_callbacks(std::move(callbacks)),
      m_post(guithread::ReliablePost(m_callbacks.post)),
      m_editor({m_editor_id.toStdString(), m_target_id.toStdString()}),
      m_initial(std::move(initial))
{
    connect(&m_label, &TextEditInput::edited, this, [this](const QString& value) { edit(requestedit::Label, {value}); });
    connect(&m_message, &TextEditInput::edited, this, [this](const QString& value) { edit(requestedit::Message, {value}); });
    connect(&m_note, &TextEditInput::edited, this, [this](const QString& value) { edit(requestedit::Note, {value}); });
    const std::array<TextEditInput*, 3> fields{&m_label, &m_message, &m_note};
    for (size_t i{0}; i < fields.size(); ++i) {
        auto* field = fields[i];
        connect(field, &TextEditInput::changed, this, [this, field, i] {
            if (i != requestedit::Note) m_sharing_input->store(false);
            if (!m_projecting) edit(i, {field->text()});
        });
        connect(field, &TextEditInput::rejected, this, [this, field, i] {
            if (i != requestedit::Note) { bumpSharingEpoch(); m_sharing_input->store(false); }
            m_text_invalid[i] = m_text_invalid[i] || field->available();
            reject(QStringLiteral("edit"), {field->available() ? TextEditError::Invalid : TextEditError::Changed,
                field->available() ? tr("Correct the rejected text before saving.") : tr("This request field is read only.")});
        });
    }
    connect(&m_amount, &BitcoinAmount::valueEdited, this, [this] {
        if (!available()) return;
        bumpSharingEpoch(); m_amount_edit_intent = true; m_sharing_input->store(false);
    });
    connect(&m_amount, &BitcoinAmount::inputChanged, this, [this] {
        if (!std::exchange(m_amount_edit_intent, false) || !available()) return;
        m_invalid_input = !m_amount.inputAcceptable();
        edit(requestedit::Amount, {m_invalid_input ? m_amount.inputText() : QString{}, m_amount.satoshi(), false, !m_invalid_input});
    });
    refresh();
}

PaymentRequestEditorModel::~PaymentRequestEditorModel()
{
    m_sharing_epoch->store(CLOSED_EPOCH);
    m_sharing_input->store(false);
    m_stopped = true;
    m_editor.dispose();
}

void PaymentRequestEditorModel::bumpSharingEpoch()
{
    const auto current = m_sharing_epoch->load();
    if (current != CLOSED_EPOCH) m_sharing_epoch->store(current + 1);
}

void PaymentRequestEditorModel::updateSharingInput()
{
    m_sharing_input->store(available() && !publicDirty() && !busy() && valid() && m_source.id > 0 && !m_source.used);
}

bool PaymentRequestEditorModel::publicConflict() const
{
    if (!m_source.used || m_id == 0) return false;
    for (const auto field : {requestedit::Label, requestedit::Message, requestedit::Amount}) {
        if (m_editor.draft()[field] != m_source.values[field]) return true;
    }
    return false;
}

bool PaymentRequestEditorModel::admissible() const
{
    return m_initialized && m_source.loaded && !m_source.closed && m_source.error == walletrequests::Error::None &&
        (m_id > 0 ? m_source.exists : m_source.reservation && !m_source.reservation->revoked->load() && !m_source.used) &&
        !m_source.address.isEmpty() && !publicConflict() && ValidValues(m_editor.draft());
}

bool PaymentRequestEditorModel::reject(const QString& command, TextEditError failure)
{
    m_immediate_error = failure;
    updateSharingInput();
    const QPointer<PaymentRequestEditorModel> guard{this};
    Q_EMIT changed();
    if (guard) Q_EMIT commandRejected(command, failure);
    return false;
}

void PaymentRequestEditorModel::edit(size_t field, requestedit::Value value)
{
    if (m_stopped || field >= 4) return;
    if (field != requestedit::Note) { bumpSharingEpoch(); m_sharing_input->store(false); }
    if (field < m_text_invalid.size()) m_text_invalid[field] = value.text.size() > 16'384;
    if (!m_initialized) {
        m_loading_inputs[field] = std::move(value);
        m_immediate_error = {};
        updateSharingInput();
        Q_EMIT changed();
        return;
    }
    m_immediate_error = {};
    m_editor.edit(field, std::move(value));
    if (publicConflict()) {
        m_error = {TextEditError::Changed, tr("This address was used. Resolve the public payment edits before saving.")};
    } else if (!m_read_error) {
        m_error = ValidValues(m_editor.draft())
            ? TextEditError{}
            : TextEditError{TextEditError::Invalid, tr("Correct the request fields before saving.")};
    }
    syncUi(/*project_fields=*/false);
}

void PaymentRequestEditorModel::syncUi(bool project_fields, bool reset_amount)
{
    m_sharing_input->store(false);
    const QPointer<PaymentRequestEditorModel> guard{this};
    if (m_editor.hasClosePrompt()) {
        const auto prompt_id = QString::number(m_editor.closePromptId());
        if (!m_prompt || m_prompt->id() != prompt_id) {
            if (m_prompt) m_prompt->deleteLater();
            m_prompt = new TextEditClosePrompt(prompt_id, this);
            connect(m_prompt, &TextEditClosePrompt::answered, this, &PaymentRequestEditorModel::answerClose);
        }
    } else if (m_prompt) {
        m_prompt->deleteLater();
        m_prompt = nullptr;
    }
    m_projecting = true;
    m_label.setAvailable(available() && publicFieldsEditable()); if (!guard) return;
    m_message.setAvailable(available() && publicFieldsEditable()); if (!guard) return;
    m_note.setAvailable(available()); if (!guard) return;
    if (project_fields) {
        const std::array<TextEditInput*, 3> fields{&m_label, &m_message, &m_note};
        for (size_t i{0}; i < fields.size(); ++i) {
            if (m_initialized || !m_loading_inputs[i]) {
                fields[i]->project(m_editor.draft()[i].text);
                if (!guard) return;
            }
        }
        if (m_initialized || !m_loading_inputs[requestedit::Amount]) {
            const auto& amount = m_editor.draft()[requestedit::Amount];
            if (amount.acceptable && (reset_amount || m_amount.satoshi() != amount.amount)) {
                m_amount.setSatoshi(amount.amount, BitcoinAmount::Origin::Model);
                if (!guard) return;
            }
        }
    }
    m_projecting = false;
    m_payments.setSource(requestId(), address(), historicallyUsed(), available()); if (!guard) return;
    updateSharingInput();
    Q_EMIT changed(); if (!guard) return;
    if (!m_closed_notified && phase() == Closed) {
        m_closed_notified = true;
        m_sharing_epoch->store(CLOSED_EPOCH);
        m_sharing_input->store(false);
        Q_EMIT closed(m_editor_id);
    }
}

void PaymentRequestEditorModel::refresh()
{
    if (m_stopped || busy() || m_editor.phase() == persistentedit::Phase::Closed || m_read_id == UINT64_MAX) return;
    if (m_reading) { m_read_again = true; return; }
    m_reading = true;
    m_read_again = false;
    const auto prompt_id = ++m_read_id;
    const QPointer<PaymentRequestEditorModel> observer{this};
    const auto post = m_post;
    bool accepted{false};
    try {
        accepted = m_callbacks.read && bool(m_callbacks.read(m_id, m_view, [observer, post, prompt_id](requestedit::Source value) mutable {
            post([observer, prompt_id, value = std::move(value)]() mutable {
                if (observer) observer->readDone(prompt_id, std::move(value));
            });
        }));
    } catch (...) {}
    if (!observer) return;
    if (!accepted && m_reading) {
        m_reading = false;
        m_source.current = false;
        m_read_error = true;
        m_error = {TextEditError::Refused, tr("The request could not be read. Try again.")};
        syncUi(/*project_fields=*/false);
    }
}

void PaymentRequestEditorModel::readDone(uint64_t prompt_id, requestedit::Source value)
{
    if (prompt_id != m_read_id) return;
    m_reading = false;
    const bool again = std::exchange(m_read_again, false);
    if (m_stopped) return;
    if (value.closed) {
        m_source.closed = true;
        m_error = {TextEditError::Closed, tr("This wallet opening has closed.")};
        dispose();
        return;
    }
    if (!value.loaded || !value.current || value.error != walletrequests::Error::None || (m_id > 0 && !value.exists)) {
        m_source.current = false;
        m_read_error = true;
        m_error = value.error != walletrequests::Error::None ? Failure(value.error) :
            TextEditError{TextEditError::Changed, m_id > 0 && value.loaded && !value.exists ? tr("This request no longer exists.") : tr("The payment request is being checked.")};
        if (value.error == walletrequests::Error::Invalid || value.error == walletrequests::Error::Missing || value.error == walletrequests::Error::Closed ||
            (m_id > 0 && value.loaded && value.current && !value.exists)) {
            m_editor.dispose();
            syncUi(/*project_fields=*/false);
            return;
        }
        const QPointer<PaymentRequestEditorModel> guard{this};
        syncUi(/*project_fields=*/false);
        if (guard && again) refresh();
        return;
    }
    m_source = std::move(value);
    if (std::exchange(m_read_error, false)) {
        m_error = m_result.present && m_result.requestSaved ? Failure(m_result.error, true) : TextEditError{};
    }
    if (m_observation_revision == UINT64_MAX) {
        reject(QStringLiteral("refresh"), {TextEditError::Refused, tr("This editor has reached its revision limit.")});
        return;
    }
    m_editor.observe(m_source.values, ++m_observation_revision);
    if (!m_initialized) {
        m_initialized = true;
        if (m_initial) {
            for (size_t i{0}; i < 4; ++i) m_editor.edit(i, (*m_initial)[i]);
            m_initial.reset();
        }
        if (m_id == 0) {
            auto intent = m_editor.draft()[requestedit::Mutation];
            intent.intent = true;
            m_editor.edit(requestedit::Mutation, intent);
        }
        auto pending = std::exchange(m_loading_inputs, {});
        for (size_t field{0}; field < pending.size(); ++field) {
            if (pending[field]) m_editor.edit(field, std::move(*pending[field]));
        }
    }
    if (publicConflict()) {
        m_error = {TextEditError::Changed, tr("This address was used. Discard changes to the public payment details; the private note can still be saved.")};
    } else if ((m_error.code == TextEditError::Changed || m_error.code == TextEditError::Refused) &&
        !(m_result.present && m_result.requestSaved && m_result.error != walletrequests::Error::None)) {
        m_error = {};
    }
    const QPointer<PaymentRequestEditorModel> guard{this};
    syncUi(/*project_fields=*/true);
    if (guard && again) refresh();
}

PaymentRequestEditorModel::Phase PaymentRequestEditorModel::phase() const
{
    if (m_stopped) return Closed;
    if (m_editor.phase() == persistentedit::Phase::Editing && m_source.used && m_source.id > 0) {
        for (const auto field : {requestedit::Label, requestedit::Message, requestedit::Amount}) {
            if (m_editor.draft()[field] != m_source.values[field]) return Conflict;
        }
    }
    return static_cast<Phase>(m_editor.phase());
}

bool PaymentRequestEditorModel::dirty() const
{
    if (m_invalid_input || std::any_of(m_text_invalid.begin(), m_text_invalid.end(), [](bool invalid) { return invalid; })) return true;
    if (!m_initialized) {
        return std::any_of(m_loading_inputs.begin(), m_loading_inputs.end(), [](const auto& item) { return item.has_value(); });
    }
    if (m_source.id > 0) return m_editor.dirty();
    for (size_t field{0}; field < 4; ++field) {
        if (m_editor.dirtyFields()[field]) return true;
    }
    return false;
}

bool PaymentRequestEditorModel::publicDirty() const
{
    constexpr std::array public_fields{requestedit::Label, requestedit::Message, requestedit::Amount};
    if (m_invalid_input || m_text_invalid[requestedit::Label] || m_text_invalid[requestedit::Message]) return true;
    if (!m_initialized) {
        return std::any_of(public_fields.begin(), public_fields.end(), [&](auto field) { return m_loading_inputs[field].has_value(); });
    }
    const auto& fields = m_editor.dirtyFields();
    return std::any_of(public_fields.begin(), public_fields.end(), [&](auto field) { return fields[field]; });
}

bool PaymentRequestEditorModel::valid() const
{
    if (!m_source.current || !admissible()) return false;
    return !m_invalid_input && std::none_of(m_text_invalid.begin(), m_text_invalid.end(), [](bool invalid) { return invalid; }) && m_amount.inputAcceptable();
}

bool PaymentRequestEditorModel::busy() const
{
    return !m_stopped && m_editor.busy();
}

bool PaymentRequestEditorModel::canSave() const
{
    return available() && !busy() && valid() && m_editor.canSave();
}

bool PaymentRequestEditorModel::canSaveFromClosePrompt() const
{
    return available() && !busy() && valid() && m_editor.canSaveFromClosePrompt();
}

bool PaymentRequestEditorModel::canDiscard() const
{
    return available() && !busy() && dirty() && m_editor.canDiscard();
}

bool PaymentRequestEditorModel::publicFieldsEditable() const
{
    return available() && m_initialized && !m_source.used;
}

TextEditError PaymentRequestEditorModel::error() const
{
    if (m_stopped) return {TextEditError::Closed, tr("This editor is closed.")};
    if (m_invalid_input || std::any_of(m_text_invalid.begin(), m_text_invalid.end(), [](bool invalid) { return invalid; })) {
        return {TextEditError::Invalid, tr("Correct the rejected request input before saving.")};
    }
    return m_immediate_error.code != TextEditError::None ? m_immediate_error : m_error;
}

QList<TextEditConflict> PaymentRequestEditorModel::conflicts() const
{
    QList<TextEditConflict> result;
    if (!m_initialized) return result;
    for (size_t i{0}; i < 4; ++i) {
        const bool frozen = m_source.used && m_source.id > 0 && i != requestedit::Note && m_editor.draft()[i] != m_source.values[i];
        if (m_editor.conflicts()[i] || frozen) {
            result.push_back({QString::fromLatin1(FIELD_IDS[i]), FieldText(m_editor.base()[i], i)});
        }
    }
    return result;
}

void PaymentRequestEditorModel::save() { saveCommand(); }

void PaymentRequestEditorModel::saveCommand(std::optional<uint64_t> close_id)
{
    if (busy() || !available() || !valid()) {
        reject(QStringLiteral("save"), {TextEditError::Refused, tr("This request cannot be saved until its fields are complete and checked.")});
        return;
    }
    const QPointer<PaymentRequestEditorModel> guard{this};
    Writer writer;
    try { if (m_callbacks.beginWrite) writer = m_callbacks.beginWrite(); } catch (...) {}
    if (!guard) return;
    if (!writer) {
        m_editor.refuseSave();
        reject(QStringLiteral("save"), {TextEditError::Refused, tr("Saving could not start. Try again.")});
        return;
    }
    if (close_id && !m_editor.answerClose(*close_id, persistentedit::CloseChoice::Save)) {
        reject(QStringLiteral("save"), {TextEditError::Changed, tr("The close question changed. Review the current request.")});
        return;
    }
    const auto attempt = m_editor.check();
    if (!attempt) {
        reject(QStringLiteral("save"), {TextEditError::Refused, tr("Resolve the current conflict or pending operation before saving.")});
        return;
    }
    if (!m_editor.validated(attempt->attempt_id, ValidValues(attempt->values))) {
        reject(QStringLiteral("save"), {TextEditError::Invalid, tr("Correct the request fields before saving.")});
        return;
    }
    const requestedit::EditRequest intent{*m_editor.active(), m_source, /*erase=*/false};
    if (m_read_id != UINT64_MAX) ++m_read_id;
    m_reading = false;
    m_immediate_error = {};
    syncUi(/*project_fields=*/false);
    if (!guard) return;
    const auto post = m_post;
    const auto done = [guard, post, intent](requestedit::Write result) mutable {
        post([guard, intent, result = std::move(result)]() mutable {
            if (guard) guard->finishWrite(intent, std::move(result), false);
        });
    };
    try {
        if (writer(intent, std::move(done))) return;
        walletrequests::Result result; result.error = walletrequests::Error::Rejected;
        finishWrite(intent, {std::move(result), {}}, false);
    } catch (...) {
        walletrequests::Result result; result.error = walletrequests::Error::Uncertain;
        finishWrite(intent, {std::move(result), {}}, false);
    }
}

void PaymentRequestEditorModel::finishWrite(const requestedit::EditRequest& intent, requestedit::Write outcome, bool recheck_state)
{
    if (m_stopped) m_editor.dispose();
    if (outcome.actual.error == walletrequests::Error::None && !outcome.actual.request_saved && !outcome.actual.erased) {
        outcome.actual.error = walletrequests::Error::Uncertain;
    }
    const auto& actual = outcome.actual;
    const bool persisted_ok = actual.request_saved || actual.erased;
    const auto kind = actual.error == walletrequests::Error::Uncertain ? persistentedit::Outcome::Unknown :
        actual.error == walletrequests::Error::None ? persistentedit::Outcome::Saved :
        persisted_ok || actual.label_saved ? persistentedit::Outcome::Partial :
        actual.error == walletrequests::Error::Rejected ? persistentedit::Outcome::Rejected : persistentedit::Outcome::Failed;
    requestedit::Editor::SaveResult save_result{intent.edit, kind, {}, intent.edit.values, {}};
    if (persisted_ok) {
        save_result.persisted.set();
        if (actual.record) save_result.values = requestedit::PrepareSource(actual.record, m_view).values;
        save_result.values[requestedit::Mutation].intent = false;
    }
    if (outcome.current && m_observation_revision != UINT64_MAX) {
        save_result.observed = requestedit::Editor::ReadState{outcome.current->values, ++m_observation_revision, intent.edit.attempt_id};
    }
    const bool resolving = recheck_state || (m_editor.phase() == persistentedit::Phase::Uncertain && m_editor.active() && m_editor.active()->attempt_id == intent.edit.attempt_id);
    if (!(resolving ? m_editor.rechecked(save_result) : m_editor.finished(save_result))) return;
    m_error = Failure(actual.error, actual.request_saved);
    m_immediate_error = {};
    m_read_error = false;
    m_result = {true, kind != persistentedit::Outcome::Unknown, actual.request_saved, actual.erased, actual.label_saved,
        QString::fromStdString(intent.edit.identity.editor) + "/" + QString::number(intent.edit.attempt_id),
        QString::fromStdString(intent.edit.identity.editor),
        actual.id > 0 ? QString::number(actual.id) : intent.source.id > 0 ? QString::number(intent.source.id) : QString{},
        ErrorText(actual.error, actual.request_saved), actual.error};
    if (actual.request_saved && actual.id > 0) {
        m_id = actual.id;
        if (actual.record) {
            auto updated = requestedit::PrepareSource(actual.record, m_view);
            updated.current_label = actual.current_label
                ? actual.current_label
                : (actual.label_saved ? std::make_optional(updated.values[requestedit::Note].text) : m_source.current_label);
            updated.permission = m_source.permission;
            m_source = std::move(updated);
        }
    }
    if (actual.erased) m_editor.dispose();
    const QPointer<PaymentRequestEditorModel> guard{this};
    const auto snapshot_result = m_result;
    m_payments.setSource(requestId(), address(), historicallyUsed(), available()); if (!guard) return;
    updateSharingInput();
    Q_EMIT persisted(snapshot_result); if (!guard) return;
    syncUi(/*project_fields=*/true);
    if (guard && !m_stopped && available() && !actual.erased) refresh();
}

void PaymentRequestEditorModel::discard()
{
    if (!canDiscard()) {
        reject(QStringLiteral("discard"), {TextEditError::Refused, tr("This editor cannot discard its current state.")});
        return;
    }
    bumpSharingEpoch();
    m_sharing_input->store(false);
    const bool had_question = m_editor.hasClosePrompt();
    const auto question = m_editor.closePromptId();
    m_invalid_input = false;
    m_text_invalid.fill(false);
    m_immediate_error = {};
    if (!m_editor.discard()) {
        reject(QStringLiteral("discard"), {TextEditError::Refused, tr("Your changes could not be discarded.")});
        return;
    }
    m_loading_inputs = {};
    m_error = {};
    if (m_id == 0) {
        auto value = m_editor.draft()[requestedit::Mutation];
        value.intent = true;
        m_editor.edit(requestedit::Mutation, value);
    }
    const QPointer<PaymentRequestEditorModel> guard{this};
    syncUi(/*project_fields=*/true, /*reset_amount=*/true);
    if (guard && had_question) Q_EMIT keptEditing(m_editor_id, QString::number(question));
}

void PaymentRequestEditorModel::requestClose()
{
    if (phase() == Closed) return;
    if (busy()) {
        reject(QStringLiteral("requestClose"), {TextEditError::Refused, tr("The save is still in progress.")});
        return;
    }
    bumpSharingEpoch();
    m_sharing_input->store(false);
    bool fields_dirty{false};
    for (size_t field{0}; field < 4; ++field) fields_dirty = fields_dirty || m_editor.dirtyFields()[field];
    if (m_id == 0 && !fields_dirty && ValidValues(m_editor.draft())) {
        auto marker = m_editor.draft()[requestedit::Mutation];
        marker.intent = false;
        m_editor.edit(requestedit::Mutation, marker);
    }
    m_editor.requestClose();
    syncUi(/*project_fields=*/false);
}

void PaymentRequestEditorModel::answerClose(const QString& prompt_id, TextEditClosePrompt::Choice choice)
{
    bool okay{false};
    const auto number = prompt_id.toULongLong(&okay);
    if (!okay || choice < TextEditClosePrompt::Save || choice > TextEditClosePrompt::KeepEditing) return;
    if (choice == TextEditClosePrompt::Save) { saveCommand(number); return; }
    if (busy()) {
        reject(QStringLiteral("answerClose"), {TextEditError::Refused, tr("The save is still in progress.")});
        return;
    }
    if (!m_editor.answerClose(number, static_cast<persistentedit::CloseChoice>(choice))) {
        reject(QStringLiteral("answerClose"), {TextEditError::Changed, tr("The close question changed. Review the current request.")});
        return;
    }
    const QPointer<PaymentRequestEditorModel> guard{this};
    syncUi(/*project_fields=*/choice == TextEditClosePrompt::Discard, /*reset_amount=*/choice == TextEditClosePrompt::Discard);
    if (guard && choice == TextEditClosePrompt::KeepEditing) Q_EMIT keptEditing(m_editor_id, QString::number(number));
}

void PaymentRequestEditorModel::resolveConflict(const QString& field, TextEditorModel::ConflictChoice choice)
{
    if (choice < TextEditorModel::KeepEdit || choice > TextEditorModel::UseCurrent || busy()) return;
    for (size_t i{0}; i < FIELD_IDS.size(); ++i) {
        if (field != QString::fromLatin1(FIELD_IDS[i])) continue;
        if (m_source.used && i != requestedit::Note && m_editor.draft()[i] != m_source.values[i]) {
            if (choice == TextEditorModel::KeepEdit) {
                reject(QStringLiteral("resolveConflict"), {TextEditError::Changed, tr("Public payment details are immutable after use.")});
                return;
            }
            if (i < m_text_invalid.size()) m_text_invalid[i] = false;
            if (i == requestedit::Amount) m_invalid_input = false;
            m_editor.edit(i, m_source.values[i]);
            m_error = {};
            m_immediate_error = {};
            syncUi(/*project_fields=*/true, /*reset_amount=*/i == requestedit::Amount);
            return;
        }
        if (choice == TextEditorModel::UseCurrent) {
            if (i < m_text_invalid.size()) m_text_invalid[i] = false;
            if (i == requestedit::Amount) m_invalid_input = false;
        }
        m_editor.resolve(i, choice == TextEditorModel::KeepEdit);
        m_error = {};
        m_immediate_error = {};
        syncUi(/*project_fields=*/true, /*reset_amount=*/i == requestedit::Amount && choice == TextEditorModel::UseCurrent);
        return;
    }
    reject(QStringLiteral("resolveConflict"), {TextEditError::Invalid, tr("This request field is unknown.")});
}

void PaymentRequestEditorModel::reservationChanged()
{
    if (m_source.id > 0 || m_stopped) return;
    m_sharing_input->store(false);
    Q_EMIT changed();
}

void PaymentRequestEditorModel::recheck()
{
    if (m_stopped || m_editor.phase() != persistentedit::Phase::Uncertain || !m_editor.active()) return;
    const requestedit::EditRequest intent{*m_editor.active(), m_source, /*erase=*/false};
    const QPointer<PaymentRequestEditorModel> guard{this};
    const auto post = m_post;
    bool accepted{false};
    try {
        accepted = m_callbacks.query && bool(m_callbacks.query(intent, [guard, post, intent](requestedit::Write value) mutable {
            value.current.reset();
            post([guard, intent, value = std::move(value)]() mutable {
                if (guard) guard->finishWrite(intent, std::move(value), true);
            });
        }));
    } catch (...) {}
    if (!guard) return;
    if (!accepted) {
        m_error = {TextEditError::Unknown, tr("The save may not have finished. It will not be repeated.")};
        syncUi(/*project_fields=*/false);
    }
}

void PaymentRequestEditorModel::dispose()
{
    if (std::exchange(m_stopped, true)) return;
    m_sharing_epoch->store(CLOSED_EPOCH);
    m_sharing_input->store(false);
    m_loading_inputs = {};
    m_initial.reset();
    m_editor.dispose();
    const QPointer<PaymentRequestEditorModel> guard{this};
    m_payments.setSource(requestId(), address(), historicallyUsed(), false); if (!guard) return;
    m_label.setAvailable(false); if (!guard) return;
    m_message.setAvailable(false); if (!guard) return;
    m_note.setAvailable(false); if (!guard) return;
    if (m_prompt) { m_prompt->deleteLater(); m_prompt = nullptr; }
    Q_EMIT changed();
    if (guard && !m_closed_notified) {
        m_closed_notified = true;
        Q_EMIT closed(m_editor_id);
    }
}
