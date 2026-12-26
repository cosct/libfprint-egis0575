#!/usr/bin/env python3
"""Offline EH575 verification statistics. See docs/eh575-acceptance.md for the schema."""

from __future__ import annotations

import argparse
import csv
import io
import json
import math
import re
import sys
import unittest
from collections import defaultdict
from pathlib import Path


GROUP = ("model", "build", "template_config", "policy", "condition")
ALIASES = {
    "template_id": "t", "enroll_session": "v", "enroll_subject": "s",
    "enroll_finger": "f", "session": "v", "subject": "s", "finger": "f",
    "attempt_id": "a", "press_id": "p",
}
HEADER = ["source", *GROUP, *ALIASES, "truth", "result"]
TRUTHS = ("genuine", "other_finger", "other_subject")
RESULTS = ("accept", "reject", "retry", "missing", "no_capture", "indeterminate")
Z95 = 1.959963984540054


class InputError(ValueError):
    """Only include schema information and row numbers in diagnostics."""


def valid_tag(value):
    return (isinstance(value, str) and re.fullmatch(r"[a-z0-9][a-z0-9._-]{0,63}", value)
            and value not in ("unknown", "none", "null", "na", "unspecified"))


def wilson95(errors, n):
    if not n:
        return None
    p = errors / n
    z2 = Z95 * Z95
    center = errors + z2 / 2
    radius = Z95 * math.sqrt(errors * (1 - p) + z2 / 4)
    return [0.0 if not errors else (center - radius) / (n + z2),
            1.0 if errors == n else (center + radius) / (n + z2)]


class Counts:
    def __init__(self):
        self.outcomes = dict.fromkeys(RESULTS, 0)
        self.templates = set()
        self.enrolled = set()
        self.probes = set()
        self.sessions = defaultdict(set)

    def add(self, row):
        result = row["result"]
        self.outcomes[result] += 1
        if result in ("accept", "reject"):
            self.templates.add(row["template_id"])
            self.enrolled.add((row["enroll_subject"], row["enroll_finger"]))
            self.probes.add((row["subject"], row["finger"]))
            self.sessions[row["subject"]].add(row["session"])

    def summary(self, truth):
        genuine = truth == "genuine"
        n = self.outcomes["accept"] + self.outcomes["reject"]
        errors = self.outcomes["reject" if genuine else "accept"]
        slots = sum(self.outcomes.values())
        sessions = [len(ids) for ids in self.sessions.values()]
        return {
            "metric": "FRR" if genuine else "FAR",
            "slots": slots, "outcomes": self.outcomes,
            "decisions": n, "errors": errors,
            "rate": errors / n if n else None, "ci95": wilson95(errors, n),
            "retry_rate": self.outcomes["retry"] / slots if slots else None,
            "decision_coverage": {
                "templates": len(self.templates),
                "enrolled_subjects": len({s for s, _ in self.enrolled}),
                "enrolled_fingers": len(self.enrolled),
                "probe_subjects": len(self.sessions), "probe_fingers": len(self.probes),
                "sessions": sum(sessions), "min_sessions_per_subject": min(sessions, default=0),
            },
        }


def read_attempts(stream):
    reader = csv.reader(stream, strict=True)
    if next(reader, None) != HEADER:
        raise InputError("expected CSV header: " + ",".join(HEADER))
    source = None
    groups = defaultdict(lambda: {truth: Counts() for truth in TRUTHS})
    seen = set()
    bindings = {}
    for fields in reader:
        where = f"CSV line {reader.line_num}: "
        if len(fields) != len(HEADER):
            raise InputError(where + "wrong number of fields")
        row = dict(zip(HEADER, fields))
        if row["source"] not in ("real", "synthetic") or source not in (None, row["source"]):
            raise InputError(where + "invalid or mixed source")
        source = row["source"]
        key = tuple(row[name] for name in GROUP)
        if not all(map(valid_tag, key)):
            raise InputError(where + "invalid group tag")
        if row["result"] not in RESULTS:
            raise InputError(where + "invalid result")
        for name, prefix in ALIASES.items():
            pattern = prefix + r"[1-9][0-9]{0,11}"
            if name == "press_id" and row["result"] == "missing":
                pattern = "-"
            if not re.fullmatch(pattern, row[name]):
                raise InputError(where + "invalid " + name)

        # The label must be present even when there is no observed decision.
        if row["enroll_subject"] != row["subject"]:
            expected = "other_subject"
        elif row["enroll_finger"] != row["finger"]:
            expected = "other_finger"
        else:
            expected = "genuine"
        if row["truth"] != expected:
            raise InputError(where + "missing or inconsistent truth label")

        # IDs have distinct prefixes. Never reuse a press, even across policies.
        for name in ("attempt_id", "press_id"):
            alias = row[name]
            if alias == "-":
                continue
            if alias in seen:
                raise InputError(where + "duplicate " + name)
            seen.add(alias)
        for name, binding in (
            ("enroll_session", ("enroll", row["model"], row["enroll_subject"])),
            ("session", ("verify", row["model"], row["subject"])),
            ("template_id", (row["model"], row["template_config"], row["enroll_session"],
                             row["enroll_subject"], row["enroll_finger"])),
        ):
            if bindings.setdefault(row[name], binding) != binding:
                raise InputError(where + "conflicting " + name)
        groups[key][row["truth"]].add(row)
    if not groups:
        raise InputError("CSV contains no attempts")
    return source, groups


