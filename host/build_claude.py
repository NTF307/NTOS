#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 NTF307 and NTOS contributors
"""Build and run the hosted tests of the Claude client core (apps/claude/src): JSON, SSE turn parsing against
recorded streams (apps/claude/test/fixtures), history, tool validation, request building.

    python host/build_claude.py          build + run
"""
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import build_net as bn  # noqa: E402

ROOT = bn.ROOT


def main():
    san = bn.pick_sanitizers()
    bn.OUT.mkdir(parents=True, exist_ok=True)
    exe = bn.OUT / "claude_test.exe"
    srcs = sorted((ROOT / "apps" / "claude" / "src").glob("*.c")) + [ROOT / "apps" / "claude" / "test" / "test_claude.c"]
    objs = bn.bearssl_objs(san)
    bn.run([bn.tool("clang"), *bn.hosted_flags(san), *srcs, *bn.HTTP_SRC, *bn.TLS_SRC, *objs, "-o", exe, "-ladvapi32"])
    env = bn.asan_env() if san and "address" in " ".join(san) else None
    r = subprocess.run([str(exe), str(ROOT / "apps" / "claude" / "test" / "fixtures")], env=env)
    return r.returncode


if __name__ == "__main__":
    sys.exit(main())
