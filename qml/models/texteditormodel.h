// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#ifndef BITCOIN_QML_MODELS_TEXTEDITORMODEL_H
#define BITCOIN_QML_MODELS_TEXTEDITORMODEL_H
#include <qml/persistenteditor.h>
#include <qml/execution.h>
#include <qml/guithread.h>
#include <QObject>
#include <QString>
#include <functional>
#include <optional>

class TextEditInput final : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString text READ text NOTIFY changed)
    Q_PROPERTY(bool available READ available NOTIFY changed)
public:
    explicit TextEditInput(QObject* parent) : QObject(parent) {}
    QString text() const { return m_text; }
    Q_INVOKABLE void edit(const QString& value);
    void project(const QString& value);
    bool available() const { return m_available; }
    void setAvailable(bool value) { if (m_available != value) { m_available = value; Q_EMIT changed(); } }
Q_SIGNALS:
    void changed();
    void edited(const QString& value);
    void rejected();
private:
    QString m_text;
    bool m_available{true};
};

class TextEditError {
    Q_GADGET
    Q_PROPERTY(Code code MEMBER code)
    Q_PROPERTY(QString message MEMBER message)
public:
    enum Code { None, Invalid, Changed, Refused, Persistence, Unknown, Closed };
    Q_ENUM(Code)
    Code code{None};
    QString message;
    bool operator==(const TextEditError&) const = default;
};
Q_DECLARE_METATYPE(TextEditError)

class TextEditConflict {
    Q_GADGET
    Q_PROPERTY(QString fieldId MEMBER fieldId)
    Q_PROPERTY(QString committedText MEMBER committedText)
public:
    QString fieldId, committedText;
};
Q_DECLARE_METATYPE(TextEditConflict)

class TextEditSaveResult {
    Q_GADGET
    Q_PROPERTY(QString editorId MEMBER editorId)
    Q_PROPERTY(Outcome outcome MEMBER outcome)
    Q_PROPERTY(bool present MEMBER present)
    Q_PROPERTY(bool persisted MEMBER persisted)
    Q_PROPERTY(bool outcomeKnown MEMBER outcomeKnown)
    Q_PROPERTY(QString value MEMBER value)
    Q_PROPERTY(TextEditError error MEMBER error)
public:
    enum Outcome { Saved, Rejected, Failed, Unknown, Partial };
    Q_ENUM(Outcome)
    QString operationId, editorId;
    Outcome outcome{Unknown};
    bool present{false}, persisted{false}, outcomeKnown{false};
    QString value;
    TextEditError error;
};
Q_DECLARE_METATYPE(TextEditSaveResult)

class TextEditClosePrompt final : public QObject {
    Q_OBJECT
public:
    enum Choice { Save, Discard, KeepEditing };
    Q_ENUM(Choice)
    TextEditClosePrompt(QString prompt_id, QObject* parent) : QObject(parent), m_id(std::move(prompt_id)) {}
    QString id() const { return m_id; }
    Q_INVOKABLE void answer(Choice choice) { if (choice >= Save && choice <= KeepEditing) Q_EMIT answered(m_id, choice); }
Q_SIGNALS:
    void answered(const QString& prompt_id, Choice choice);
private:
    const QString m_id;
};

/** Bounded QML model for editing one persisted text value.
 * Local draft editing and validation run synchronously on the GUI thread;
 * store reads, writes, and outcome queries run asynchronously via Callbacks.
 */
class TextEditorModel : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString editorId READ editorId CONSTANT)
    Q_PROPERTY(Phase phase READ phase NOTIFY changed)
    Q_PROPERTY(bool available READ available NOTIFY changed)
    Q_PROPERTY(bool dirty READ dirty NOTIFY changed)
    Q_PROPERTY(bool hasLocalInput READ hasLocalInput NOTIFY changed)
    Q_PROPERTY(bool valid READ valid NOTIFY changed)
    Q_PROPERTY(bool busy READ busy NOTIFY changed)
    Q_PROPERTY(bool canSave READ canSave NOTIFY changed)
    Q_PROPERTY(bool canDiscard READ canDiscard NOTIFY changed)
    Q_PROPERTY(TextEditError error READ error NOTIFY changed)
    Q_PROPERTY(bool conflict READ conflict NOTIFY changed)
    Q_PROPERTY(QList<TextEditConflict> conflicts READ conflicts NOTIFY changed)
    Q_PROPERTY(QString committedText READ committedText NOTIFY changed)
    Q_PROPERTY(TextEditInput* text READ text CONSTANT)
    Q_PROPERTY(TextEditClosePrompt* closePrompt READ closePrompt NOTIFY changed)
    Q_PROPERTY(TextEditSaveResult saveResult READ saveResult NOTIFY changed)