def unique_object(pairs):
    obj = dict(pairs)
    if len(obj) != len(pairs):
        raise InputError("duplicate requirements key")
    return obj


def read_requirements(stream):
    plan = json.load(stream, object_pairs_hook=unique_object)
    fixed = ("build", "template_config", "policy")
    minimums = ("min_subjects", "min_sessions_per_subject")
    rates = ("max_far", "max_frr", "max_retry_rate")
    keys = {"models", "conditions", "planned", *fixed, *minimums, *rates}
    if not isinstance(plan, dict) or set(plan) != keys:
        raise InputError("expected requirements keys: " + ", ".join(sorted(keys)))
    if not all(valid_tag(plan[k]) for k in fixed):
        raise InputError("invalid requirements group tag")
    for name, minimum in (("models", 2), ("conditions", 1)):
        tags = plan[name]
        if (not isinstance(tags, list) or len(tags) < minimum or not all(map(valid_tag, tags))
                or len(set(tags)) != len(tags)):
            raise InputError(f"{name}: expected at least {minimum} distinct tags, no duplicates")
    for k in minimums:
        if type(plan[k]) is not int or plan[k] < 2:
            raise InputError(k + " must be an integer >= 2")
    for k in rates:
        if type(plan[k]) not in (int, float) or not 0 <= plan[k] < 1:
            raise InputError(k + " must be a fraction in [0, 1)")
    slots = plan["planned"]
    floor = plan["min_subjects"] * plan["min_sessions_per_subject"]
    if (not isinstance(slots, dict) or set(slots) != set(TRUTHS)
            or any(type(n) is not int or n < floor for n in slots.values())):
        raise InputError("planned must specify feasible integer slot counts for all three labels")
    return plan


def check_counts(stats, truth, plan):
    if stats["slots"] != plan["planned"][truth]:
        yield "slot count differs from plan"
    for result in ("missing", "no_capture", "indeterminate"):
        if stats["outcomes"][result]:
            yield result
    if stats["retry_rate"] is not None and stats["retry_rate"] > plan["max_retry_rate"]:
        yield "retry rate exceeds limit"
    coverage = stats["decision_coverage"]
    for role in ("enrolled_subjects", "probe_subjects"):
        if coverage[role] < plan["min_subjects"]:
            yield "insufficient " + role
    if coverage["min_sessions_per_subject"] < plan["min_sessions_per_subject"]:
        yield "insufficient sessions per probe subject"
    limit = plan["max_frr" if truth == "genuine" else "max_far"]
    if stats["ci95"] is None:
        yield "no decisions"
    elif stats["ci95"][1] > limit:
        yield stats["metric"] + " upper bound exceeds limit"


def report(source, groups, plan=None):
    issues = []
    status = "report_only"
    if plan is not None:
        if source != "real":
            issues.append("real labelled observations required")
        expected = {
            (model, plan["build"], plan["template_config"], plan["policy"], condition)
            for model in plan["models"] for condition in plan["conditions"]
        }
        for key in sorted(expected - groups.keys()):
            issues.append("missing group: " + "/".join(key))
        for key in sorted(groups.keys() - expected):
            issues.append("unexpected group: " + "/".join(key))

    summaries = []
    for key, counts in sorted(groups.items()):
        summary = dict(zip(GROUP, key))
        for truth in TRUTHS:
            stats = counts[truth].summary(truth)
            summary[truth] = stats
            if plan is not None:
                for issue in check_counts(stats, truth, plan):
                    issues.append(f"{'/'.join(key)}/{truth}: {issue}")
        summaries.append(summary)
    if plan is not None:
        status = "requirements_unmet" if issues else "requirements_met"
    return {
        "source": source, "status": status, "requirements": plan, "issues": issues,
        "interval": "two-sided 95% Wilson, conditional on accept/reject",
        "groups": summaries,
    }


