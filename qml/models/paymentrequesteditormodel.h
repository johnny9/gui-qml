// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#ifndef BITCOIN_QML_MODELS_PAYMENTREQUESTEDITORMODEL_H
#define BITCOIN_QML_MODELS_PAYMENTREQUESTEDITORMODEL_H

#include <qml/bitcoinamount.h>
#include <qml/models/texteditormodel.h>
#include <qml/models/receivedpaymentsmodel.h>
#include <qml/walletrequests.h>

#include <QDateTime>

#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <optional>

namespace requestedit {
enum Field : size_t { Label, Message, Note, Amount, Mutation, Fields };
struct Value {
    QString text;
    CAmount amount{0};
    bool intent{false};
    bool acceptable{true};
    bool operator==(const Value&) const = default;
};
using Editor = persistentedit::Editor<Value, Fields>;
struct Source {
    int64_t id{0};
    uint64_t revision{0}, view{0};
    QString address, address_type, uri;
    QDateTime created;
    std::optional<QString> current_label;
    Editor::Values values{};
    std::shared_ptr<const walletrequests::AddressRequest> reservation;
    walletrequests::Error error{walletrequests::Error::None};
    bool loaded{false}, current{false}, exists{false}, used{false}, closed{false};
    // Optional value-only freshness capability for delayed view start.
    std::function<bool()> permission;
};
Source PrepareSource(const walletrequests::SharedRecord& record, uint64_t view);
struct EditRequest {
    Editor::Attempt edit;
    Source source;
    bool erase{false};
};
struct Write {
    walletrequests::Result actual;
    std::optional<Source> current;
};
} // namespace requestedit

class RequestSaveResult {
    Q_GADGET
    Q_PROPERTY(bool present MEMBER present)
    Q_PROPERTY(bool outcomeKnown MEMBER outcomeKnown)
    Q_PROPERTY(bool requestSaved MEMBER requestSaved)
    Q_PROPERTY(QString editorId MEMBER editorId)
    Q_PROPERTY(QString requestId MEMBER requestId)
    Q_PROPERTY(ReceiveError::Code error MEMBER error)
    Q_PROPERTY(QString errorText MEMBER errorText)
public:
    bool present{false}, outcomeKnown{true}, requestSaved{false}, erased{false}, labelSaved{false};
    QString operationId, editorId, requestId, errorText;
    walletrequests::Error error{walletrequests::Error::None};
};
Q_DECLARE_METATYPE(RequestSaveResult)

/** Bounded typed UI for editing a new or saved payment request.
 * Local field edits, validation, and conflict state run synchronously on the GUI
 * thread; store reads, writes, and outcome queries run asynchronously via Callbacks.
 * Destroying this object never cancels or releases an accepted native write. */
class PaymentRequestEditorModel final : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QString editorId READ editorId CONSTANT)
    Q_PROPERTY(Phase phase READ phase NOTIFY changed)
    Q_PROPERTY(bool available READ available NOTIFY changed)
    Q_PROPERTY(bool dirty READ dirty NOTIFY changed)
    Q_PROPERTY(bool publicDirty READ publicDirty NOTIFY changed)
    Q_PROPERTY(bool valid READ valid NOTIFY changed)
    Q_PROPERTY(bool busy READ busy NOTIFY changed)
    Q_PROPERTY(bool canSave READ canSave NOTIFY changed)
    Q_PROPERTY(bool canSaveFromClosePrompt READ canSaveFromClosePrompt NOTIFY changed)
    Q_PROPERTY(bool canDiscard READ canDiscard NOTIFY changed)
    Q_PROPERTY(bool publicFieldsEditable READ publicFieldsEditable NOTIFY changed)
    Q_PROPERTY(MutationKind mutationKind READ mutationKind NOTIFY changed)
    Q_PROPERTY(TextEditError error READ error NOTIFY changed)
    Q_PROPERTY(QList<TextEditConflict> conflicts READ conflicts NOTIFY changed)
    Q_PROPERTY(TextEditClosePrompt* closePrompt READ closePrompt NOTIFY changed)
    Q_PROPERTY(RequestSaveResult saveResult READ saveResult NOTIFY changed)
    Q_PROPERTY(TextEditInput* publicLabel READ publicLabel CONSTANT)
    Q_PROPERTY(TextEditInput* message READ message CONSTANT)
    Q_PROPERTY(TextEditInput* privateNote READ privateNote CONSTANT)
    Q_PROPERTY(BitcoinAmount* amount READ amount CONSTANT)
    Q_PROPERTY(QString requestId READ requestId NOTIFY changed)
    Q_PROPERTY(QString address READ address NOTIFY changed)
    Q_PROPERTY(QString addressType READ addressType NOTIFY changed)
    Q_PROPERTY(QDateTime created READ created NOTIFY changed)
    Q_PROPERTY(QString paymentUri READ paymentUri NOTIFY changed)
    Q_PROPERTY(bool historicallyUsed READ historicallyUsed NOTIFY changed)
    Q_PROPERTY(RequestPaymentModel* payments READ payments CONSTANT)
