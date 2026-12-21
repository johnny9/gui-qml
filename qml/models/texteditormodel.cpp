// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#include <qml/models/texteditormodel.h>
#include <qml/guithread.h>

#include <QPointer>
#include <QUuid>

#include <limits>
#include <utility>

void TextEditInput::edit(const QString& value)
{
    if (!m_available) { Q_EMIT rejected(); return; }
    if (value.size() > 32768) {
        const QPointer<TextEditInput> guard{this};
        Q_EMIT rejected(); if (guard) Q_EMIT changed(); return;
    }
    if (value == m_text) { Q_EMIT edited(value); return; }
    m_text = value;
    const QPointer<TextEditInput> guard{this};
    Q_EMIT changed();
    if (guard) Q_EMIT edited(value);
}

void TextEditInput::project(const QString& value)
{
    if (m_text == value) return;
    m_text = value; Q_EMIT changed();
}

TextEditorModel::TextEditorModel(QString entity, Callbacks callbacks, QObject* parent)
    : QObject(parent),
      m_editor_id(QUuid::createUuid().toString(QUuid::WithoutBraces)),
      m_target_id(std::move(entity)),
      m_callbacks(std::move(callbacks)),
      m_post(guithread::ReliablePost(m_callbacks.post)),
      m_editor({m_editor_id.toStdString(), m_target_id.toStdString()})
{
    connect(&m_text, &TextEditInput::edited, this, [this](const QString& value) {
        if (m_stopped || m_input_sequence == UINT64_MAX) return;
        m_input_invalid = false;
        m_immediate_error = {};
        ++m_input_sequence;
        applyEdit(value);
    });
    connect(&m_text, &TextEditInput::rejected, this, [this] {
        m_input_invalid = true;
        m_immediate_error = {available() ? TextEditError::Invalid : TextEditError::Closed,
            available() ? tr("This text is too long.") : tr("This editor is closed.")};
        emitRejected(QStringLiteral("edit"), m_immediate_error);
    });
    refresh();
}

TextEditorModel::~TextEditorModel()
{
    m_stopped = true;
    m_editor.dispose();
}

bool TextEditorModel::evaluate() const
{
    try { return m_editor.draft()[0].size() <= 32768 && (!m_callbacks.validate || m_callbacks.validate(m_editor.draft()[0])); }
    catch (...) { return false; }
}

void TextEditorModel::applyEdit(QString value)
{
    if (m_editor.phase() == persistentedit::Phase::Loading) {
        m_pending_input = std::move(value);
        syncPromptAndFields(/*project_text=*/false);
        return;
    }
    if (m_editor.edit(0, std::move(value))) {
        m_error = {};
        m_error_from_save = false;
        m_validation_valid = evaluate();
        if (!m_validation_valid) m_error = {TextEditError::Invalid, tr("The text is too long or is not valid.")};
    }
    syncPromptAndFields(/*project_text=*/false);
}

void TextEditorModel::syncPromptAndFields(bool project_text)
{
    if (m_editor.hasClosePrompt()) {
        const auto prompt_id = closePromptId();
        if (!m_prompt || m_prompt->id() != prompt_id) {
            if (m_prompt) m_prompt->deleteLater();
            m_prompt = new TextEditClosePrompt(prompt_id, this);
            connect(m_prompt, &TextEditClosePrompt::answered, this, [this](const QString& id, TextEditClosePrompt::Choice choice) {
                answerClose(id, static_cast<CloseChoice>(choice));
            });
        }
    } else if (m_prompt) {
        m_prompt->deleteLater();
        m_prompt = nullptr;
    }
    const QPointer<TextEditorModel> guard{this};
    m_text.setAvailable(available());
    if (!guard) return;
    if (project_text && !m_pending_input) {
        m_text.project(m_editor.draft()[0]);
        if (!guard) return;
    }
    Q_EMIT changed();
    if (!guard) return;
    if (!m_closed_notified && phase() == Closed) {
        m_closed_notified = true;
        Q_EMIT closed(m_editor_id);
    }
}

void TextEditorModel::emitRejected(const QString& command, TextEditError failure)
{
    if (m_rejection_sequence != UINT64_MAX) ++m_rejection_sequence;
    const QPointer<TextEditorModel> guard{this};
    Q_EMIT changed();
    if (guard) Q_EMIT commandRejected(command, failure);
}

TextEditorModel::Phase TextEditorModel::phase() const
{
    return static_cast<Phase>(m_editor.phase());
}