class SyntheticTests(unittest.TestCase):
    """All inputs, including simulated source declarations, stay in memory."""

    def row(self, i, **changes):
        row = dict(source="synthetic", model="m1", build="b1", template_config="v6-centered",
                   policy="fixed", condition="center", template_id="t1", enroll_session="v1",
                   enroll_subject="s1", enroll_finger="f1", session="v2", subject="s1",
                   finger="f1", attempt_id=f"a{i}", press_id=f"p{i}", truth="genuine", result="accept")
        return dict(row, **changes)

    def load(self, *rows):
        stream = io.StringIO()
        writer = csv.DictWriter(stream, fieldnames=HEADER)
        writer.writeheader()
        writer.writerows(rows)
        stream.seek(0)
        return read_attempts(stream)

    def test_rates(self):
        source, groups = self.load(
            self.row(1), self.row(2, result="reject"), self.row(3, result="retry", session="v4"),
            self.row(4, result="indeterminate"), self.row(5, result="missing", press_id="-"),
            self.row(6, result="no_capture"), self.row(7, finger="f2", truth="other_finger"),
            self.row(8, subject="s2", session="v3", truth="other_subject", result="reject"),
        )
        output = report(source, groups)
        self.assertEqual(output["status"], "report_only")
        group, = output["groups"]
        frr = group["genuine"]
        self.assertEqual(frr["outcomes"], dict.fromkeys(RESULTS, 1))
        self.assertEqual((frr["errors"], frr["decisions"], frr["rate"]), (1, 2, 0.5))
        self.assertEqual(frr["retry_rate"], 1 / 6)
        self.assertEqual(frr["decision_coverage"]["sessions"], 1)
        self.assertAlmostEqual(frr["ci95"][0], 0.094531206)
        self.assertAlmostEqual(frr["ci95"][1], 0.905468794)
        self.assertEqual(group["other_finger"]["rate"], 1)
        self.assertEqual(group["other_finger"]["ci95"][1], 1)
        self.assertEqual(group["other_subject"]["rate"], 0)
        self.assertAlmostEqual(group["other_subject"]["ci95"][1], 0.793450686)

    def test_no_decisions(self):
        group, = report(*self.load(self.row(1, result="retry")))["groups"]
        for truth in TRUTHS:
            self.assertIsNone(group[truth]["ci95"])
            self.assertIsNone(group[truth]["rate"])
        self.assertEqual(group["genuine"]["retry_rate"], 1)
        self.assertIsNone(group["other_subject"]["retry_rate"])

    def test_groups_are_separate(self):
        rows = [self.row(1), self.row(2, policy="adaptive"), self.row(3, build="b2"),
                self.row(4, template_config="v6-raw", template_id="t2"),
                self.row(5, condition="offset"),
                self.row(6, model="m2", template_id="t3", enroll_session="v3", session="v4")]
        groups = report(*self.load(*rows))["groups"]
        self.assertEqual([g["genuine"]["decisions"] for g in groups], [1] * 6)

    def test_invalid_rows(self):
        for change in (
            dict(source="real"), dict(source="replay"), dict(subject=""), dict(truth=""),
            dict(truth="other_subject"), dict(finger="f2"), dict(subject="s2", truth="other_subject"),
            dict(template_id="name"), dict(press_id="p1", policy="adaptive"), dict(attempt_id="a1"),
            dict(template_config="v5-raw"), dict(session="v1"), dict(result="unknown"),
            dict(press_id="-"), dict(result="missing"), dict(policy=""), dict(model="../m1"),
        ):
            with self.subTest(change=change), self.assertRaises(InputError):
                self.load(self.row(1), self.row(2, **change))
        header = ",".join(HEADER) + "\n"
        for invalid in ("", "MATCH 660\n", header, header + "\n", header + "accept\n",
                        header.replace("result", "score"), header + "," * len(HEADER) + "\n"):
            with self.assertRaises(InputError):
                read_attempts(io.StringIO(invalid))

    def plan(self, **changes):
        plan = dict(models=["m1", "m2"], build="b1", template_config="v6-centered", policy="fixed",
                    conditions=["center"], planned=dict.fromkeys(TRUTHS, 80), min_subjects=2,
                    min_sessions_per_subject=2, max_far=0.05, max_frr=0.05, max_retry_rate=0.025)
        return read_requirements(io.StringIO(json.dumps(dict(plan, **changes))))

    def test_invalid_plans(self):
        for change in (dict(models=["m1"]), dict(models=["m1", "m1"]), dict(conditions=[]),
                       dict(min_subjects=True), dict(min_sessions_per_subject=1), dict(extra=0),
                       dict(planned={}), dict(max_far=math.nan), dict(max_frr=1),
                       dict(max_retry_rate=-1), dict(max_far=False), dict(policy="unknown")):
            with self.subTest(change=change), self.assertRaises(InputError):
                self.plan(**change)
        with self.assertRaisesRegex(InputError, "duplicate"):
            read_requirements(io.StringIO('{"models": [], "models": []}'))

    def balanced_rows(self):
        rows = []
        for model in (1, 2):
            for truth in TRUTHS:
                for i in range(80):
                    owner = i % 2 + 1
                    probe = 3 - owner if truth == "other_subject" else owner
                    rows.append(self.row(
                        len(rows) + 1, model=f"m{model}", template_id=f"t{model}{owner}",
                        enroll_subject=f"s{owner}", enroll_session=f"v{model}{owner}1",
                        session=f"v{model}{probe}{2 + i // 2 % 2}", subject=f"s{probe}",
                        finger="f2" if truth == "other_finger" else "f1", truth=truth,
                        result="accept" if truth == "genuine" else "reject"))
        return rows

    def test_requirements(self):
        source, groups = self.load(*self.balanced_rows())
        self.assertEqual(report(source, groups, self.plan())["status"], "requirements_unmet")
        # Exercise the arithmetic of the positive branch without emitting a data report.
        upper = wilson95(0, 80)[1]
        self.assertEqual(report("real", groups, self.plan(max_far=upper))["status"], "requirements_met")
        for plan in (self.plan(max_frr=upper - 1e-9), self.plan(max_far=upper - 1e-9),
                     self.plan(min_subjects=3), self.plan(min_sessions_per_subject=3),
                     self.plan(conditions=["center", "offset"]), self.plan(policy="adaptive"),
                     self.plan(planned=dict.fromkeys(TRUTHS, 81))):
            with self.subTest(plan=plan):
                self.assertEqual(report("real", groups, plan)["status"], "requirements_unmet")

    def test_one_bad_cell_blocks_acceptance(self):
        for result in ("missing", "no_capture", "indeterminate", "reject", "retry"):
            rows = self.balanced_rows()
            rows[0]["result"] = result
            if result == "missing":
                rows[0]["press_id"] = "-"
            if result == "retry":
                rows[1]["result"] = "retry"
                _, groups = self.load(*rows)
                self.assertEqual(report("real", groups, self.plan())["status"], "requirements_met")
                rows[2]["result"] = "retry"
            _, groups = self.load(*rows)
            with self.subTest(result=result):
                self.assertEqual(report("real", groups, self.plan())["status"], "requirements_unmet")


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--self-test", action="store_true", help="run in-memory synthetic tests only")
    mode.add_argument("--input", type=Path, metavar="CSV", help="one labelled attempt table")
    parser.add_argument("--requirements", type=Path, metavar="JSON",
                        help="check an explicit plan; default: report only")
    args = parser.parse_args()
    if args.self_test:
        if args.requirements is not None:
            parser.error("--self-test cannot read a requirements file")
        suite = unittest.defaultTestLoader.loadTestsFromTestCase(SyntheticTests)
        return 0 if unittest.TextTestRunner().run(suite).wasSuccessful() else 1
    try:
        plan = None
        if args.requirements is not None:
            if not args.requirements.is_file():
                raise InputError("expected a regular requirements file")
            with args.requirements.open(encoding="utf-8") as stream:
                plan = read_requirements(stream)
        if not args.input.is_file():
            raise InputError("expected a regular input file")
        with args.input.open(encoding="utf-8", newline="") as stream:
            source, groups = read_attempts(stream)
    except InputError as exc:
        parser.error(str(exc))
    except (OSError, ValueError, csv.Error, RecursionError):
        parser.error("unreadable file or malformed UTF-8, CSV or JSON")
    output = report(source, groups, plan)
    print(json.dumps(output, indent=2, allow_nan=False))
    return 1 if output["status"] == "requirements_unmet" else 0


if __name__ == "__main__":
    raise SystemExit(main())
