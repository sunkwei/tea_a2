#!/usr/bin/env python3
"""Smoke test: the installer picks a **writable** base directory (HOME!).

The bug this pins down: on an embedded device (no systemd, /etc/init.d) the
root filesystem is often read-only (squashfs / ro ext4). The installer used to
put the prefix - and therefore HOME - under /opt, which on such a device sits
on the read-only root: the agent starts with a HOME it cannot write to.

What is checked here (the installer's own dry-run, forced into the init.d
scope):

  * a read-only candidate is skipped (a real ro tmpfs);
  * the writable candidate is chosen, and the prefix (= HOME) follows it;
  * with no writable candidate at all the installer refuses instead of
    silently choosing a read-only one;
  * /app is preferred over the other candidates (the device's own application
    partition).

Usage: python3 tests/smoke_install_base.py [path-to-install.sh]

(The test harness passes the built binary as argv[1]; that is ignored unless it
really is an install.sh.)
"""

import os
import shutil
import subprocess
import sys
import tempfile

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
INSTALLER = os.path.join(REPO_ROOT, "installer", "linux_a2_install", "install.sh")

results = []


def check(name, ok, detail=""):
    results.append((name, ok))
    print(("PASS " if ok else "FAIL ") + name + ("" if ok else "  " + str(detail)[:400]))


def make_payload(pay, arch):
    """A payload dir the installer accepts (it checksums the payload)."""
    os.makedirs(os.path.join(pay, arch), exist_ok=True)
    files = {
        os.path.join(pay, arch, "a2"): b"#!/bin/sh\n",
        os.path.join(pay, arch, "a2_tunnel"): b"#!/bin/sh\n",
        os.path.join(pay, arch, "tea_agent.buildinfo"): b"version=0.0.0-test\ncommit=deadbeef\n",
        os.path.join(pay, "a2_log_rotate.sh"): b"#!/bin/sh\n",
    }
    for path, body in files.items():
        with open(path, "wb") as handle:
            handle.write(body)
    sums = []
    for root, _dirs, names in os.walk(pay):
        for name in names:
            full = os.path.join(root, name)
            rel = os.path.relpath(full, pay)
            out = subprocess.run(["sha256sum", full], capture_output=True, check=True)
            sums.append(out.stdout.decode().split()[0] + "  " + rel)
    with open(os.path.join(pay, "SHA256SUMS.txt"), "w", encoding="utf-8") as handle:
        handle.write("\n".join(sorted(sums)) + "\n")


def main():
    # The harness calls us with the built binary as argv[1] - only take it as an
    # override when it really looks like an installer.
    installer = INSTALLER
    if len(sys.argv) > 1 and os.path.basename(sys.argv[1]) == "install.sh" \
            and os.path.isfile(sys.argv[1]):
        installer = sys.argv[1]
    if not os.path.isfile(installer):
        print("installer not found: " + installer)
        return 2
    if shutil.which("unshare") is None:
        print("SKIP: unshare is not available")
        return 0

    # 架构目录名跟安装器一致：它按 uname -m 映射到 linux_x86_64 / linux_aarch64。
    raw = subprocess.run(["uname", "-m"], capture_output=True).stdout.decode().strip()
    arch = {"x86_64": "linux_x86_64", "amd64": "linux_x86_64",
            "aarch64": "linux_aarch64", "arm64": "linux_aarch64"}.get(raw, "linux_x86_64")

    tmp = tempfile.mkdtemp(prefix="tea-instbase-")
    try:
        pay = os.path.join(tmp, "payload")
        make_payload(pay, arch)
        installer_dir = os.path.join(tmp, "installer")
        shutil.copytree(os.path.dirname(installer), installer_dir)
        os.symlink(pay, os.path.join(installer_dir, "payload"))

        # 一个只读候选（ro tmpfs）与一个可写候选（bind 挂载的普通分区：
        # tmpfs 会被安装器跳过——它不持久，重启就没了）。
        ro_dir = os.path.join(tmp, "ro")
        rw_real = os.path.join(tmp, "rw_real")
        rw_dir = os.path.join(tmp, "rw")
        app_real = os.path.join(tmp, "app_real")
        app_dir = os.path.join(tmp, "app")
        for d in (ro_dir, rw_real, rw_dir, app_real, app_dir):
            os.makedirs(d)

        helper = os.path.join(tmp, "run.sh")
        with open(helper, "w", encoding="utf-8") as handle:
            handle.write("""#!/bin/sh
# 在这个 mount namespace 里跑：ro tmpfs + 两个可写的 bind 挂载。
mount -t tmpfs -o ro tmpfs "$RO" || exit 90
mount --bind "$RW_REAL" "$RW" || exit 91
mount --bind "$APP_REAL" "$APP" || exit 92
run_case() {
    _cands=$1
    _tag=$2
    TEA_INSTALL_BASE_CANDIDATES="$_cands" \\
    TEA_INSTALL_FORCE_SCOPE=initd \\
    sh "$INSTALLER" --dry-run > "$TMP/out.$_tag" 2>&1
    echo "RC_$_tag=$?"
}
run_case "$RO $RW" case1
run_case "$RO $APP $RW" case2
run_case "$RO" case3
""")
        os.chmod(helper, 0o755)

        env = dict(os.environ)
        env.update({
            "RO": ro_dir, "RW": rw_dir, "RW_REAL": rw_real,
            "APP": app_dir, "APP_REAL": app_real,
            "INSTALLER": os.path.join(installer_dir, "install.sh"),
            "TMP": tmp,
        })
        proc = subprocess.run(["unshare", "-rm", "sh", helper], capture_output=True, env=env, timeout=180)
        out = proc.stdout.decode("utf-8", "replace")
        if proc.returncode == 90:
            print("SKIP: cannot mount a read-only tmpfs here")
            return 0
        if proc.returncode not in (0, 1):
            print("SKIP: the namespace setup failed (rc=%s) %s"
                  % (proc.returncode, proc.stderr.decode("utf-8", "replace")[:300]))
            return 0

        def case(tag):
            path = os.path.join(tmp, "out." + tag)
            text = open(path, encoding="utf-8", errors="replace").read() if os.path.exists(path) else ""
            rc = 0
            for line in out.splitlines():
                if line.startswith("RC_%s=" % tag):
                    rc = int(line.split("=", 1)[1])
            return rc, text

        rc1, text1 = case("case1")
        check("the read-only candidate is skipped and the writable one is chosen",
              ("writable base = %s" % rw_dir) in text1, text1[-600:])
        check("the dry run succeeds with a writable base", rc1 == 0,
              "rc=%s %s" % (rc1, text1[-400:]))

        rc2, text2 = case("case2")
        check("/app is preferred over the other writable candidates",
              ("writable base = %s" % app_dir) in text2, text2[-600:])
        check("the read-only candidate is never chosen",
              ("writable base = %s" % ro_dir) not in text2, text2[-400:])

        rc3, text3 = case("case3")
        check("with no writable candidate the installer refuses",
              rc3 != 0 and ("writable base = %s" % ro_dir) not in text3,
              "rc=%s %s" % (rc3, text3[-400:]))
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    print("")
    failed = [name for name, ok in results if not ok]
    print("%d FAILED" % len(failed) if failed else "ALL PASS")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