bool TextEditorModel::dirty() const
{
    return m_editor.dirty() || m_pending_input.has_value();
}

bool TextEditorModel::valid() const
{
    return !m_input_invalid && !m_reading && m_validation_valid;
}

bool TextEditorModel::busy() const
{
    return m_editor.busy();
}

bool TextEditorModel::canSave() const
{
    return !m_stopped && valid() && m_editor.canSave();
}

bool TextEditorModel::canDiscard() const
{
    return !m_stopped && m_editor.canDiscard();
}

TextEditError TextEditorModel::error() const
{
    if (m_stopped) return {TextEditError::Closed, tr("This editor is closed.")};
    return m_immediate_error.code != TextEditError::None ? m_immediate_error : m_error;
}

QList<TextEditConflict> TextEditorModel::conflicts() const
{
    return conflict() ? QList<TextEditConflict>{{QStringLiteral("text"), committedText()}} : QList<TextEditConflict>{};
}

QString TextEditorModel::closePromptId() const
{
    return QString::number(m_editor.closePromptId());
}

bool TextEditorModel::refuseBusy(const QString& command)
{
    if (!available() || !busy()) return false;
    Q_EMIT commandRejected(m_editor_id + "/" + command + "/" + QUuid::createUuid().toString(QUuid::WithoutBraces),
        (TextEditError{TextEditError::Refused, tr("The save is still in progress.")}));
    return true;
}

void TextEditorModel::setResult(const Editor::Attempt& attempt, persistentedit::Outcome outcome,
                                bool persisted, const QString& value, const TextEditError& failure)
{
    m_result.editorId = QString::fromStdString(attempt.identity.editor);
    m_result.operationId = m_result.editorId + "/" + QString::number(attempt.attempt_id);
    m_result.present = true;
    m_result.persisted = persisted;
    m_result.outcomeKnown = outcome != persistentedit::Outcome::Unknown;
    m_result.outcome = static_cast<TextEditSaveResult::Outcome>(outcome);
    m_result.value = persisted ? value : QString{};
    m_result.error = failure;
}

void TextEditorModel::refresh()
{
    if (!available() || m_reading || m_editor.phase() == persistentedit::Phase::Saving
        || m_editor.phase() == persistentedit::Phase::Closed || m_editor.phase() == persistentedit::Phase::Closing
        || m_read_id == UINT64_MAX) return;
    m_reading = true;
    const auto prompt_id = ++m_read_id;
    const QPointer<TextEditorModel> observer{this};
    const auto post = m_post;
    const auto done = [observer, post, prompt_id](Read value) mutable {
        post([observer, prompt_id, value = std::move(value)]() mutable {
            if (observer) observer->finishRead(prompt_id, std::move(value));
        });
    };
    bool started{false};
    try { started = m_callbacks.read && bool(m_callbacks.read(std::move(done))); } catch (...) {}
    if (!observer) return;
    if (!started && m_reading) {
        m_reading = false;
        if (!m_error_from_save) m_error = {TextEditError::Refused, tr("The current value could not be read. Try again.")};
        const auto failure = m_error;
        const QPointer<TextEditorModel> guard{this};
        syncPromptAndFields();
        if (guard) Q_EMIT commandRejected(QStringLiteral("refresh"), failure);
    }
}

void TextEditorModel::finishRead(uint64_t prompt_id, Read value)
{
    if (m_stopped || prompt_id != m_read_id) return;
    m_reading = false;
    if (value.error.code == TextEditError::None && value.value.size() <= 32768 && m_observation_revision != UINT64_MAX) {
        if (m_editor.phase() == persistentedit::Phase::Loading || value.value != m_editor.base()[0]) {
            m_editor.observe({std::move(value.value)}, ++m_observation_revision);
        }
        m_validation_valid = evaluate();
        if (!m_error_from_save && m_editor.phase() != persistentedit::Phase::Uncertain) {
            m_error = m_validation_valid ? TextEditError{} : TextEditError{TextEditError::Invalid, tr("The text is too long or is not valid.")};
        }
        auto queued = std::exchange(m_pending_input, {});
        auto pending_save = std::exchange(m_pending_save, {});
        m_read_failed = false;
        if (pending_save) {
            const auto saved_value = pending_save->value;
            m_editor.edit(0, saved_value);
            m_error = {}; m_error_from_save = false; m_validation_valid = evaluate();
            const QPointer<TextEditorModel> guard{this};
            startSave(std::move(pending_save->writer), {});
            if (guard && queued && *queued != saved_value) {
                m_editor.edit(0, std::move(*queued));
                m_validation_valid = evaluate();
                syncPromptAndFields(/*project_text=*/false);
            }
            return;
        }
        if (queued) {
            m_editor.edit(0, std::move(*queued));
            m_error = {}; m_error_from_save = false; m_validation_valid = evaluate();
            if (!m_validation_valid) m_error = {TextEditError::Invalid, tr("The text is too long or is not valid.")};
        }
        if (std::exchange(m_close_after_load, false)) m_editor.requestClose();
    } else {
        m_read_failed = true;
        m_close_after_load = false;
        m_pending_save.reset();
        if (!m_error_from_save) {
            m_error = value.error.code == TextEditError::None
                ? TextEditError{TextEditError::Invalid, tr("The saved text is too long to edit here.")}
                : value.error;
        }
    }
    syncPromptAndFields();
}