public:
    enum Phase { Loading, Editing, Checking, Saving, Conflict, Uncertain, Closing, Closed };
    Q_ENUM(Phase)
    enum ConflictChoice { KeepEdit, UseCurrent };
    Q_ENUM(ConflictChoice)
    enum CloseChoice { Save, Discard, KeepEditing };
    Q_ENUM(CloseChoice)
    using Editor = persistentedit::Editor<QString, 1>;
    struct Read { QString value; TextEditError error; };
    struct Write {
        persistentedit::Outcome outcome{persistentedit::Outcome::Failed};
        bool persisted{false};
        QString value;
        std::optional<Read> current;
        TextEditError error;
    };
    using Writer = std::function<execution::SubmitResult(const Editor::Attempt&, std::function<void(Write)>)>;
    struct Callbacks {
        guithread::Post post;
        std::function<execution::SubmitResult(std::function<void(Read)>)> read;
        Writer write;
        std::function<Writer()> beginWrite;
        // Query only: never call the write callback again for an uncertain attempt.
        std::function<execution::SubmitResult(const Editor::Attempt&, std::function<void(Write)>)> query;
        std::function<bool(const QString&)> validate;
    };
    TextEditorModel(QString entity, Callbacks callbacks, QObject* parent = nullptr);
    ~TextEditorModel() override;
    QString editorId() const { return m_editor_id; }
    QString targetId() const { return m_target_id; }
    Phase phase() const;
    bool available() const { return !m_stopped && phase() != Closed && phase() != Closing; }
    bool dirty() const;
    bool hasLocalInput() const { return !m_stopped && m_input_sequence > 0; }
    bool valid() const;
    bool busy() const;
    bool canSave() const;
    bool canDiscard() const;
    TextEditError error() const;
    bool conflict() const { return m_editor.conflicts().any(); }
    QList<TextEditConflict> conflicts() const;
    QString committedText() const { return m_editor.base()[0]; }
    TextEditInput* text() { return &m_text; }
    TextEditClosePrompt* closePrompt() const { return m_prompt; }
    TextEditSaveResult saveResult() const { return m_result; }
    Q_INVOKABLE void save();
    Q_INVOKABLE void discard();
    Q_INVOKABLE void requestClose();
    Q_INVOKABLE void resolveConflict(const QString& field, ConflictChoice choice);
    Q_INVOKABLE void refresh();
    Q_INVOKABLE void recheck();
    void dispose();
Q_SIGNALS:
    void changed();
    void closed(const QString& editor_id);
    void commandRejected(const QString& command_id, const TextEditError& error);
private:
    struct PendingSave {
        QString value;
        Writer writer;
    };
    bool evaluate() const;
    void applyEdit(QString value);
    void finishRead(uint64_t prompt_id, Read value);
    void startSave(Writer writer, std::optional<uint64_t> close_id);
    void finishWrite(const Editor::Attempt& attempt, Write value, bool recheck_state);
    void setResult(const Editor::Attempt& attempt, persistentedit::Outcome outcome, bool persisted, const QString& value, const TextEditError& failure);
    void syncPromptAndFields(bool project_text = true);
    void emitRejected(const QString& command, TextEditError failure);
    QString closePromptId() const;
    void answerClose(const QString& prompt_id, CloseChoice choice);
    void saveCommand(std::optional<uint64_t> close_id = {});
    bool refuseBusy(const QString& command);

    const QString m_editor_id, m_target_id;
    Callbacks m_callbacks;
    guithread::Post m_post;
    Editor m_editor;
    TextEditError m_error;
    TextEditError m_immediate_error;
    TextEditSaveResult m_result;
    TextEditClosePrompt* m_prompt{nullptr};
    TextEditInput m_text{this};
    std::optional<QString> m_pending_input;
    std::optional<PendingSave> m_pending_save;
    uint64_t m_observation_revision{0}, m_read_id{0}, m_input_sequence{0}, m_rejection_sequence{0};
    bool m_stopped{false}, m_input_invalid{false}, m_closed_notified{false};
    bool m_reading{false}, m_error_from_save{false}, m_validation_valid{false};
    bool m_close_after_load{false}, m_read_failed{false};
};
#endif // BITCOIN_QML_MODELS_TEXTEDITORMODEL_H
