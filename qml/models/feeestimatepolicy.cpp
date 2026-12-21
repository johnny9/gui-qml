// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#include <qml/models/feeestimatevalues.h>
#include <chainparams.h>
#include <consensus/amount.h>
#include <interfaces/wallet.h>
#include <policy/feerate.h>
#include <algorithm>
#include <exception>
namespace feeestimate {
FeeSource FeeSourceFor(FeeReason reason)
{
    switch (reason) {
    case FeeReason::FEE_RATE_ESTIMATOR: return FeeSource::Estimated;
    case FeeReason::MEMPOOL_MIN: case FeeReason::REQUIRED: return FeeSource::Required;
    case FeeReason::USER_SPECIFIED: return FeeSource::Manual;
    case FeeReason::FALLBACK: return FeeSource::Fallback;
    }
    return FeeSource::Unknown;
}
void ApplyAutomaticPolicy(interfaces::Wallet& wallet, wallet::CCoinControl& control)
{
    if (Params().GetChainType() != ChainType::REGTEST) return;
    // The app's regtest static policy is one sat/vB, raised to the actual
    // public wallet/relay requirement. Preview and preparation share this.
    control.m_confirm_target.reset();
    control.m_feerate = CFeeRate{std::max<CAmount>(1000, wallet.getRequiredFee(1000))};
}
void PrepareInput(FeeReadInput& input)
{
    if (input.draft) {
        const auto maximum = input.draft->positions.find(input.maximum_id);
        input.remainder_index = maximum == input.draft->positions.end() ? -1 : static_cast<int>(maximum->second);
        input.recipients.reserve(input.draft->recipients.size());
        for (const auto& recipient : input.draft->recipients) {
            input.recipients.push_back({recipient.address.toStdString(), recipient.amount});
        }
    }
    if (input.selected) {
        for (const auto& outpoint : *input.selected) input.coin_control.Select(outpoint);
    }
    coinselection::ApplyInputPolicy(input.coin_control, input.input_mode);
}
void ValidateResult(const FeeReadInput& input, FeeReadResult& result)
{
    result.message = result.message.left(4096);
    result.custom_error = result.custom_error.left(4096);
    if (result.estimates.size() > 3 || result.errors.size() > 3 || result.estimator_unavailable.size() > 3) {
        result.estimates.clear();
        result.errors.clear();
        result.estimator_unavailable.clear();
        result.custom.reset();
        result.error = Error::Invalid;
        result.message = QStringLiteral("The fee estimate exceeds the supported result limits.");
    }
    for (auto it = result.errors.begin(); it != result.errors.end(); ++it) it.value() = it.value().left(4096);
    const auto valid = [](const SendFeePreview& value) {
        return MoneyRange(value.fee) && value.inputs >= 0 && value.rate_per_kvb >= 0 &&
            (!value.maximum_amount || MoneyRange(*value.maximum_amount));
    };
    bool invalid{false};
    for (auto it = result.estimates.begin(); it != result.estimates.end();) {
        if (!valid(*it)) {
            result.errors.insert(it.key(), QStringLiteral("The fee estimate contains invalid amounts."));
            it = result.estimates.erase(it);
            invalid = true;
        } else {
            ++it;
        }
    }
    if (result.custom && !valid(*result.custom)) {
        result.custom.reset();
        result.custom_error = QStringLiteral("The fee estimate contains invalid amounts.");
        invalid = true;
    }
    if (invalid && result.estimates.isEmpty() && !result.custom) {
        result.error = Error::Invalid;
        result.message = QStringLiteral("The fee estimate contains invalid amounts.");
    }
    const bool selected = input.custom_fee_enabled ? result.custom.has_value()
        : result.estimates.contains(input.coin_control.m_confirm_target.value_or(6));
    if (result.error == Error::None && !selected) {
        result.error = Error::Unavailable;
        if (result.message.isEmpty()) {
            result.message = input.custom_fee_enabled ? result.custom_error
                : result.errors.value(input.coin_control.m_confirm_target.value_or(6));
        }
        if (result.message.isEmpty()) {
            result.message = QStringLiteral("Fee estimation is unavailable. Choose Custom to enter a rate.");
        }
    }
}
FeeReadResult ReadFailure(std::exception_ptr error)
{
    FeeReadResult failure;
    failure.error = Error::Backend;
    try {
        if (error) std::rethrow_exception(error);
    } catch (const std::exception& e) {
        failure.message = QString::fromUtf8(e.what()).left(4096);
    } catch (...) {
        failure.message = QStringLiteral("The fee estimate failed.");
    }
    return failure;
}
}