void TextEditorModel::save() { saveCommand(); }

void TextEditorModel::saveCommand(std::optional<uint64_t> close_id)
{
    if (refuseBusy(QStringLiteral("save"))) return;
    const QPointer<TextEditorModel> observer{this};
    if (!available() || m_input_invalid) {
        m_immediate_error = {!available() ? TextEditError::Closed : TextEditError::Invalid,
            !available() ? tr("This editor is closed.") : tr("Correct the rejected text before saving.")};
        emitRejected(QStringLiteral("save"), m_immediate_error);
        return;
    }
    Writer writer;
    try { writer = m_callbacks.beginWrite ? m_callbacks.beginWrite() : m_callbacks.write; } catch (...) {}
    if (!observer) return;
    if (!writer) {
        m_editor.refuseSave();
        m_immediate_error = {TextEditError::Refused, tr("Saving could not start. Try again.")};
        emitRejected(QStringLiteral("save"), m_immediate_error);
        return;
    }
    m_immediate_error = {};
    if (m_editor.phase() == persistentedit::Phase::Loading && m_pending_input) {
        m_pending_save = PendingSave{*m_pending_input, std::move(writer)};
        syncPromptAndFields(/*project_text=*/false);
        return;
    }
    startSave(std::move(writer), close_id);
}

void TextEditorModel::startSave(Writer writer, std::optional<uint64_t> close_id)
{
    if (close_id && !m_editor.answerClose(*close_id, persistentedit::CloseChoice::Save)) {
        emitRejected(QStringLiteral("save"), {TextEditError::Changed, tr("The close question changed. Review the current edit before answering.")});
        return;
    }
    const auto attempt = m_editor.check();
    if (!attempt) {
        TextEditError failure;
        if (m_editor.conflicts().any()) {
            m_error = {TextEditError::Changed, tr("Resolve the changed value before saving.")};
            failure = m_error;
        } else if (m_editor.busy() || m_editor.phase() == persistentedit::Phase::Uncertain) {
            failure = {TextEditError::Refused, tr("The save is still in progress. It will not be repeated.")};
        } else {
            failure = {TextEditError::Refused, tr("Saving could not start. Try again.")};
        }
        syncPromptAndFields();
        if (failure.code != TextEditError::None) emitRejected(QStringLiteral("save"), failure);
        return;
    }
    const bool checked = evaluate();
    m_validation_valid = checked;
    if (!m_editor.validated(attempt->attempt_id, checked)) {
        m_error = {TextEditError::Invalid, tr("The text is too long or is not valid.")};
        setResult(*attempt, persistentedit::Outcome::Rejected, false, {}, m_error);
        syncPromptAndFields();
        emitRejected(QStringLiteral("save"), m_error);
        return;
    }
    const auto accepted = *m_editor.active();
    if (m_read_id != UINT64_MAX) ++m_read_id;
    m_reading = false;
    const QPointer<TextEditorModel> observer{this};
    syncPromptAndFields();
    if (!observer) return;
    const auto post = m_post;
    const auto done = [observer, post, accepted](Write value) mutable {
        post([observer, accepted, value = std::move(value)]() mutable {
            if (observer) observer->finishWrite(accepted, std::move(value), false);
        });
    };
    try {
        if (writer && writer(accepted, std::move(done))) return;
        Write rejected;
        rejected.outcome = persistentedit::Outcome::Rejected;
        rejected.error = {TextEditError::Refused, tr("Saving could not start. Try again.")};
        finishWrite(accepted, std::move(rejected), false);
    } catch (...) {
        Write uncertain;
        uncertain.outcome = persistentedit::Outcome::Unknown;
        uncertain.error = {TextEditError::Unknown, tr("The save may not have finished. It will not be repeated.")};
        finishWrite(accepted, std::move(uncertain), false);
    }
}

