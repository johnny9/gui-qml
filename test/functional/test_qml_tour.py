#!/usr/bin/env python3
# Copyright (c) 2026 The Bitcoin Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Regression checks for qml_tour route integrity and stop failure handling."""

import contextlib
import io
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest

import qml_tour
import qml_tour_route as route


class FakeStderr:
    def mark(self):
        return 0

    def since(self, _mark):
        return ""


class FakeGui:
    def __init__(self, *, truncated=(), layout_issues=()):
        self._truncated = list(truncated)
        self._layout_issues = list(layout_issues)

    def wait_for_property(self, _name, _prop, _value, timeout_ms=15000):
        return None

    def settle(self, timeout_ms=10000):
        return None

    def save_screenshot(self, _path):
        return {
            "width": 1280,
            "height": 800,
            "sampledColors": 128,
            "dominantFraction": 0.4,
        }

    def truncated_texts(self):
        return list(self._truncated)

    def layout_issues(self):
        return list(self._layout_issues)


def make_session(out_dir: Path, *, truncated=(), layout_issues=()):
    return SimpleNamespace(
        gui=FakeGui(truncated=truncated, layout_issues=layout_issues),
        stderr=FakeStderr(),
        harness=SimpleNamespace(socket_path="/tmp/fake-gui.sock"),
        out_dir=out_dir,
        variant=SimpleNamespace(name="default"),
    )


class TourRouteTests(unittest.TestCase):
    def test_scenes_and_stops_are_well_formed_and_unique(self):
        seen = set()
        self.assertTrue(route.SCENES)
        for scene in route.SCENES:
            with self.subTest(scene=scene.name):
                self.assertTrue(scene.name.strip())
                self.assertTrue(scene.stops)
            for stop in scene.stops:
                key = (stop.area, stop.id)
                with self.subTest(stop=f"{stop.area}/{stop.id}"):
                    self.assertNotIn(key, seen)
                    seen.add(key)
                    self.assertTrue(stop.area.strip())
                    self.assertTrue(stop.id.strip())
                    self.assertTrue(stop.title.strip())
                    self.assertTrue(callable(stop.go))
                    self.assertTrue(callable(stop.check))
                    self.assertTrue(callable(stop.leave))
                    self.assertIsInstance(stop.expect, tuple)
                    for name in stop.expect:
                        self.assertIsInstance(name, str)
                        self.assertTrue(name.strip())

    def test_known_sparse_stops_are_marked_sparse(self):
        stops = {
            f"{stop.area}/{stop.id}": stop
            for scene in route.SCENES
            for stop in scene.stops
        }
        for key in ("no-wallet/shell", "node-only/block-clock", "node-states/finding-peers", "node-states/paused"):
            with self.subTest(stop=key):
                self.assertIn(key, stops)
                self.assertTrue(stops[key].sparse)


class TourRunnerTests(unittest.TestCase):
    def _run(self, stop, *, truncated=(), layout_issues=(), allow_visual_issues=False):
        with tempfile.TemporaryDirectory() as tmp:
            session = make_session(Path(tmp), truncated=truncated, layout_issues=layout_issues)
            result = qml_tour.StopResult(stop, "unit")
            with contextlib.redirect_stdout(io.StringIO()):
                passed = qml_tour.run_stop(session, stop, 1, result, allow_visual_issues=allow_visual_issues)
            return passed, result

    def test_check_assertion_fails_stop_and_still_runs_leave(self):
        events = []

        def check(_session):
            events.append("check")
            raise AssertionError("boom")

        def leave(_session):
            events.append("leave")

        stop = route.Stop(area="unit", id="check-fail", title="Check fail", go=route.nothing, check=check, leave=leave)
        passed, result = self._run(stop)
        self.assertFalse(passed)
        self.assertEqual(result.status, "failed")
        self.assertIn("check failed: boom", result.error)
        self.assertEqual(events, ["check", "leave"])

    def test_unallowed_truncation_fails_by_default_and_passes_when_allowed(self):
        item = {"location": "foo/CoreText", "text": "Cut off"}
        strict_stop = route.Stop(area="unit", id="trunc", title="Trunc", go=route.nothing)
        passed, result = self._run(strict_stop, truncated=(item,))
        self.assertFalse(passed)
        self.assertEqual(result.status, "failed")
        self.assertIn("1 unallowed cut-off text(s)", result.error)

        allowed_stop = route.Stop(
            area="unit",
            id="trunc-ok",
            title="Trunc allowed",
            go=route.nothing,
            allowed_truncation=("foo/*",),
        )
        passed, result = self._run(allowed_stop, truncated=(item,))
        self.assertTrue(passed)
        self.assertEqual(result.status, "passed")

        passed, result = self._run(strict_stop, truncated=(item,), allow_visual_issues=True)
        self.assertTrue(passed)
        self.assertEqual(result.status, "passed")

    def test_unallowed_layout_issue_fails_by_default_and_passes_when_allowed(self):
        item = {"kind": "window_overflow", "location": "bar/CoreText"}
        strict_stop = route.Stop(area="unit", id="layout", title="Layout", go=route.nothing)
        passed, result = self._run(strict_stop, layout_issues=(item,))
        self.assertFalse(passed)
        self.assertEqual(result.status, "failed")
        self.assertIn("1 unallowed layout issue(s)", result.error)

        allowed_stop = route.Stop(
            area="unit",
            id="layout-ok",
            title="Layout allowed",
            go=route.nothing,
            allowed_layout_issues=("bar/*",),
        )
        passed, result = self._run(allowed_stop, layout_issues=(item,))
        self.assertTrue(passed)
        self.assertEqual(result.status, "passed")

        passed, result = self._run(strict_stop, layout_issues=(item,), allow_visual_issues=True)
        self.assertTrue(passed)
        self.assertEqual(result.status, "passed")


if __name__ == "__main__":
    unittest.main()
