#!/usr/bin/env python3
# Copyright (c) 2026 The Bitcoin Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Tour the user-facing screens and screenshot each one.

The tour runs the scenes in qml_tour_route.py. Each scene starts its own GUI
with the fixture it needs: onboarding before the node starts, a wallet with
history and a second node, an empty profile, node-only mode, a syncing and
paused node, a startup that fails, an external signer and a legacy wallet to
migrate. Each stop navigates through the GUI, waits for the objects it names,
saves a screenshot and checks that:

  - the expected objects are visible;
  - the GUI wrote no unexpected warnings while the stop ran;
  - the screenshot is not blank (one colour covering almost all of it).

At the end of a scene the GUI must exit cleanly, unless the scene is about an
error. Unallowed cut-off texts, layout issues, and per-stop check() assertions
fail stops by default; pass --allow-visual-issues to list visual audit items
for review only.

Each variant (theme, language, text size, window size) runs every scene. The
output directory holds one folder of screenshots per variant, manifest.json
describing every stop, and index.html, a contact sheet.

Usage:
  qml_tour.py [--out DIR] [--variants default,light,rtl,large-text,minimum|all]
              [--stops GLOB] [--allow-visual-issues] [--list]
"""

import argparse
from dataclasses import dataclass, field
from datetime import datetime, timezone
from fnmatch import fnmatchcase
import html
import json
import os
from pathlib import Path
import subprocess
import sys
import threading
import time
import traceback

from qml_process_checks import unexpected_gui_stderr
from qml_wallet_test_lib import WalletFlowHarness, rpc_call
import qml_tour_route as route

# A screenshot where one colour covers more of the window than this is blank;
# a stop marked sparse shows a mostly empty screen by design.
BLANK_DOMINANT_FRACTION = 0.985
SPARSE_DOMINANT_FRACTION = 0.999


@dataclass(frozen=True)
class Variant:
    name: str
    description: str
    theme: str = ""            # "light" or "dark"; empty keeps the default
    language: str = ""         # language code; empty keeps English
    text_scale: float = 0.0    # one of Theme.textScales; 0 keeps the default
    size: tuple = (1280, 800)


VARIANTS = {
    "default": Variant("default", "Default dark theme, English, default text size, 1280x800"),
    "light": Variant("light", "Light theme", theme="light"),
    "rtl": Variant("rtl", "Arabic, right-to-left layout", language="ar"),
    "large-text": Variant("large-text", "Largest text size", text_scale=1.3),
    "minimum": Variant("minimum", "Minimum window size", size=(760, 625)),
}
TEXT_SCALES = [0.85, 0.9, 0.95, 1, 1.1, 1.2, 1.3]


@dataclass
class StopResult:
    stop: route.Stop
    scene: str
    status: str = "pending"
    image: str = ""
    error: str = ""
    warnings: list = field(default_factory=list)
    truncated: list = field(default_factory=list)
    layout_issues: list = field(default_factory=list)
    image_stats: dict = field(default_factory=dict)
    failure_image: str = ""
    seconds: float = 0.0


class OutputReader:
    """Reads a GUI pipe on a thread, so the process never blocks on it and
    each stop can tell which lines it caused."""

    def __init__(self, pipe):
        self.lines = []
        self._lock = threading.Lock()
        self._thread = threading.Thread(target=self._run, args=(pipe,), daemon=True)
        self._thread.start()

    def _run(self, pipe):
        for raw in iter(pipe.readline, b""):
            with self._lock:
                self.lines.append(raw.decode("utf-8", errors="replace"))

    def mark(self):
        with self._lock:
            return len(self.lines)

    def since(self, mark):
        with self._lock:
            return "".join(self.lines[mark:])

    def join(self, timeout=5):
        self._thread.join(timeout)


class TourSession:
    """One scene's processes and fixture, as its stops see them."""

    def __init__(self, harness, variant, scene, out_dir):
        self.harness = harness
        self.variant = variant
        self.scene = scene
        self.out_dir = out_dir
        self.data = {}
        self.stderr = None
        self.stdout = None

    @property
    def gui(self):
        return self.harness.driver

    def rpc(self, method, params=None, wallet=None, node="gui"):
        port = self.harness.gui_rpc_port if node == "gui" else self.harness.source_rpc_port
        return rpc_call(port, method, params, wallet=wallet)

    def launch(self, extra_args=(), positional=(), start_onboarded=True, reset_gui_settings=False, cwd=None):
        """Start the scene's GUI. A scene without Display settings to change
        gets its appearance written before the GUI starts. Positional
        arguments, such as payment URIs, come last: options after them are
        not parsed."""
        args = list(self.scene.gui_args) + list(extra_args)
        if self.scene.appearance == "seeded":
            seed_appearance(self.harness, self.variant)
            if self.variant.language:
                args.append(f"-lang={self.variant.language}")
        self.harness.start_gui(reset_gui_settings=reset_gui_settings, start_onboarded=start_onboarded,
                               extra_args=args + list(positional), cwd=cwd)
        process = self.harness.gui_process
        self.stderr = OutputReader(process.stderr)
        self.stdout = OutputReader(process.stdout)

    def stop_gui(self):
        process = self.harness.gui_process
        self.harness.stop_gui()
        if self.stderr:
            self.stderr.join()
        return process.returncode if process else 0

    def wait_until(self, predicate, description, timeout=30):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if predicate():
                return
            time.sleep(0.1)
        raise AssertionError(f"Timed out waiting for {description}")

    def resize(self):
        name = self.scene.window
        if name and self.gui.object_exists(name):
            self.gui.set_property(name, "width", self.variant.size[0])
            self.gui.set_property(name, "height", self.variant.size[1])