public:
    enum Phase { Loading, Editing, Checking, Saving, Conflict, Uncertain, Closing, Closed };
    Q_ENUM(Phase)
    enum MutationKind { Create, Update };
    Q_ENUM(MutationKind)
    using Writer = std::function<execution::SubmitResult(const requestedit::EditRequest&, std::function<void(requestedit::Write)>)>;
    struct Callbacks {
        guithread::Post post;
        std::function<execution::SubmitResult(int64_t, uint64_t, std::function<void(requestedit::Source)>)> read;
        std::function<Writer()> beginWrite;
        std::function<execution::SubmitResult(const requestedit::EditRequest&, std::function<void(requestedit::Write)>)> query;
    };
    PaymentRequestEditorModel(int64_t request_id, uint64_t view, Callbacks callbacks,
                              std::optional<requestedit::Editor::Values> initial = {}, QObject* parent = nullptr);
    ~PaymentRequestEditorModel() override;
    QString editorId() const { return m_editor_id; }
    Phase phase() const;
    bool available() const { return !m_stopped && phase() != Closed && phase() != Closing; }
    bool dirty() const;
    bool publicDirty() const;
    bool valid() const;
    bool busy() const;
    bool canSave() const;
    bool canSaveFromClosePrompt() const;
    bool canDiscard() const;
    bool publicFieldsEditable() const;
    MutationKind mutationKind() const { return m_source.id > 0 ? Update : Create; }
    TextEditError error() const;
    QList<TextEditConflict> conflicts() const;
    TextEditClosePrompt* closePrompt() const { return m_prompt; }
    RequestSaveResult saveResult() const { return m_result; }
    TextEditInput* publicLabel() { return &m_label; }
    TextEditInput* message() { return &m_message; }
    TextEditInput* privateNote() { return &m_note; }
    BitcoinAmount* amount() { return &m_amount; }
    QString requestId() const { return m_source.id > 0 ? QString::number(m_source.id) : QString{}; }
    QString address() const { return m_source.address; }
    QDateTime created() const { return m_source.exists ? m_source.created : QDateTime{}; }
    QString addressType() const { return m_source.address_type; }
    QString paymentUri() const { return m_source.uri; }
    bool historicallyUsed() const { return m_source.used; }
    RequestPaymentModel* payments() { return &m_payments; }
    void setReceivedPayments(ReceivedPaymentsModel* reader) { m_payments.setReader(reader); }
    std::shared_ptr<std::atomic_bool> sharingInputGuard() const { return m_sharing_input; }
    std::shared_ptr<std::atomic<uint64_t>> sharingInputEpoch() const { return m_sharing_epoch; }
    Q_INVOKABLE void save();
    Q_INVOKABLE void discard();
    Q_INVOKABLE void requestClose();
    Q_INVOKABLE void resolveConflict(const QString& field, TextEditorModel::ConflictChoice choice);
    Q_INVOKABLE void refresh();
    Q_INVOKABLE void recheck();
    void dispose();
    void reservationChanged();
Q_SIGNALS:
    void changed();
    void closed(const QString& editor_id);
    void keptEditing(const QString& editor_id, const QString& close_id);
    void commandRejected(const QString& command_id, const TextEditError& error);
    void persisted(const RequestSaveResult& result);
private:
    bool publicConflict() const;
    bool admissible() const;
    void updateSharingInput();
    void bumpSharingEpoch();
    void edit(size_t field, requestedit::Value value);
    void readDone(uint64_t prompt_id, requestedit::Source value);
    void finishWrite(const requestedit::EditRequest& intent, requestedit::Write outcome, bool recheck_state);
    void syncUi(bool project_fields = true, bool reset_amount = false);
    void saveCommand(std::optional<uint64_t> close_id = {});
    void answerClose(const QString& prompt_id, TextEditClosePrompt::Choice choice);
    bool reject(const QString& command, TextEditError error);

    const QString m_editor_id, m_target_id;
    int64_t m_id{0};
    const uint64_t m_view{0};
    Callbacks m_callbacks;
    guithread::Post m_post;
    requestedit::Editor m_editor;
    std::optional<requestedit::Editor::Values> m_initial;
    requestedit::Source m_source;
    TextEditError m_error;
    TextEditError m_immediate_error;
    RequestSaveResult m_result;
    TextEditInput m_label{this}, m_message{this}, m_note{this};
    BitcoinAmount m_amount{this};
    RequestPaymentModel m_payments{this};
    TextEditClosePrompt* m_prompt{nullptr};
    const std::shared_ptr<std::atomic_bool> m_sharing_input{std::make_shared<std::atomic_bool>(false)};
    const std::shared_ptr<std::atomic<uint64_t>> m_sharing_epoch{std::make_shared<std::atomic<uint64_t>>(0)};
    std::array<bool, 3> m_text_invalid{};
    std::array<std::optional<requestedit::Value>, 4> m_loading_inputs;
    uint64_t m_observation_revision{0}, m_read_id{0};
    bool m_reading{false}, m_read_again{false}, m_initialized{false}, m_read_error{false};
    bool m_stopped{false}, m_projecting{false};
    bool m_invalid_input{false}, m_amount_edit_intent{false}, m_closed_notified{false};
};

#endif // BITCOIN_QML_MODELS_PAYMENTREQUESTEDITORMODEL_H
