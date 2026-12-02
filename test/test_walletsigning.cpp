// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qml/walletsigning.h>
#include <test/mocks/psbtfeefixture.h>
#include <test/qt_test_registry.h>

#include <core_io.h>
#include <key.h>
#include <streams.h>
#include <util/strencodings.h>

#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QtTest/QtTest>

#include <chrono>
#include <future>
#include <thread>

#ifndef _WIN32
#include <cerrno>
#include <csignal>
#endif

using namespace std::chrono_literals;

namespace {
QString WritePythonScript(const QTemporaryDir& dir, const QString& name, const QByteArray& body)
{
    QString path = dir.filePath(name);
    QFile file{path};
    if (!file.open(QIODevice::WriteOnly)) return {};
    file.write("#!/usr/bin/env python3\n");
    file.write(body);
    file.close();
    file.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    return path;
}

PartiallySignedTransaction MakeUnsignedPsbtWithFingerprint(const std::string& hex_fingerprint, bool taproot = false)
{
    PartiallySignedTransaction psbt = psbtfeefixture::Legacy(2, false, false, SIGHASH_DEFAULT, false);
    for (auto& input : psbt.inputs) {
        input.final_script_sig.clear();
        input.final_script_witness.SetNull();
    }
    const auto fp = ParseHex(hex_fingerprint);
    KeyOriginInfo origin;
    std::copy_n(fp.begin(), std::min<size_t>(fp.size(), 4), origin.fingerprint.begin());
    origin.path = {84u | 0x80000000u, 1u | 0x80000000u, 0u | 0x80000000u, 0u, 0u};
    CPubKey dummy_key{ParseHex("02c97dc3f4420402e01a113984311bf4a1b8de376cac0bdcfaf1b3ac81f13433c7")};
    if (taproot) {
        psbt.inputs[0].m_tap_bip32_paths.emplace(XOnlyPubKey{dummy_key}, std::pair{std::set<uint256>{}, std::move(origin)});
    } else {
        psbt.inputs[0].hd_keypaths.emplace(dummy_key, std::move(origin));
    }
    return psbt;
}

std::string EncodePsbtBase64(const PartiallySignedTransaction& psbt)
{
    DataStream ss{};
    ss << psbt;
    return EncodeBase64(ss.str());
}
} // namespace

class WalletSigningTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void cancelTokenTerminatesBlockedSubprocessCleanly()
    {
        const QString python = QStandardPaths::findExecutable(QStringLiteral("python3"));
        if (python.isEmpty()) QSKIP("python3 unavailable");
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString pid_file = dir.filePath(QStringLiteral("child.json"));
        const QString script = WritePythonScript(dir, QStringLiteral("sleep_signer.py"), R"py(
import json, os, subprocess, sys, time
grandchild = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(60)"])
partial = sys.argv[1] + ".partial"
with open(partial, "w", encoding="utf8") as f:
    json.dump({"pid": os.getpid(), "grandchild_pid": grandchild.pid}, f)
    f.flush()
os.replace(partial, sys.argv[1])
time.sleep(60)
)py");
        QVERIFY(!script.isEmpty());

        auto cancel = std::make_shared<walletsigning::CancelToken>();
        auto future = std::async(std::launch::async, [&] {
            return walletsigning::RunCommandLine(
                {python.toStdString(), script.toStdString(), pid_file.toStdString()}, "", cancel);
        });

        QVERIFY(QTest::qWaitFor([&] { return QFile::exists(pid_file); }, 5000));

        QFile f{pid_file};
        QVERIFY(f.open(QIODevice::ReadOnly));
        const QJsonObject info = QJsonDocument::fromJson(f.readAll()).object();
        const qint64 pid = info.value(QStringLiteral("pid")).toInteger();
        const qint64 grandchild_pid = info.value(QStringLiteral("grandchild_pid")).toInteger();
        QVERIFY(pid > 0);
        QVERIFY(grandchild_pid > 0);

        const auto started_cancel = std::chrono::steady_clock::now();
        cancel->cancel();
        QCOMPARE(future.wait_for(5s), std::future_status::ready);
        const auto elapsed = std::chrono::steady_clock::now() - started_cancel;
        const auto result = future.get();
        QCOMPARE(result.status, walletsigning::SubprocessStatus::Cancelled);
        QVERIFY(elapsed < 5s);
#ifndef _WIN32
        // Child must be terminated and reaped (no zombie / orphan), and its process group killed.
        QVERIFY(kill(static_cast<pid_t>(pid), 0) != 0 && errno == ESRCH);
        QVERIFY(QTest::qWaitFor([&] {
            return kill(static_cast<pid_t>(grandchild_pid), 0) != 0 && errno == ESRCH;
        }, 2000));
#endif
    }

    void runCommandLineHandlesErrorsLimitsStdinAndPreCancel()
    {
        const QString python = QStandardPaths::findExecutable(QStringLiteral("python3"));
        if (python.isEmpty()) QSKIP("python3 unavailable");
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        // 1. Pre-cancelled token returns Cancelled immediately without spawning.
        {
            auto cancel = std::make_shared<walletsigning::CancelToken>();
            cancel->cancel();
            const auto started = std::chrono::steady_clock::now();
            const auto res = walletsigning::RunCommandLine(
                {python.toStdString(), "-c", "import time; time.sleep(60)"}, "", cancel);
            QCOMPARE(res.status, walletsigning::SubprocessStatus::Cancelled);
            QVERIFY(std::chrono::steady_clock::now() - started < 2s);
        }

        // 2. Nonexistent executable -> SpawnFailed.
        {
            const auto res = walletsigning::RunCommandLine({"/definitely/nonexistent/signer-binary-12345"}, "");
            QCOMPARE(res.status, walletsigning::SubprocessStatus::SpawnFailed);
            QVERIFY(!res.error.empty());
        }

        // 3. Non-zero exit captures exit code and first stderr line.
        {
            const QString script = WritePythonScript(dir, QStringLiteral("nonzero.py"), R"py(
import sys
sys.stderr.write("first stderr line\nsecond stderr line\n")
sys.exit(7)
)py");
            const auto res = walletsigning::RunCommandLine({python.toStdString(), script.toStdString()}, "");
            QCOMPARE(res.status, walletsigning::SubprocessStatus::NonZeroExit);
            QCOMPARE(res.exit_code, 7);
            QVERIFY(res.error.find("returned 7") != std::string::npos);
            QVERIFY(res.error.find("first stderr line") != std::string::npos);
        }

        // 4. Output exceeding MAX_SUBPROCESS_OUTPUT_BYTES -> OutputTooLarge and child terminated cleanly.
        {
            const QString script = WritePythonScript(dir, QStringLiteral("huge_out.py"), R"py(
import sys
chunk = "x" * (1024 * 1024)
for _ in range(20):
    sys.stdout.write(chunk)
    sys.stdout.flush()
)py");
            const auto res = walletsigning::RunCommandLine({python.toStdString(), script.toStdString()}, "");
            QCOMPARE(res.status, walletsigning::SubprocessStatus::OutputTooLarge);
            QVERIFY(!res.error.empty());
        }

        // 5. Large stdin (~256 KiB) transfers intact, and early-exiting child does not crash via SIGPIPE.
        {
            const std::string big_stdin(256 * 1024, 'A');
            const QString echo_len = WritePythonScript(dir, QStringLiteral("stdin_len.py"), R"py(
import json, sys
print(json.dumps({"len": len(sys.stdin.read())}))
)py");
            const auto res = walletsigning::RunCommandLine({python.toStdString(), echo_len.toStdString()}, big_stdin);
            QCOMPARE(res.status, walletsigning::SubprocessStatus::Ok);
            QCOMPARE(res.stdout_line, std::string{"{\"len\": 262144}"});

            const QString early_exit = WritePythonScript(dir, QStringLiteral("early_exit.py"), R"py(
import sys
print("ok")
sys.exit(0)
)py");
            const auto pipe_res = walletsigning::RunCommandLine({python.toStdString(), early_exit.toStdString()}, big_stdin);
            QCOMPARE(pipe_res.status, walletsigning::SubprocessStatus::Ok);
            QCOMPARE(pipe_res.stdout_line, std::string{"ok"});
        }

        // 6. Child closing stdout/stderr then hanging before exit is still cancelable during final waitpid.
        {
            const QString pid_file = dir.filePath(QStringLiteral("closed_stdio.pid"));
            const QString script = WritePythonScript(dir, QStringLiteral("close_stdio_hang.py"), R"py(
import os, sys, time
sys.stdout.flush()
sys.stderr.flush()
os.close(1)
os.close(2)
partial = sys.argv[1] + ".partial"
with open(partial, "w", encoding="utf8") as f:
    f.write(str(os.getpid()))
    f.flush()
os.replace(partial, sys.argv[1])
time.sleep(60)
)py");
            auto cancel = std::make_shared<walletsigning::CancelToken>();
            auto future = std::async(std::launch::async, [&] {
                return walletsigning::RunCommandLine(
                    {python.toStdString(), script.toStdString(), pid_file.toStdString()}, "", cancel);
            });
            QVERIFY(QTest::qWaitFor([&] { return QFile::exists(pid_file); }, 5000));
            cancel->cancel();
            QCOMPARE(future.wait_for(5s), std::future_status::ready);
            const auto res = future.get();
            QCOMPARE(res.status, walletsigning::SubprocessStatus::Cancelled);
        }
    }

    void enumerateSignersMatchesCoreRules()
    {
        const QString python = QStandardPaths::findExecutable(QStringLiteral("python3"));
        if (python.isEmpty()) QSKIP("python3 unavailable");
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        // 1. Unconfigured (empty and whitespace-only)
        {
            const auto res = walletsigning::EnumerateSigners("");
            QVERIFY(!res.ok);
            QVERIFY(res.not_configured);

            const auto ws = walletsigning::EnumerateSigners("   \t  ");
            QVERIFY(!ws.ok);
            QVERIFY(ws.not_configured);
        }

        // 2. Valid devices with case-insensitive duplicate fingerprint deduplication (canonical lowercase)
        const QString ok_script = WritePythonScript(dir, QStringLiteral("enum_ok.py"), R"py(
import json
print(json.dumps([
    {"fingerprint": "00000001", "model": "trezor_t"},
    {"fingerprint": "00000001", "model": "duplicate_ignored"},
    {"fingerprint": "AbCdEf12", "model": "coldcard"},
    {"fingerprint": "abcdef12", "model": "mixed_case_duplicate_ignored"},
]))
)py");
        {
            const auto cmd = python.toStdString() + " " + ok_script.toStdString();
            const auto res = walletsigning::EnumerateSigners(cmd);
            QVERIFY2(res.ok, res.error.c_str());
            QCOMPARE(res.signers.size(), size_t{2});
            QCOMPARE(res.signers[0].fingerprint, std::string{"00000001"});
            QCOMPARE(res.signers[0].name, std::string{"trezor_t"});
            QCOMPARE(res.signers[1].fingerprint, std::string{"abcdef12"});
            QCOMPARE(res.signers[1].name, std::string{"coldcard"});
        }

        // 3. Signer error objects (including non-integer / out-of-range JSON codes and non-string errors)
        const QString err_script = WritePythonScript(dir, QStringLiteral("enum_err.py"), R"py(
import json
print(json.dumps([{"error": "Unlock device first", "needs_pin_sent": True, "code": 1.5}]))
)py");
        {
            const auto res = walletsigning::EnumerateSigners(python.toStdString() + " " + err_script.toStdString());
            QVERIFY(!res.ok);
            QVERIFY(!res.invalid_response);
            QVERIFY(res.error.find("Unlock device first") != std::string::npos);
        }

        const QString overflow_code_script = WritePythonScript(dir, QStringLiteral("enum_overflow.py"), R"py(
print('[{"error": "Overflow code", "code": 99999999999999999999999}]')
)py");
        {
            const auto res = walletsigning::EnumerateSigners(python.toStdString() + " " + overflow_code_script.toStdString());
            QVERIFY(!res.ok);
            QVERIFY(!res.invalid_response);
            QVERIFY(res.error.find("Overflow code") != std::string::npos);
        }

        const QString non_string_err = WritePythonScript(dir, QStringLiteral("enum_non_str_err.py"), R"py(
import json
print(json.dumps([{"error": 42}]))
)py");
        {
            const auto res = walletsigning::EnumerateSigners(python.toStdString() + " " + non_string_err.toStdString());
            QVERIFY(!res.ok);
            QVERIFY(!res.invalid_response);
            QVERIFY(res.error.find("error") != std::string::npos);
        }

        // 4. Invalid responses: non-array JSON, missing fingerprint, and invalid fingerprint
        QVERIFY(walletsigning::IsValidFingerprint("00000001"));
        QVERIFY(walletsigning::IsValidFingerprint("AbCdEf12"));
        QVERIFY(!walletsigning::IsValidFingerprint("nothex!"));
        QVERIFY(!walletsigning::IsValidFingerprint("0000001"));
        QVERIFY(!walletsigning::IsValidFingerprint("000000001"));

        const QString non_array = WritePythonScript(dir, QStringLiteral("enum_non_array.py"), R"py(
import json
print(json.dumps({"signers": []}))
)py");
        {
            const auto res = walletsigning::EnumerateSigners(python.toStdString() + " " + non_array.toStdString());
            QVERIFY(!res.ok);
            QVERIFY(res.invalid_response);
        }

        const QString missing_fp = WritePythonScript(dir, QStringLiteral("enum_missing_fp.py"), R"py(
import json
print(json.dumps([{"model": "no_fp"}]))
)py");
        {
            const auto res = walletsigning::EnumerateSigners(python.toStdString() + " " + missing_fp.toStdString());
            QVERIFY(!res.ok);
            QVERIFY(res.invalid_response);
        }

        const QString bad_fp = WritePythonScript(dir, QStringLiteral("enum_bad_fp.py"), R"py(
import json
print(json.dumps([{"fingerprint": "nothex!", "model": "bad"}]))
)py");
        {
            const auto res = walletsigning::EnumerateSigners(python.toStdString() + " " + bad_fp.toStdString());
            QVERIFY(!res.ok);
            QVERIFY(res.invalid_response);
            QVERIFY(res.error.find("8 hex characters") != std::string::npos);
        }
    }

    void signExternalPsbtEnforcesSameTransactionAndFingerprint()
    {
        const ECC_Context ecc{};
        const QString python = QStandardPaths::findExecutable(QStringLiteral("python3"));
        if (python.isEmpty()) QSKIP("python3 unavailable");
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        const PartiallySignedTransaction original = MakeUnsignedPsbtWithFingerprint("00000001");
        const PartiallySignedTransaction taproot_original = MakeUnsignedPsbtWithFingerprint("00000001", /*taproot=*/true);
        PartiallySignedTransaction altered = original;
        altered.outputs[0].amount = altered.outputs[0].amount - 1000;
        const std::string altered_b64 = EncodePsbtBase64(altered);
        const std::string original_b64 = EncodePsbtBase64(original);
        const std::string taproot_b64 = EncodePsbtBase64(taproot_original);

        const QString mode_file = dir.filePath(QStringLiteral("mode.txt"));
        const QString script = WritePythonScript(dir, QStringLiteral("mock_sign.py"), R"py(
import json, sys
mode_path = sys.argv[1]
with open(mode_path, encoding="utf8") as f:
    cfg = json.load(f)
args = sys.argv[2:]
if "--stdin" in args:
    args.extend(sys.stdin.read().split())
if "enumerate" in args:
    print(json.dumps(cfg["devices"]))
elif "signtx" in args:
    if "raw_reply" in cfg:
        print(cfg["raw_reply"])
    else:
        print(json.dumps(cfg["sign_reply"]))
)py");
        const auto write_cfg = [&](const QByteArray& json) {
            QFile f{mode_file};
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            f.write(json);
            f.close();
        };
        const std::string cmd = python.toStdString() + " " + script.toStdString() + " " + mode_file.toStdString();

        // 1. 0 devices -> NotFound
        write_cfg(R"({"devices":[]})");
        {
            const auto res = walletsigning::SignExternalPsbt(cmd, "regtest", original);
            QCOMPARE(res.status, walletsigning::ExternalSignStatus::NotFound);
        }

        // 2. >1 devices -> NotFound
        write_cfg(R"({"devices":[{"fingerprint":"00000001","model":"a"},{"fingerprint":"00000002","model":"b"}]})");
        {
            const auto res = walletsigning::SignExternalPsbt(cmd, "regtest", original);
            QCOMPARE(res.status, walletsigning::ExternalSignStatus::NotFound);
        }

        // 3. Mismatched fingerprint -> Failed (never spawns signtx)
        write_cfg(R"({"devices":[{"fingerprint":"deadbeef","model":"other"}]})");
        {
            const auto res = walletsigning::SignExternalPsbt(cmd, "regtest", original);
            QCOMPARE(res.status, walletsigning::ExternalSignStatus::Failed);
            QVERIFY(res.error.find("does not match") != std::string::npos);
        }

        // 4. Hostile substituted transaction -> ChangedTx (stricter than Core)
        write_cfg(QByteArray{"{\"devices\":[{\"fingerprint\":\"00000001\",\"model\":\"t\"}],\"sign_reply\":{\"psbt\":\""}
                  + QByteArray::fromStdString(altered_b64) + "\"}}");
        {
            const auto res = walletsigning::SignExternalPsbt(cmd, "regtest", original);
            QCOMPARE(res.status, walletsigning::ExternalSignStatus::ChangedTx);
            QVERIFY(!res.psbt.has_value());
        }

        // 5. Matching PSBT -> Ok (both BIP32 hd_keypaths and Taproot m_tap_bip32_paths)
        write_cfg(QByteArray{"{\"devices\":[{\"fingerprint\":\"00000001\",\"model\":\"t\"}],\"sign_reply\":{\"psbt\":\""}
                  + QByteArray::fromStdString(original_b64) + "\"}}");
        {
            const auto res = walletsigning::SignExternalPsbt(cmd, "regtest", original);
            QCOMPARE(res.status, walletsigning::ExternalSignStatus::Ok);
            QVERIFY(res.psbt.has_value());
        }
        write_cfg(QByteArray{"{\"devices\":[{\"fingerprint\":\"00000001\",\"model\":\"t\"}],\"sign_reply\":{\"psbt\":\""}
                  + QByteArray::fromStdString(taproot_b64) + "\"}}");
        {
            const auto res = walletsigning::SignExternalPsbt(cmd, "regtest", taproot_original);
            QCOMPARE(res.status, walletsigning::ExternalSignStatus::Ok);
            QVERIFY(res.psbt.has_value());
        }

        // 6. signtx error, missing psbt field, invalid base64, and malformed JSON -> Failed
        write_cfg(R"({"devices":[{"fingerprint":"00000001","model":"t"}],"sign_reply":{"error":"User rejected on device"}})");
        {
            const auto res = walletsigning::SignExternalPsbt(cmd, "regtest", original);
            QCOMPARE(res.status, walletsigning::ExternalSignStatus::Failed);
            QVERIFY(res.error.find("User rejected on device") != std::string::npos);
        }
        write_cfg(R"({"devices":[{"fingerprint":"00000001","model":"t"}],"sign_reply":{"unexpected":true}})");
        {
            const auto res = walletsigning::SignExternalPsbt(cmd, "regtest", original);
            QCOMPARE(res.status, walletsigning::ExternalSignStatus::Failed);
            QVERIFY(res.error.find("Unexpected result") != std::string::npos);
        }
        write_cfg(R"({"devices":[{"fingerprint":"00000001","model":"t"}],"sign_reply":{"psbt":"not-valid-base64!!!"}})");
        {
            const auto res = walletsigning::SignExternalPsbt(cmd, "regtest", original);
            QCOMPARE(res.status, walletsigning::ExternalSignStatus::Failed);
            QVERIFY(res.error.find("TX decode failed") != std::string::npos);
        }
        write_cfg("{\"devices\":[{\"fingerprint\":\"00000001\",\"model\":\"t\"}],\"raw_reply\":\"{malformed json\"}");
        {
            const auto res = walletsigning::SignExternalPsbt(cmd, "regtest", original);
            QCOMPARE(res.status, walletsigning::ExternalSignStatus::Failed);
            QVERIFY(res.error.find("Unable to parse JSON") != std::string::npos);
        }
    }
};

BITCOINQML_REGISTER_QT_TEST(WalletSigningTests)
#include <test_walletsigning.moc>
