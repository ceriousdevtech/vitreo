#!/usr/bin/env python3
"""Lists the tests that failed in a CTest JUnit file.

The list goes to the job summary and into one error annotation. Usage:
list-failed-tests.py TESTS.XML
"""
import os
import sys
import xml.etree.ElementTree as ElementTree

ANNOTATED = 200  # An annotation holds 64 KB; the summary has every name.


def main() -> int:
    path = sys.argv[1]
    if not os.path.exists(path):
        print("no test results: CTest did not finish")
        return 0
    cases = list(ElementTree.parse(path).getroot().iter("testcase"))
    failed = []
    for case in cases:
        problem = case.find("failure")
        if problem is None and case.get("status") == "notrun":
            problem = case.find("skipped")
            # SKIP_RETURN_CODE and SKIP_REGULAR_EXPRESSION_MATCHED: skipped on purpose.
            if problem is None or problem.get("message", "").startswith("SKIP_"):
                continue
        if problem is not None or case.get("status") == "fail":
            reason = (problem.get("message") if problem is not None else "") or "Failed"
            failed.append((case.get("name", "?"), reason))
    failed.sort()

    lines = [f"### {len(failed)} of {len(cases)} tests failed", ""]
    lines += [f"- `{name}` ({reason})" for name, reason in failed]
    summary = os.environ.get("GITHUB_STEP_SUMMARY")
    if summary:
        with open(summary, "a", encoding="utf-8") as out:
            out.write("\n".join(lines) + "\n")
    print("\n".join(lines))

    if failed:
        names = [name for name, _ in failed[:ANNOTATED]]
        if len(failed) > ANNOTATED:
            names.append(f"and {len(failed) - ANNOTATED} more")
        message = "\n".join(names).replace("%", "%25").replace("\r", "%0D").replace("\n", "%0A")
        print(f"::error title={len(failed)} tests failed::{message}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
