#!/usr/bin/env python3
"""Measure the two things that decide whether a doc actually reaches the model.

The learning report BV1ChsU6kE2d_学习报告.md ends on a mechanism that is easy
to get wrong: a document that is over its byte budget does not get "squeezed
in", it gets **cut at the tail**. And what lives at the tail of a
chronologically-grown file is exactly the newest stuff.

So this probe answers two questions that a file listing cannot:

  1. How much of .tea_agent_run/agent.md actually reaches the prompt?
     The cap is kAgentDocPromptBytes in src/agent.cpp (6000 B) and the cut
     keeps the HEAD (src/util.cpp, truncate_utf8). Anything past the cap is
     invisible to every turn -- including the entries written most recently.

  2. Can a reader find a section in tea_a2_agent.md? It is the cross-machine
     shared doc that a new session reads first. Its table of contents is
     hand-written, so it drifts: every section that is not listed is
     unreachable from the map.

Usage:
    python scripts/probe_doc_budget.py [--shared-only] [repo-root]

  --shared-only  check only the shared doc (the part that is repo
                 state, and so belongs in the test suite). Without it,
                 this workspace's agent.md is measured too -- that one
                 is machine-local (.tea_agent_run/ is gitignored), so
                 it must not gate a suite that runs anywhere.

Exit code is 0 when both are healthy, 1 otherwise -- so it can be used as a
check. Run it from the repository root.
"""

import os
import re
import sys
import unicodedata

# The prompt budget for agent.md. Keep in sync with src/agent.cpp:
#   constexpr std::size_t kAgentDocPromptBytes = 6000;
AGENT_PROMPT_BYTES = 6000
# How the prompt budget is split when agent.md is too long: the head (the
# index) and the tail (the newest entries) both survive (src/agent.cpp).
AGENT_DOC_HEAD_BYTES = 4000
AGENT_DOC_TAIL_BYTES = 1600

AGENT_DOC = os.path.join(".tea_agent_run", "agent.md")
SHARED_DOC = "tea_a2_agent.md"


def read(path):
    with open(path, "r", encoding="utf-8", newline="") as f:
        return f.read()


def slug(title):
    """GitHub's anchor slug: lowercase, drop everything that is not a
    letter/digit/space/hyphen (CJK counts as a letter), spaces become
    hyphens."""
    s = "".join(ch for ch in title.lower()
                if unicodedata.category(ch)[0] in ("L", "N", "M") or ch in " -_")
    return s.replace(" ", "-")


def probe_agent_doc(root):
    path = os.path.join(root, AGENT_DOC)
    if not os.path.isfile(path):
        print("agent.md      : not present (%s) -- nothing to measure" % AGENT_DOC)
        return True

    raw = open(path, "rb").read()
    size = len(raw)
    head_bytes, tail_bytes = AGENT_DOC_HEAD_BYTES, AGENT_DOC_TAIL_BYTES
    print("agent.md      : %d B on disk" % size)
    print("  prompt cap  : %d B (src/agent.cpp, kAgentDocPromptBytes)" % AGENT_PROMPT_BYTES)
    print("  split       : head %d B + tail %d B (the middle is dropped)"
          % (head_bytes, tail_bytes))

    if size <= AGENT_PROMPT_BYTES:
        print("  reaches the prompt : %d B (%.0f%%) -- the whole file"
              % (size, 100.0 * size / size))
        print("  OK -- the whole file is injected")
        return True

    visible = head_bytes + tail_bytes
    print("  reaches the prompt : %d B (%.0f%%)"
          % (visible, 100.0 * visible / size))
    print("  OVER BUDGET -- %d B (%.0f%%) never reaches the model"
          % (size - visible, 100.0 * (size - visible) / size))
    # The head keeps the index; the tail keeps the newest entries (op=append
    # writes at the end). The middle is what the model cannot see.
    middle = raw[head_bytes:size - tail_bytes].decode("utf-8", errors="ignore")
    cut = [l.strip() for l in middle.split("\n") if l.strip().startswith("- ")]
    print("  entries in the dropped middle: %d" % len(cut))
    for line in cut[:5]:
        print("     - %s" % line[:96])
    print("  -> the head (the index) and the tail (the newest entries) both")
    print("     survive; only the middle is cut. Keep this file an INDEX and")
    print("     point at %s / workspace memory for the detail." % SHARED_DOC)
    return False


def probe_shared_doc(root):
    path = os.path.join(root, SHARED_DOC)
    if not os.path.isfile(path):
        print("%s: not present -- nothing to measure" % SHARED_DOC)
        return True

    text = read(path).replace("\r\n", "\n")
    heads = re.findall(r"^## (.+)$", text, re.M)
    subs = re.findall(r"^### (.+)$", text, re.M)
    anchors = {slug(h) for h in heads} | {slug(s) for s in subs}
    links = re.findall(r"\]\(#([^)]+)\)", text)

    print("%s : %d B, %d sections" % (SHARED_DOC, len(text.encode("utf-8")), len(heads)))
    print("  TOC links    : %d" % len(links))

    broken = sorted({l for l in links if l not in anchors})
    unlinked = [h for h in heads if slug(h) not in links]

    if broken:
        print("  BROKEN links: %d" % len(broken))
        for b in broken[:5]:
            print("     #%s" % b)
    if unlinked:
        print("  sections not in the TOC: %d of %d" % (len(unlinked), len(heads)))
        for h in unlinked[:5]:
            print("     ## %s" % h[:70])
    if not broken and not unlinked:
        print("  OK -- every section is reachable and every link resolves")
        return True
    return False


def main():
    args = [a for a in sys.argv[1:]]
    shared_only = "--shared-only" in args
    if shared_only:
        args.remove("--shared-only")
    root = args[0] if args else "."
    os.chdir(root)
    print("=" * 68)
    ok = True
    if not shared_only:
        ok = probe_agent_doc(root)
        print()
    ok = probe_shared_doc(root) and ok
    print()
    print("RESULT: %s" % ("healthy" if ok else "problems found"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