def seed_appearance(harness, variant):
    """Write the shared appearance settings the GUI reads at startup."""
    values = {}
    if variant.theme:
        values["palette"] = f"core-{variant.theme}"
    if variant.text_scale:
        values["textScale"] = str(variant.text_scale)
    if not values:
        return
    directory = Path(harness.config_home) / "BitcoinCore"
    directory.mkdir(parents=True, exist_ok=True)
    lines = ["[General]"] + [f"{key}={value}" for key, value in values.items()]
    (directory / "BitcoinCore-App-global.ini").write_text("\n".join(lines) + "\n", encoding="utf8")


def apply_variant_through_settings(session):
    """Change appearance through the Display settings, as a user would."""
    variant = session.variant
    gui = session.gui
    session.resize()
    if not (variant.theme or variant.language or variant.text_scale):
        return
    route.open_settings(session, "display")
    gui.wait_for_page("displaySettingsPage")
    if variant.theme:
        option = f"displayThemePickerOption_{['light', 'dark'].index(variant.theme)}"
        # Settings stay read-only while an earlier change is saved.
        gui.wait_for_property(option, "enabled", True, timeout_ms=30000)
        gui.click(option)
    if variant.text_scale:
        gui.set_property("displayTextSizeSlider", "value", TEXT_SCALES.index(variant.text_scale))
        gui.invoke("displayTextSizeSlider", "moved")
    if variant.language:
        gui.click("displayLanguageRow")
        gui.wait_for_page("settingsLanguagePage")
        gui.wait_for_page(f"language_{variant.language}")
        gui.click(f"language_{variant.language}")
        gui.settle()
        route.reset_settings_section("display")(session)
    route.close_settings(session)


def screenshot(session, stop, index, result):
    gui = session.gui
    image_name = f"{index:03d}-{stop.area}-{stop.id}.png"
    shot = gui.save_screenshot(str(session.out_dir / session.variant.name / image_name))
    result.image = f"{session.variant.name}/{image_name}"
    result.image_stats = {key: shot[key] for key in ("width", "height", "sampledColors", "dominantFraction")}
    result.truncated = [text for text in gui.truncated_texts() if not stop.allows_truncation(text)]
    result.layout_issues = [issue for issue in gui.layout_issues() if not stop.allows_layout_issue(issue)]
    return shot


