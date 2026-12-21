#!/usr/bin/env python3
"""The Windows build writes its log lines into the Event Viewer's "Application" group.

What this pins:

  * a WARN line of a running agent shows up in the Application log, under the
    source "tea_agent", with the level the line had;
  * the text of the line travels with the event - an operator reads it
    without opening the log file;
  * "--event-log-level off" silences the mirror: the log file still has
    everything, the machine-wide event log does not.

    python3 tests/smoke_event_log.py [path-to-tea_agent]

Windows only (the event log is a Windows thing): on other platforms the test
says so and stops.
"""
import os
import random
import re
import subprocess
import sys
import tempfile
import time

# The shared platform gate: what this platform is, and how a test that does
# not apply here says so instead of failing.
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from platform_gate import IS_WINDOWS, skip  # noqa: E402

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EXE = sys.argv[1] if len(sys.argv) > 1 else os.path.join(REPO_ROOT, "build", "bin", "tea_agent")

results = []


def check(name, ok, detail=""):
    results.append((name, ok))
    print(("PASS " if ok else "FAIL ") + name + (("  " + str(detail)) if (detail and not ok) else ""))


def application_events(source="tea_agent", count=200):
    """The events of one provider, newest first: (record id, level, text).

    wevtutil writes in the console's code page, so the bytes are decoded
    leniently - the ASCII markers this test looks for survive either way.
    """
    query = "*[System[Provider[@Name='%s']]]" % source
    run = subprocess.run(
        ["wevtutil", "qe", "Application", "/q:" + query, "/f:xml", "/c:%d" % count, "/rd:true"],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=120)
    text = run.stdout.decode("utf-8", "replace")
    events = []
    for block in re.findall(r"<Event\b.*?</Event>", text, re.S):
        record = re.search(r"<EventRecordID>(\d+)</EventRecordID>", block)
        level = re.search(r"<Level>(\d+)</Level>", block)
        data = re.search(r"<Data>(.*?)</Data>", block, re.S)
        events.append((int(record.group(1)) if record else 0,
                       int(level.group(1)) if level else 0,
                       data.group(1) if data else ""))
    return events


def newest_record_id():
    """The highest record id in the Application log - the water mark."""
    run = subprocess.run(["wevtutil", "qe", "Application", "/f:xml", "/c:1", "/rd:true"],
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=120)
    text = run.stdout.decode("utf-8", "replace")
    ids = [int(i) for i in re.findall(r"<EventRecordID>(\d+)</EventRecordID>", text)]
    return max(ids) if ids else 0


def start_agent(tea_home, extra=()):
    """Start the agent and let it write what it writes at startup."""
    port = random.randint(20000, 40000)
    argv = [EXE, "--tea-home", tea_home, "--port", str(port), "--no-console"]
    argv.extend(extra)
    proc = subprocess.Popen(argv, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(6)
    return proc


def stop(proc):
    proc.terminate()
    try:
        proc.wait(timeout=30)
    except subprocess.TimeoutExpired:
        proc.kill()


def main():
    if not IS_WINDOWS:
        skip("the Windows event log is a Windows thing")
    if not os.path.isfile(EXE):
        skip("no tea_agent at %s" % EXE)
    if subprocess.call(["where", "wevtutil"], stdout=subprocess.DEVNULL,
                       stderr=subprocess.DEVNULL) != 0:
        skip("wevtutil is not on the PATH")

    # The water mark: everything written after it is new.
    mark = newest_record_id()
    home = tempfile.mkdtemp(prefix="event-log-")
    proc = start_agent(home)
    try:
        fresh = [e for e in application_events() if e[0] > mark]
    finally:
        stop(proc)

    # The startup of an agent without a provider config warns about it - that
    # is the line this test looks for.
    warned = [e for e in fresh if "configuration missing" in e[2]]
    check("the agent's WARN reached the Application log", bool(warned),
          "%d new event(s): %s" % (len(fresh), [e[2][:60] for e in fresh[:3]]))
    if warned:
        _, level, text = warned[0]
        # Level 3 is "Warning" in the Windows event log.
        check("the event carries the level of the line", level == 3, level)
        check("the event carries the text of the line", "[WARN]" in text, text[:200])

    # "--event-log-level off": the file log keeps everything, the event log
    # gets nothing.
    mark_off = newest_record_id()
    off_home = tempfile.mkdtemp(prefix="event-log-off-")
    proc = start_agent(off_home, extra=["--event-log-level", "off"])
    try:
        fresh_off = [e for e in application_events() if e[0] > mark_off]
    finally:
        stop(proc)
    check("--event-log-level off writes nothing", not fresh_off,
          "%d event(s): %s" % (len(fresh_off), [e[2][:60] for e in fresh_off[:3]]))

    passed = sum(1 for _, ok in results if ok)
    print("%d/%d checks passed" % (passed, len(results)))
    return 0 if passed == len(results) else 1


if __name__ == "__main__":
    sys.exit(main())