void TextEditorModel::finishWrite(const Editor::Attempt& attempt, Write value, bool recheck_state)
{
    if (m_stopped && m_editor.phase() != persistentedit::Phase::Closed && m_editor.phase() != persistentedit::Phase::Closing) {
        m_editor.dispose();
    }
    Editor::SaveResult save_result{attempt, value.outcome, {}, {value.value}, {}};
    save_result.persisted[0] = value.persisted;
    if (!recheck_state && value.current && value.current->error.code == TextEditError::None && m_observation_revision != UINT64_MAX) {
        save_result.observed = Editor::ReadState{{value.current->value}, ++m_observation_revision, attempt.attempt_id};
    }
    if (!(recheck_state ? m_editor.rechecked(save_result) : m_editor.finished(save_result))) return;
    m_validation_valid = evaluate();
    m_error = value.error;
    m_error_from_save = m_error.code != TextEditError::None;
    setResult(attempt, value.outcome, value.persisted, value.value, value.error);
    const QPointer<TextEditorModel> guard{this};
    syncPromptAndFields();
    if (guard && available()) refresh();
}

void TextEditorModel::discard()
{
    if (refuseBusy(QStringLiteral("discard"))) return;
    if (!available()) return;
    m_input_invalid = false;
    m_immediate_error = {};
    m_pending_input.reset();
    m_pending_save.reset();
    m_close_after_load = false;
    if (m_editor.discard()) {
        m_error = {};
        m_error_from_save = false;
        m_validation_valid = evaluate();
    }
    syncPromptAndFields();
}

void TextEditorModel::requestClose()
{
    if (phase() == Closed || refuseBusy(QStringLiteral("requestClose"))) return;
    if (m_editor.phase() == persistentedit::Phase::Loading && m_pending_input && !m_read_failed) {
        m_close_after_load = true;
    } else {
        m_editor.requestClose();
    }
    syncPromptAndFields();
}

void TextEditorModel::answerClose(const QString& prompt_id, CloseChoice choice)
{
    bool okay{false};
    const auto number = prompt_id.toULongLong(&okay);
    if (!okay || choice < Save || choice > KeepEditing || refuseBusy(QStringLiteral("answerClose"))) return;
    if (choice == Save) { saveCommand(number); return; }
    if (!available()) return;
    if (m_editor.answerClose(number, static_cast<persistentedit::CloseChoice>(choice)) && choice == Discard) {
        m_error = {};
        m_error_from_save = false;
        m_validation_valid = evaluate();
    }
    syncPromptAndFields();
}

void TextEditorModel::resolveConflict(const QString& field, ConflictChoice choice)
{
    if (!available() || field != QStringLiteral("text") || (choice != KeepEdit && choice != UseCurrent)) return;
    if (m_editor.resolve(0, choice == KeepEdit)) {
        m_error = {};
        m_error_from_save = false;
        m_validation_valid = evaluate();
    }
    syncPromptAndFields();
}

void TextEditorModel::recheck()
{
    if (!available() || m_editor.phase() != persistentedit::Phase::Uncertain || !m_editor.active()) return;
    const auto attempt = *m_editor.active();
    const QPointer<TextEditorModel> observer{this};
    const auto post = m_post;
    bool started{false};
    try {
        started = m_callbacks.query && bool(m_callbacks.query(attempt, [observer, post, attempt](Write value) mutable {
            post([observer, attempt, value = std::move(value)]() mutable {
                if (observer) observer->finishWrite(attempt, std::move(value), true);
            });
        }));
    } catch (...) {}
    if (!observer) return;
    if (!started && m_editor.phase() == persistentedit::Phase::Uncertain) {
        m_error = {TextEditError::Unknown, tr("The save may not have finished. It will not be repeated.")};
        syncPromptAndFields();
    }
}

void TextEditorModel::dispose()
{
    if (std::exchange(m_stopped, true)) return;
    m_pending_save.reset();
    m_pending_input.reset();
    m_error = {TextEditError::Closed, tr("This editor is closed.")};
    m_editor.dispose();
    syncPromptAndFields(/*project_text=*/false);
}