def stop_warnings(session, stop, mark):
    lines = unexpected_gui_stderr(session.stderr.since(mark), socket_path=session.harness.socket_path)
    return [line for line in lines if not any(expected in line for expected in stop.expected_warnings)]


def run_stop(session, stop, index, result, *, allow_visual_issues=False):
    gui = session.gui
    mark = session.stderr.mark()
    started = time.monotonic()
    try:
        stop.go(session)
        for name in stop.expect:
            gui.wait_for_property(name, "visible", True, timeout_ms=15000)
        gui.settle(timeout_ms=10000)
        shot = screenshot(session, stop, index, result)
        problems = []
        if shot["dominantFraction"] > (SPARSE_DOMINANT_FRACTION if stop.sparse else BLANK_DOMINANT_FRACTION):
            problems.append(f"screenshot is blank: one colour covers {shot['dominantFraction']:.1%}")
        if not allow_visual_issues:
            if result.truncated:
                first = result.truncated[0]
                problems.append(
                    f"{len(result.truncated)} unallowed cut-off text(s): {first['location']} ({first['text']!r})"
                )
            if result.layout_issues:
                first = result.layout_issues[0]
                problems.append(
                    f"{len(result.layout_issues)} unallowed layout issue(s): {first['kind']} at {first['location']}"
                )
        try:
            stop.check(session)
        except AssertionError as check_err:
            problems.append(f"check failed: {check_err}")
        stop.leave(session)
        if not stop.ends_process:
            gui.settle(timeout_ms=10000)
        result.warnings = stop_warnings(session, stop, mark)
        if result.warnings:
            problems.append(f"{len(result.warnings)} unexpected GUI warning(s)")
        result.status = "failed" if problems else "passed"
        result.error = "; ".join(problems)
    except Exception as error:  # Recorded per stop; the tour goes on.
        result.status = "failed"
        result.error = f"{type(error).__name__}: {error}"
        result.warnings = stop_warnings(session, stop, mark)
        traceback.print_exc()
        try:
            if not result.image:
                screenshot(session, stop, index, result)
            else:
                # The stop failed after its screenshot: show where it got stuck.
                name = f"{index:03d}-{stop.area}-{stop.id}-failed.png"
                gui.save_screenshot(str(session.out_dir / session.variant.name / name))
                result.failure_image = f"{session.variant.name}/{name}"
        except Exception:
            pass
    result.seconds = round(time.monotonic() - started, 2)
    print(f"[{'PASS' if result.status == 'passed' else 'FAIL'}] {session.variant.name} {index:03d} "
          f"{stop.area}/{stop.id} {result.error}", flush=True)
    return result.status == "passed"


def selected(stop, patterns):
    return any(fnmatchcase(f"{stop.area}/{stop.id}", pattern) for pattern in patterns)


def check_exit(session, results):
    """The GUI must shut down cleanly at the end of a scene."""
    scene = session.scene
    if session.harness.gui_process is None or scene.exits_with_error:
        return
    mark = session.stderr.mark()
    returncode = session.stop_gui()
    warnings = unexpected_gui_stderr(session.stderr.since(mark), socket_path=session.harness.socket_path)
    if returncode != 0 or warnings:
        ending = StopResult(route.Stop("exit", scene.name, f"{scene.title}: clean exit", route.nothing), scene.name)
        ending.status = "failed"
        ending.error = f"exit status {returncode}" if returncode else "unexpected warnings at shutdown"
        ending.warnings = warnings
        results.append(ending)


