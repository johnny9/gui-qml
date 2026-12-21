// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#include <qml/models/feeselectionmodel.h>
#include <QLocale>
#include <QPointer>
#include <QStringList>
#include <algorithm>
#include <array>
#include <cstdlib>
#include <limits>
namespace {
constexpr std::array<unsigned int, 7> TARGETS{2, 3, 4, 6, 10, 25, 50};
constexpr std::array<unsigned int, 3> PRESET_TARGETS{2, 6, 10};
QString PresetLabel(unsigned int target)
{
    if (target == 2) return FeeSelectionModel::tr("Priority");
    if (target == 10) return FeeSelectionModel::tr("Flexible");
    return FeeSelectionModel::tr("Standard");
}
int NearestTarget(unsigned int target)
{
    auto nearest = TARGETS.begin();
    for (auto it = TARGETS.begin() + 1; it != TARGETS.end(); ++it)
        if (std::abs(int(*it) - int(target)) < std::abs(int(*nearest) - int(target))) nearest = it;
    return static_cast<int>(nearest - TARGETS.begin());
}
} // namespace
namespace feepolicy {
std::optional<CAmount> ParseRate(const QString& original, QChar decimal)
{
    if (original.size() > 32) return {};
    const auto text = original.trimmed(); if (text.isEmpty()) return {};
    CAmount whole{0}, fraction{0}; int digits{0}; bool point{false}, integer{false};
    for (const QChar c : text) {
        if ((c == decimal || c == QLatin1Char{'.'}) && !point) { point = true; continue; }
        if (c < QLatin1Char{'0'} || c > QLatin1Char{'9'}) return {};
        const int digit = c.unicode() - ushort{'0'};
        if (point) { if (++digits > 3) return {}; fraction = fraction * 10 + digit; }
        else { integer = true; if (whole > (std::numeric_limits<CAmount>::max() - digit) / 10) return {}; whole = whole * 10 + digit; }
    }
    if (!integer && digits == 0) return {};
    while (digits++ < 3) fraction *= 10;
    if (whole > (std::numeric_limits<CAmount>::max() - fraction) / 1000) return {};
    return whole * 1000 + fraction;
}
QString FormatRate(CAmount rate)
{
    if (rate < 0) return {};
    return QString::number(rate / 1000) + QLatin1Char{'.'} + QString::number(rate % 1000).rightJustified(3, QLatin1Char{'0'});
}
} // namespace feepolicy
FeeSelectionModel::FeeSelectionModel(QObject* parent) : QObject(parent), m_rate(new FeeRateEntry(this))
{
    connect(m_rate, &FeeRateEntry::edited, this, &FeeSelectionModel::editRate);
    evaluate(/*bump_version=*/false, /*notify=*/false);
}
FeeSelectionModel::~FeeSelectionModel() { close(); }
void FeeSelectionModel::refresh()
{
    if (m_closed) return;
    const QPointer<FeeSelectionModel> guard{this};
    evaluate(/*bump_version=*/false);
    if (guard && !m_closed) Q_EMIT refreshRequested();
}
void FeeSelectionModel::reject(const QString& error) { if (!m_closed) Q_EMIT commandRejected(error); }
void FeeSelectionModel::choosePreset(int target)
{
    if (m_closed) return;
    if (target < 1 || target > 1008) { reject(tr("Choose a valid fee target.")); return; }
    if (!m_manual_mode && m_target == static_cast<unsigned int>(target)) return;
    m_manual_mode = false; m_target = static_cast<unsigned int>(target); evaluate(true);
}
void FeeSelectionModel::chooseCustom()
{
    if (m_closed || m_manual_mode) return;
    m_manual_mode = true; evaluate(true);
}
void FeeSelectionModel::chooseCustomTarget(int target)
{
    if (m_closed) return;
    if (target < 1 || target > 1008) { reject(tr("Choose a valid fee target.")); return; }
    if (m_manual_mode && m_target == static_cast<unsigned int>(target)) return;
    m_manual_mode = true; m_manual_rate = false; m_target = static_cast<unsigned int>(target); evaluate(true);
}
void FeeSelectionModel::chooseTargetIndex(int index)
{
    if (index < 0 || static_cast<size_t>(index) >= TARGETS.size()) { reject(tr("Choose a valid fee target.")); return; }
    chooseCustomTarget(static_cast<int>(TARGETS[index]));
}
void FeeSelectionModel::captureMode(bool manual) { if (manual) chooseCustom(); else choosePreset(static_cast<int>(m_target)); }
void FeeSelectionModel::captureTarget(unsigned int target)
{
    if (m_closed || target < 1 || target > 1008 || m_target == target) return;
    m_target = target; evaluate(true);
}
void FeeSelectionModel::editRate(const QString& text)
{
    if (m_closed) return;
    const auto captured = text.left(33);
    if (m_manual_rate && m_manual_text == captured) return;
    m_manual_text = captured; m_manual_rate = true; evaluate(true);
}
void FeeSelectionModel::observe(CAmount minimum, QHash<unsigned int, CAmount> rates)
{
    if (m_closed || (m_minimum == minimum && m_rates == rates)) return;
    m_minimum = minimum; m_rates = std::move(rates); ++m_watchers; evaluate(false);
}
void FeeSelectionModel::evaluate(bool bump_version, bool notify)
{
    if (m_closed) return;
    ++m_generation;
    if (bump_version) ++m_selection_version;
    QString text = m_manual_text;
    if (m_manual_mode && !m_manual_rate) {
        m_target = TARGETS[NearestTarget(m_target)];
        // Without an estimate for the target, keep the rate the user entered.
        if (m_rates.value(m_target, 0) > 0) text = feepolicy::FormatRate(m_rates.value(m_target));
    }
    const QChar decimal = QLocale().decimalPoint().at(0);
    auto rate = feepolicy::ParseRate(text, decimal);
    QString error;
    if (!rate || *rate < m_minimum) {
        auto minimum_text = feepolicy::FormatRate(m_minimum);
        while (minimum_text.endsWith(QLatin1Char{'0'})) minimum_text.chop(1);
        if (minimum_text.endsWith(QLatin1Char{'.'})) minimum_text.chop(1);
        rate.reset();
        error = tr("Enter a fee rate of at least %1 sat/vB.").arg(minimum_text);
    }
    if (text.size() > 32) error = tr("Fee input exceeds the 32-character limit.");
    if (m_manual_rate && rate && m_rates.size() > 1) {
        const auto first = m_rates.value(TARGETS.front(), 0);
        const bool distinct = std::any_of(TARGETS.begin() + 1, TARGETS.end(), [&](auto target) { return m_rates.value(target, 0) != first; });
        if (distinct) {
            m_target = TARGETS.back();
            for (const auto target : TARGETS) {
                if (m_rates.value(target, 0) > 0 && *rate >= m_rates.value(target)) {
                    m_target = target;
                    break;
                }
            }
        }
    }
    m_target_index = NearestTarget(m_target);
    m_parsed_rate = rate;
    m_rate->m_text = std::move(text);
    m_rate->m_valid = m_parsed_rate.has_value();
    m_rate->m_error = std::move(error);
    if (!notify) return;
    const QPointer<FeeSelectionModel> guard{this};
    if (bump_version) { Q_EMIT versionChanged(); if (!guard || m_closed) return; }
    Q_EMIT m_rate->changed(); if (!guard || m_closed) return;
    Q_EMIT selectionChanged();
}
void FeeSelectionModel::close() { if (m_closed) return; m_closed = true; m_parsed_rate.reset(); m_rate->m_valid = false; m_fresh = false; m_estimate_state = Stopping; }
void FeeSelectionModel::finishStop() { if (m_closed) m_estimate_state = Stopped; }
int FeeSelectionModel::presetIndex() const { return m_manual_mode ? 3 : m_target == 2 ? 0 : m_target == 10 ? 2 : 1; }
bool FeeSelectionModel::estimatePending() const { return m_estimate_state == Scheduled || m_estimate_state == Reading || m_estimate_state == ReadingWithPendingWork || m_estimate_state == Applying; }
std::optional<SendFeePreview> FeeSelectionModel::retainedPreview() const
{
    if (m_manual_mode) return m_estimates.custom;
    const auto found = m_estimates.estimates.constFind(m_target); return found == m_estimates.estimates.cend() ? std::nullopt : std::make_optional(*found);
}
std::optional<SendFeePreview> FeeSelectionModel::selectedPreview() const { return m_fresh ? retainedPreview() : std::nullopt; }
std::optional<SendFeePreview> FeeSelectionModel::preview(unsigned int target) const { if (!m_fresh) return {}; const auto found = m_estimates.estimates.constFind(target); return found == m_estimates.estimates.cend() ? std::nullopt : std::make_optional(*found); }
qint64 FeeSelectionModel::estimatedFeeSatoshi() const { const auto p = retainedPreview(); return p ? p->fee : -1; }
QString FeeSelectionModel::estimatedRate() const { const auto p = retainedPreview(); return p ? feepolicy::FormatRate(p->rate_per_kvb) : QString{}; }
FeeSelectionModel::FeeSource FeeSelectionModel::feeSource() const { const auto p = selectedPreview(); return p ? static_cast<FeeSource>(p->feeSource) : Unknown; }
bool FeeSelectionModel::hasEstimatorTarget() const { const auto p = selectedPreview(); return p && p->feeSource == feeestimate::FeeSource::Estimated && p->observed_target > 0; }
void FeeSelectionModel::invalidateEstimate(EstimateState state) { if (m_closed) return; m_fresh = false; m_estimate_state = state; m_error = NoError; m_error_text.clear(); Q_EMIT estimateChanged(); }
void FeeSelectionModel::publishEstimate(feeestimate::Phase phase, FeeReadResult result, bool fresh, feeestimate::Dependencies dependencies, bool retain_previous)
{
    if (m_closed) return;
    const auto text = m_manual_mode ? result.custom_error : result.errors.value(m_target);
    const bool selected = m_manual_mode ? result.custom.has_value() : result.estimates.contains(m_target);
    if (fresh && !selected) {
        fresh = false; phase = feeestimate::Phase::Failed;
        if (result.error == feeestimate::Error::None) result.error = feeestimate::Error::Unavailable;
    }
    const bool estimator_unavailable = !m_manual_mode && !fresh && result.error == feeestimate::Error::Unavailable
        && (result.estimator_unavailable.contains(m_target) || (text.isEmpty() && result.message.isEmpty()));
    QString message;
    if (estimator_unavailable) {
        QStringList available;
        for (const unsigned int target : PRESET_TARGETS) {
            if (target != m_target && result.estimates.contains(target)) available.append(PresetLabel(target));
        }
        if (available.isEmpty()) {
            message = tr("Fee estimates aren't available yet. Choose Custom in Speed to set a fee rate, or wait for more blocks.");
        } else if (available.size() == 1) {
            message = tr("No fee estimate for %1 yet. Choose %2 or Custom in Speed.").arg(PresetLabel(m_target), available.at(0));
        } else {
            message = tr("No fee estimate for %1 yet. Choose %2, %3, or Custom in Speed.").arg(PresetLabel(m_target), available.at(0), available.at(1));
        }
    } else if (!fresh && result.error == feeestimate::Error::Rejected) {
        message = m_manual_mode
            ? tr("The fee estimate couldn't be updated. Edit the fee rate or try again shortly.")
            : tr("The fee estimate couldn't be updated. Choose Custom in Speed to set a fee rate, or try again shortly.");
    } else {
        message = result.message.isEmpty() ? text : result.message;
        if (!fresh && result.error == feeestimate::Error::Unavailable && message.isEmpty()) {
            message = tr("Fee estimates aren't available yet. Choose Custom in Speed to set a fee rate, or wait for more blocks.");
        }
    }
    m_estimate_state = static_cast<EstimateState>(phase); m_fresh = fresh; m_error = static_cast<Error>(result.error); m_error_text = std::move(message);
    // A successful other preset cannot replace the selected policy's last
    // valid data after a partial failure. Keep its exact previous feeSource.
    if (fresh || retain_previous) { m_estimates = std::move(result); m_estimate_dependencies = dependencies; }
    Q_EMIT estimateChanged();
}
