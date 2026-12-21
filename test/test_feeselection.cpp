// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#include <qml/asynctask.h>
#include <qml/executor.h>
#include <qml/guithread.h>
#include <qml/models/feeselectionmodel.h>
#include <test/mocks/manualexecutor.h>
#include <test/qt_test_registry.h>
#include <QtTest/QtTest>
#include <QScopeGuard>
#include <QSemaphore>
#include <QSignalSpy>
#include <atomic>
#include <limits>
#include <stdexcept>
namespace {
using execution::WorkerKind;

struct PolicyFixture {
    FeeSelectionModel model;
    PolicyFixture()
    {
        model.observe(100, {{2, 1000}, {3, 1000}, {4, 1000}, {6, 1000}, {10, 1000}, {25, 1000}, {50, 1000}});
    }
    ~PolicyFixture() { model.close(); }
};
FeeReadInput Input(CAmount amount) { FeeReadInput value; value.recipients.push_back({"captured", amount}); value.dependencies = {quint64(amount), 2, 3, 4, 5}; return value; }
FeeReadResult Estimate(CAmount fee = 700) { FeeReadResult value; value.estimates.insert(6, SendFeePreview{fee, 1, 2500, {}, false, feeestimate::FeeSource::Estimated, 6}); return value; }
}
class FeeSelectionTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void manualRateSurvivesReselectionAndObservedDefaults() {
        PolicyFixture f; f.model.chooseCustom(); QCOMPARE(f.model.customRate()->text(), QStringLiteral("1.000"));
        f.model.customRate()->edit("17"); QCOMPARE(f.model.ratePerKvB(), std::optional<CAmount>{17000});
        const auto revision = f.model.version(); f.model.chooseCustom(); f.model.chooseCustomTarget(6);
        QCOMPARE(f.model.version(), revision);
        f.model.observe(100, {{2, 2000}, {3, 2000}, {4, 2000}, {6, 2000}, {10, 2000}, {25, 2000}, {50, 2000}});
        QCOMPARE(f.model.customRate()->text(), QStringLiteral("17")); QCOMPARE(f.model.ratePerKvB(), std::optional<CAmount>{17000});
        f.model.choosePreset(2); QCOMPARE(f.model.mode(), FeeSelectionModel::Automatic);
        f.model.chooseCustom(); QCOMPARE(f.model.customRate()->text(), QStringLiteral("17"));
    }
    void targetWithoutAnEstimateKeepsTheEnteredRate()
    {
        PolicyFixture f; f.model.observe(1000, {{2, 3000}, {6, 2000}});
        f.model.chooseCustom(); f.model.customRate()->edit("17");
        // The slider's target has no estimate; the entered rate stays.
        f.model.chooseCustomTarget(10);
        QCOMPARE(f.model.targetBlocks(), 10); QCOMPARE(f.model.customRate()->text(), QStringLiteral("17"));
        QCOMPARE(f.model.ratePerKvB(), std::optional<CAmount>{17000});
        // A target with an estimate still suggests it.
        f.model.chooseCustomTarget(2); QCOMPARE(f.model.customRate()->text(), QStringLiteral("3.000"));
    }
    void customActivationNormalizesTheTarget()
    {
        PolicyFixture f; f.model.captureTarget(42); QCOMPARE(f.model.targetBlocks(), 42);
        f.model.chooseCustom(); QCOMPARE(f.model.targetBlocks(), 50); QCOMPARE(f.model.targetIndex(), 6);
        QCOMPARE(f.model.customRate()->text(), QStringLiteral("1.000"));
    }
    void defaultRateCanBeOverriddenImmediately()
    {
        PolicyFixture f; f.model.chooseCustom(); QCOMPARE(f.model.customRate()->text(), QStringLiteral("1.000"));
        f.model.customRate()->edit("17"); QCOMPARE(f.model.ratePerKvB(), std::optional<CAmount>{17000});
        f.model.observe(1000, {{2, 2000}, {6, 2000}});
        QCOMPARE(f.model.customRate()->text(), QStringLiteral("17"));
    }
    void targetChangeFollowedByManualRateKeepsManualRate() {
        PolicyFixture f;
        f.model.chooseCustomTarget(3);
        f.model.customRate()->edit("17");
        QCOMPARE(f.model.customRate()->text(), QStringLiteral("17"));
        QCOMPARE(f.model.ratePerKvB(), std::optional<CAmount>{17000});
    }
    void exactRateTransport_data() {
        QTest::addColumn<QString>("text"); QTest::addColumn<qint64>("rate");
        QTest::newRow("minimum") << QStringLiteral("0.1") << qint64{100};
        QTest::newRow("padded") << QStringLiteral(" 0.100 ") << qint64{100};
        QTest::newRow("fraction") << QStringLiteral("17.125") << qint64{17125};
        QTest::newRow("empty") << QStringLiteral("") << qint64{-1};
        QTest::newRow("zero") << QStringLiteral("0") << qint64{-1};
        // #1130: an empty whole part is the same rate as a leading zero, never a different one.
        QTest::newRow("leading-period") << QStringLiteral(".5") << qint64{500};
        QTest::newRow("leading-period-three-digits") << QStringLiteral(".125") << qint64{125};
        QTest::newRow("leading-period-padded") << QStringLiteral(" .5 ") << qint64{500};
        QTest::newRow("lone-period") << QStringLiteral(".") << qint64{-1};
        QTest::newRow("leading-period-excess-precision") << QStringLiteral(".1001") << qint64{-1};
        QTest::newRow("leading-period-below-minimum") << QStringLiteral(".099") << qint64{-1};
        QTest::newRow("leading-period-junk") << QStringLiteral(".5x") << qint64{-1};
        QTest::newRow("two-periods") << QStringLiteral("..5") << qint64{-1};
        QTest::newRow("below-minimum") << QStringLiteral("0.099") << qint64{-1};
        QTest::newRow("negative") << QStringLiteral("-1") << qint64{-1};
        QTest::newRow("uint64-wrap-window") << QStringLiteral("18446744073709552") << qint64{-1};
        QTest::newRow("maximum-exact") << QStringLiteral("9223372036854775.807") << std::numeric_limits<qint64>::max();
        QTest::newRow("scaled-sum-overflow") << QStringLiteral("9223372036854775.808") << qint64{-1};
        QTest::newRow("scaled-whole-overflow") << QStringLiteral("9223372036854776") << qint64{-1};
        QTest::newRow("whole-overflow") << QStringLiteral("9223372036854775808") << qint64{-1};
        QTest::newRow("excess-precision") << QStringLiteral("0.1001") << qint64{-1};
        QTest::newRow("exponent") << QStringLiteral("1e3") << qint64{-1};
        QTest::newRow("trailing-junk") << QStringLiteral("17x") << qint64{-1};
        QTest::newRow("original-over-budget") << (QStringLiteral("1") + QString(40, QLatin1Char{' '})) << qint64{-1};
    }
    void exactRateTransport() {
        QFETCH(QString, text); QFETCH(qint64, rate); PolicyFixture f;
        f.model.chooseCustom(); f.model.customRate()->edit(text);
        QCOMPARE(f.model.customRate()->text(), text.left(33));
        QCOMPARE(f.model.customRate()->valid(), rate >= 0);
        if (rate >= 0) QCOMPARE(f.model.ratePerKvB(), std::optional<CAmount>{rate});
        else { QVERIFY(!f.model.ratePerKvB()); QVERIFY(!f.model.customRate()->error().isEmpty()); }
    }
    void refreshReemitsInterestWithoutBumpingVersion()
    {
        PolicyFixture f; f.model.chooseCustom(); f.model.customRate()->edit("17");
        const auto intent = f.model.version();
        QSignalSpy refreshed{&f.model, &FeeSelectionModel::refreshRequested};
        f.model.refresh();
        QCOMPARE(refreshed.size(), 1);
        QCOMPARE(f.model.version(), intent); QCOMPARE(f.model.ratePerKvB(), std::optional<CAmount>{17000});
    }
    void failedEstimateRetainsVisibleStaleDataWithoutAuthority() {
        PolicyFixture f; f.model.publishEstimate(feeestimate::Phase::Current, Estimate(), true, {1, 2, 3, 4, 5});
        QVERIFY(f.model.estimateFresh()); QCOMPARE(f.model.estimatedFeeSatoshi(), qint64{700});
        f.model.invalidateEstimate(FeeSelectionModel::Scheduled);
        QVERIFY(f.model.hasPreviousEstimate()); QVERIFY(!f.model.selectedPreview());
        FeeReadResult failed; failed.error = feeestimate::Error::Backend; failed.message = "original backend cause";
        f.model.publishEstimate(feeestimate::Phase::Failed, std::move(failed), false);
        QVERIFY(!f.model.estimateFresh()); QCOMPARE(f.model.estimatedFeeSatoshi(), qint64{700});
        QCOMPARE(f.model.errorText(), QStringLiteral("original backend cause")); QVERIFY(!f.model.selectedPreview());
        QCOMPARE(f.model.estimateDraftVersion(), QStringLiteral("1"));
    }
    void partialFailureRetainsSelectedPreviousData()
    {
        PolicyFixture f; f.model.choosePreset(2);
        auto first = Estimate(); first.estimates.insert(2, SendFeePreview{700, 1, 2500, {}, false, feeestimate::FeeSource::Estimated, 2});
        f.model.publishEstimate(feeestimate::Phase::Current, first, true, {1, 2, 3, 4, 5});
        FeeReadResult partial; partial.estimates.insert(6, SendFeePreview{600, 1, 2000, {}, false}); partial.errors.insert(2, "Original priority fee limit.");
        f.model.publishEstimate(feeestimate::Phase::Current, partial, true, {2, 2, 3, 4, 5});
        QCOMPARE(f.model.estimateState(), FeeSelectionModel::Failed); QCOMPARE(f.model.error(), FeeSelectionModel::Unavailable);
        QVERIFY(!f.model.selectedPreview()); QVERIFY(f.model.hasPreviousEstimate()); QCOMPARE(f.model.estimatedFeeSatoshi(), qint64{700});
        QCOMPARE(f.model.estimateDraftVersion(), QStringLiteral("1")); QCOMPARE(f.model.errorText(), QStringLiteral("Original priority fee limit."));
    }
    void validateResultMarksMissingSelectedTargetUnavailable()
    {
        auto input = Input(2);
        input.coin_control.m_confirm_target = 2;
        FeeReadResult value;
        value.estimates.insert(6, SendFeePreview{600, 1, 2000, {}, false});
        value.errors.insert(2, QStringLiteral("Original priority fee limit."));
        feeestimate::ValidateResult(input, value);
        QCOMPARE(value.error, feeestimate::Error::Unavailable);
        QCOMPARE(value.message, QStringLiteral("Original priority fee limit."));
    }
    void invalidWorkerValuesNeverBecomeCurrent_data() {
        QTest::addColumn<int>("kind");
        QTest::newRow("negative-fee") << 0; QTest::newRow("out-of-money-range") << 1;
        QTest::newRow("negative-rate") << 2; QTest::newRow("negative-input-count") << 3;
    }
    void invalidWorkerValuesNeverBecomeCurrent() {
        QFETCH(int, kind);
        auto result = Estimate();
        auto& preview = result.estimates[6];
        if (kind == 0) preview.fee = -1;
        if (kind == 1) preview.fee = MAX_MONEY + 1;
        if (kind == 2) preview.rate_per_kvb = -1;
        if (kind == 3) preview.inputs = -1;
        feeestimate::ValidateResult(Input(1), result);
        QCOMPARE(result.error, feeestimate::Error::Invalid);
        QVERIFY(result.estimates.isEmpty());
    }
    void asyncTaskBurstRetainsLatestEstimate() {
        ManualExecutor env;
        const auto core = std::make_shared<execution::WorkerQueue>(env.executor().makeQueue(WorkerKind::Pool));
        std::vector<CAmount> executed;
        std::optional<FeeReadResult> latest;
        execution::AsyncTask task{core, {}, [](std::function<void()> fn) { fn(); }};
        const auto submit = [&](CAmount amount) {
            auto input = Input(amount);
            QVERIFY(task.replace(
                [&executed, input = std::move(input)]() mutable {
                    feeestimate::PrepareInput(input);
                    executed.push_back(input.recipients.at(0).amount);
                    auto result = Estimate(input.recipients.at(0).amount);
                    feeestimate::ValidateResult(input, result);
                    return result;
                },
                [&latest](FeeReadResult result) { latest = std::move(result); },
                [](std::exception_ptr) {}));
        };
        for (CAmount amount = 1; amount <= 256; ++amount) submit(amount);
        env.drain();
        // Unstarted superseded runs are skipped; only the latest runs.
        QCOMPARE(executed, (std::vector<CAmount>{256}));
        QVERIFY(latest);
        QCOMPARE(latest->estimates.value(6).fee, CAmount{256});
        task.close();
        QVERIFY(env.quiescent());
    }
    void equalRatesDoNotInventEstimatorProvenance_data() {
        QTest::addColumn<int>("source");
        QTest::newRow("actual-fallback") << int(feeestimate::FeeSource::Fallback);
        QTest::newRow("actual-estimator-same-rate") << int(feeestimate::FeeSource::Estimated);
        QTest::newRow("static-same-rate") << int(feeestimate::FeeSource::Static);
    }
    void equalRatesDoNotInventEstimatorProvenance() {
        QFETCH(int, source); PolicyFixture f; auto result = Estimate();
        auto& selected = result.estimates[6]; selected.feeSource = static_cast<feeestimate::FeeSource>(source); selected.observed_target = source == int(feeestimate::FeeSource::Estimated) ? 6 : 0;
        result.estimates.insert(2, selected); result.estimates.insert(10, selected);
        f.model.publishEstimate(feeestimate::Phase::Current, result, true);
        QCOMPARE(f.model.feeSource(), static_cast<FeeSelectionModel::FeeSource>(source));
        QCOMPARE(f.model.hasEstimatorTarget(), source == int(feeestimate::FeeSource::Estimated));
        QCOMPARE(f.model.estimatedRate(), QStringLiteral("2.500"));
    }
    void stoppedPolicyIgnoresUpdatesAndClearsRate() {
        PolicyFixture f; f.model.chooseCustomTarget(3);
        QSignalSpy changes{&f.model, &FeeSelectionModel::selectionChanged}; f.model.close();
        f.model.choosePreset(2); QCOMPARE(changes.size(), 0); QVERIFY(!f.model.ratePerKvB());
        QCOMPARE(f.model.estimateState(), FeeSelectionModel::Stopping);
        f.model.finishStop(); QCOMPARE(f.model.estimateState(), FeeSelectionModel::Stopped);
    }
    void realWorkerKeepsNativeEstimateOffGui() {
        struct State {
            QSemaphore entered, release;
            std::atomic<QThread*> native_thread{nullptr};
        };
        const auto state = std::make_shared<State>();
        std::optional<FeeReadResult> result;
        execution::Executor executor{execution::Executor::Config{}};
        const auto core = std::make_shared<execution::WorkerQueue>(executor.makeQueue(WorkerKind::Pool));
        auto task = std::make_unique<execution::AsyncTask>(core, std::function<void()>{}, guithread::QueuedPost());
        const auto dispose = qScopeGuard([&] {
            state->release.release();
            if (task) task->close();
            const auto drained = std::make_shared<std::atomic_bool>(false);
            core->close();
            core->whenDrained([drained] { drained->store(true); });
            QVERIFY(QTest::qWaitFor([&] { return drained->load(); }, 5000));
            executor.stopAndJoin();
        });
        QVERIFY(task->replace(
            [state, input = Input(1)]() mutable {
                state->native_thread = QThread::currentThread();
                feeestimate::PrepareInput(input);
                auto value = Estimate();
                feeestimate::ValidateResult(input, value);
                return value;
            },
            [&result](FeeReadResult value) { result = std::move(value); },
            [](std::exception_ptr) {}));
        QTRY_VERIFY(result.has_value());
        QCOMPARE(result->estimates.value(6).fee, CAmount{700});
        QVERIFY(state->native_thread.load());
        QVERIFY(state->native_thread.load() != QThread::currentThread());

        int late_deliveries{0};
        QVERIFY(task->replace(
            [state] {
                state->entered.release();
                state->release.acquire();
                return Estimate(900);
            },
            [&late_deliveries](FeeReadResult) { ++late_deliveries; },
            [&late_deliveries](std::exception_ptr) { ++late_deliveries; }));
        QTRY_VERIFY(state->entered.available() > 0);
        task->close();
        const auto core_drained = std::make_shared<std::atomic_bool>(false);
        core->close();
        core->whenDrained([core_drained] { core_drained->store(true); });
        QVERIFY(!core_drained->load());
        state->release.release();
        QTRY_VERIFY(core_drained->load());
        QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
        QCOMPARE(late_deliveries, 0);
    }
    void estimatorUnavailableAndRejectedMessagesGuideNextAction() {
        PolicyFixture f;
        f.model.choosePreset(6);
        // All presets lack estimator data: hide raw -fallbackfee hints and guide to Custom.
        FeeReadResult all_missing;
        all_missing.error = feeestimate::Error::Unavailable;
        all_missing.message = QStringLiteral("Fee estimation failed. Fallbackfee is disabled. Wait a few blocks or enable -fallbackfee.");
        for (unsigned int target : {2U, 6U, 10U}) {
            all_missing.errors.insert(target, all_missing.message);
            all_missing.estimator_unavailable.insert(target);
        }
        f.model.publishEstimate(feeestimate::Phase::Failed, std::move(all_missing), false, {1, 1, 1, 1, 1, 1}, true);
        QCOMPARE(f.model.error(), FeeSelectionModel::Unavailable);
        QCOMPARE(f.model.errorText(), QStringLiteral("Fee estimates aren't available yet. Choose Custom in Speed to set a fee rate, or wait for more blocks."));

        // Partial estimator unavailability names the available speeds.
        f.model.choosePreset(2);
        FeeReadResult two_available;
        two_available.errors.insert(2, QStringLiteral("Fee estimation failed. Fallbackfee is disabled."));
        two_available.estimator_unavailable.insert(2);
        two_available.estimates.insert(6, SendFeePreview{500, 1, 2500, {}, false, feeestimate::FeeSource::Estimated, 6});
        two_available.estimates.insert(10, SendFeePreview{300, 1, 1500, {}, false, feeestimate::FeeSource::Estimated, 10});
        f.model.publishEstimate(feeestimate::Phase::Current, std::move(two_available), true, {1, 1, 1, 2, 1, 1}, true);
        QCOMPARE(f.model.error(), FeeSelectionModel::Unavailable);
        QCOMPARE(f.model.errorText(), QStringLiteral("No fee estimate for Priority yet. Choose Standard, Flexible, or Custom in Speed."));

        f.model.choosePreset(6);
        FeeReadResult one_available;
        one_available.errors.insert(6, QStringLiteral("Fee estimation failed. Fallbackfee is disabled."));
        one_available.estimator_unavailable.insert(6);
        one_available.estimates.insert(10, SendFeePreview{300, 1, 1500, {}, false, feeestimate::FeeSource::Estimated, 10});
        f.model.publishEstimate(feeestimate::Phase::Current, std::move(one_available), true, {1, 1, 1, 3, 1, 1}, true);
        QCOMPARE(f.model.error(), FeeSelectionModel::Unavailable);
        QCOMPARE(f.model.errorText(), QStringLiteral("No fee estimate for Standard yet. Choose Flexible or Custom in Speed."));

        // Non-estimator transaction errors keep Core's original cause verbatim.
        FeeReadResult core_cause;
        core_cause.error = feeestimate::Error::Unavailable;
        core_cause.message = QStringLiteral("The inputs size exceeds the maximum weight.");
        core_cause.errors.insert(6, core_cause.message);
        f.model.publishEstimate(feeestimate::Phase::Failed, std::move(core_cause), false, {1, 1, 1, 3, 2, 1}, true);
        QCOMPARE(f.model.error(), FeeSelectionModel::Unavailable);
        QCOMPARE(f.model.errorText(), QStringLiteral("The inputs size exceeds the maximum weight."));

        // Rejected reads give mode-appropriate guidance.
        FeeReadResult rejected;
        rejected.error = feeestimate::Error::Rejected;
        rejected.message = QStringLiteral("The fee estimate could not be updated. Try again.");
        f.model.publishEstimate(feeestimate::Phase::Failed, rejected, false);
        QCOMPARE(f.model.error(), FeeSelectionModel::Rejected);
        QCOMPARE(f.model.errorText(), QStringLiteral("The fee estimate couldn't be updated. Choose Custom in Speed to set a fee rate, or try again shortly."));

        f.model.chooseCustom();
        f.model.publishEstimate(feeestimate::Phase::Failed, std::move(rejected), false);
        QCOMPARE(f.model.error(), FeeSelectionModel::Rejected);
        QCOMPARE(f.model.errorText(), QStringLiteral("The fee estimate couldn't be updated. Edit the fee rate or try again shortly."));

        // Oversized estimator_unavailable sets are bounded like estimates/errors.
        FeeReadResult oversized;
        oversized.estimator_unavailable = {2, 6, 10, 25};
        feeestimate::ValidateResult(Input(1), oversized);
        QCOMPARE(oversized.error, feeestimate::Error::Invalid);
        QVERIFY(oversized.estimator_unavailable.isEmpty());
    }
};
BITCOINQML_REGISTER_QT_TEST(FeeSelectionTests)
#include <test_feeselection.moc>