def run_scene(scene, variant, out_dir, patterns, first_index, *, allow_visual_issues=False):
    """Run one scene's selected stops on a fresh fixture."""
    stops = [(first_index + offset, stop) for offset, stop in enumerate(scene.stops) if selected(stop, patterns)]
    if not stops:
        return []
    skip = scene.requires() if scene.requires else None
    if skip:
        print(f"[SKIP] {variant.name} scene {scene.name}: {skip}", flush=True)
        return [StopResult(stop, scene.name, status="skipped", error=skip) for _, stop in stops]
    print(f"--- {variant.name} scene {scene.name}: {scene.title}", flush=True)
    harness = WalletFlowHarness(f"qml_tour_{variant.name}_{scene.name}".replace("-", "_"))
    session = TourSession(harness, variant, scene, out_dir)
    results = []
    try:
        try:
            scene.build(session)
            if scene.appearance == "ui":
                apply_variant_through_settings(session)
            else:
                session.resize()
        except Exception as error:
            traceback.print_exc()
            process = harness.gui_process
            if process is not None and process.poll() is not None and session.stderr is None and process.stderr:
                print("GUI stderr:\n" + process.stderr.read().decode("utf-8", errors="replace"), flush=True)
            return [StopResult(stop, scene.name, status="failed", error=f"scene setup failed: {type(error).__name__}: {error}")
                    for _, stop in stops]
        # A scene's stops can depend on earlier ones; a selection still runs them in order.
        for position, (index, stop) in enumerate(stops):
            result = StopResult(stop, scene.name)
            results.append(result)
            passed = run_stop(session, stop, index, result, allow_visual_issues=allow_visual_issues)
            if stop.ends_process:
                break
            if not passed:
                try:
                    session.stop_gui()
                    scene.restart(session)
                    session.resize()
                except Exception as error:
                    traceback.print_exc()
                    results += [StopResult(rest, scene.name, status="failed", error=f"restart failed: {error}")
                                for _, rest in stops[position + 1:]]
                    return results
        check_exit(session, results)
    finally:
        for cleanup in session.data.get("cleanups", []):
            cleanup()
        harness.stop_gui()
        harness.stop()
    return results


def run_variant(variant, out_dir, patterns, *, allow_visual_issues=False):
    results = []
    index = 1
    for scene in route.SCENES:
        results += run_scene(scene, variant, out_dir, patterns, index, allow_visual_issues=allow_visual_issues)
        index += len(scene.stops)
    return results


def write_report(out_dir, runs):
    revision = subprocess.run(["git", "rev-parse", "--short=11", "HEAD"], cwd=Path(__file__).parent,
                              capture_output=True, text=True, check=False).stdout.strip()
    manifest = {"revision": revision, "created": datetime.now(timezone.utc).isoformat(timespec="seconds"), "variants": []}
    for variant, results in runs:
        manifest["variants"].append({
            "name": variant.name,
            "description": variant.description,
            "stops": [{
                "scene": r.scene, "area": r.stop.area, "id": r.stop.id, "title": r.stop.title, "status": r.status,
                "image": r.image, "error": r.error, "warnings": r.warnings, "truncated": r.truncated,
                "layoutIssues": r.layout_issues,
                "imageStats": r.image_stats, "failureImage": r.failure_image, "seconds": r.seconds,
            } for r in results],
        })
    (out_dir / "manifest.json").write_text(json.dumps(manifest, indent=2), encoding="utf8")

    parts = [
        "<!doctype html><meta charset='utf-8'><title>Bitcoin Core App tour</title>",
        "<style>body{font-family:sans-serif;margin:24px;background:#f4f4f4}"
        "section{margin-bottom:40px}.grid{display:flex;flex-wrap:wrap;gap:16px}"
        "figure{margin:0;width:340px;background:#fff;padding:8px;border-radius:6px;box-shadow:0 1px 3px #0002}"
        "figure.failed{outline:3px solid #c62828}figure.skipped{opacity:.5}img{width:100%;display:block}"
        "figcaption{font-size:13px;margin-top:6px}.error{color:#c62828}.note{color:#8a6d00}</style>",
        f"<h1>Bitcoin Core App tour</h1><p>Revision {html.escape(revision)}, {html.escape(manifest['created'])}</p>",
    ]
    for variant in manifest["variants"]:
        counts = {status: sum(1 for s in variant["stops"] if s["status"] == status) for status in ("passed", "failed", "skipped")}
        parts.append(f"<section><h2>{html.escape(variant['name'])}</h2><p>{html.escape(variant['description'])}. "
                     f"{counts['passed']} passed, {counts['failed']} failed, {counts['skipped']} skipped.</p>")
        area = None
        for stop in variant["stops"]:
            if stop["area"] != area:
                if area is not None:
                    parts.append("</div>")
                area = stop["area"]
                parts.append(f"<h3>{html.escape(area)}</h3><div class='grid'>")
            image = (f"<a href='{html.escape(stop['image'])}'><img loading='lazy' src='{html.escape(stop['image'])}'></a>"
                     if stop["image"] else "")
            notes = f"<div class='error'>{html.escape(stop['error'])}</div>" if stop["error"] else ""
            if stop["failureImage"]:
                notes += f"<div class='error'><a href='{html.escape(stop['failureImage'])}'>where it failed</a></div>"
            if stop["truncated"]:
                notes += f"<div class='note'>{len(stop['truncated'])} cut-off text(s)</div>"
            if stop["layoutIssues"]:
                notes += f"<div class='note'>{len(stop['layoutIssues'])} layout issue(s)</div>"
            parts.append(f"<figure class='{stop['status']}'>{image}<figcaption><b>{html.escape(stop['title'])}</b>"
                         f"<br><code>{html.escape(stop['area'])}/{html.escape(stop['id'])}</code>{notes}</figcaption></figure>")
        if area is not None:
            parts.append("</div>")
        parts.append("</section>")
    (out_dir / "index.html").write_text("\n".join(parts), encoding="utf8")
    return manifest


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    default_out = Path(os.environ.get("QML_TEST_ARTIFACTS", Path(__file__).resolve().parents[2] / "build/test-artifacts")) / "qml-tour"
    parser.add_argument("--out", type=Path, default=default_out, help=f"output directory (default {default_out})")
    parser.add_argument("--variants", default="default", help=f"comma-separated: {', '.join(VARIANTS)}, or all")
    parser.add_argument("--stops", default="*", help="comma-separated area/id globs, for example 'wallet/*,settings/display'")
    parser.add_argument("--allow-visual-issues", action="store_true",
                        help="list unallowed cut-off texts and layout issues for review without failing stops")
    parser.add_argument("--list", action="store_true", help="list the scenes and stops and exit")
    options = parser.parse_args()

    if options.list:
        index = 1
        for scene in route.SCENES:
            print(f"{scene.name}: {scene.title}")
            for stop in scene.stops:
                print(f"  {index:03d} {stop.area}/{stop.id}: {stop.title}")
                index += 1
        return 0
    names = list(VARIANTS) if options.variants == "all" else [name.strip() for name in options.variants.split(",") if name.strip()]
    unknown = [name for name in names if name not in VARIANTS]
    if unknown:
        parser.error(f"unknown variant(s): {', '.join(unknown)}")
    patterns = [pattern.strip() for pattern in options.stops.split(",") if pattern.strip()]
    options.out.mkdir(parents=True, exist_ok=True)

    runs = []
    for name in names:
        print(f"=== Tour variant {name}: {VARIANTS[name].description}", flush=True)
        runs.append((VARIANTS[name], run_variant(VARIANTS[name], options.out, patterns,
                                                 allow_visual_issues=options.allow_visual_issues)))
    manifest = write_report(options.out, runs)
    stops = [(v["name"], s) for v in manifest["variants"] for s in v["stops"]]
    failed = [(name, s) for name, s in stops if s["status"] == "failed"]
    skipped = [(name, s) for name, s in stops if s["status"] == "skipped"]
    truncated = sum(len(s["truncated"]) for _, s in stops)
    layout_issues = sum(len(s["layoutIssues"]) for _, s in stops)
    print(f"Tour: {len(stops) - len(failed) - len(skipped)} of {len(stops)} stops passed, {len(skipped)} skipped, "
          f"{truncated} cut-off text(s) and {layout_issues} layout issue(s) listed for review.")
    print(f"Report: {options.out / 'index.html'}")
    for name, stop in skipped:
        print(f"  SKIPPED {name} {stop['area']}/{stop['id']}: {stop['error']}")
    for name, stop in failed:
        print(f"  FAILED {name} {stop['area']}/{stop['id']}: {stop['error']}")
    if not stops:
        print("No stops matched --stops.", file=sys.stderr)
        return 1
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
