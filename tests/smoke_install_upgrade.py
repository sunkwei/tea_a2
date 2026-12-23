#!/usr/bin/env python3
"""Smoke test: upgrading over an older installation (the /opt -> /app move).

The old installer always put the install prefix at /opt/tea_a2. The new one
picks a **writable** partition (/app first) => on an embedded device an
upgrade leaves two installations behind:

  * the old one under /opt/tea_a2 - its process still holds the port and
    /etc/init.d/a2 still points at it;
  * the new one under /app/tea_a2.

The installer has to clean the old one up and leave /etc/init.d/a2 pointing at
the new binary. This test runs the real installer (not --dry-run) inside a
mount namespace, so /etc, /opt and /run are private to the test:

  * the old install is removed;
  * the model config (provider.yaml) survives the move;
  * /etc/init.d/a2 points at the NEW binary;
  * the stale cron lines (pointing at the old prefix) are gone;
  * the old service process is stopped.

Usage: python3 tests/smoke_install_upgrade.py [path-to-install.sh]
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
    print(("PASS " if ok else "FAIL ") + name + ("" if ok else "  " + str(detail)[:500]))


def make_payload(pay, arch):
    os.makedirs(os.path.join(pay, arch), exist_ok=True)
    files = {
        os.path.join(pay, arch, "a2"): b"#!/bin/sh\nsleep 30\n",
        os.path.join(pay, arch, "a2_tunnel"): b"#!/bin/sh\n",
        os.path.join(pay, arch, "tea_agent.buildinfo"): b"version=0.0.0-test\ncommit=deadbeef\n",
        os.path.join(pay, "a2_log_rotate.sh"): b"#!/bin/sh\nexit 0\n",
        os.path.join(pay, "a2_auto_update.sh"): b"#!/bin/sh\nexit 0\n",
        os.path.join(pay, "a2_auto_update_initd.sh"): b"#!/bin/sh\nexit 0\n",
        os.path.join(pay, "release_deploy.py"): b"print('deploy')\n",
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


# The legacy init.d script: same shape as the one the old installer wrote
# (daemon under /opt/tea_a2, pid file under /run).
LEGACY_INITD = """#!/bin/sh
NAME=a2
DAEMON=/opt/tea_a2/bin/a2
PIDFILE=/run/a2.pid
LOGFILE=/opt/tea_a2/logs/a2.log
case "$1" in
    start)
        mkdir -p "$(dirname "$PIDFILE")" "$(dirname "$LOGFILE")"
        "$DAEMON" >> "$LOGFILE" 2>&1 &
        echo $! > "$PIDFILE"
        ;;
    stop)
        if [ -f "$PIDFILE" ]; then
            kill "$(cat "$PIDFILE")" 2>/dev/null
            rm -f "$PIDFILE"
        fi
        ;;
    restart) "$0" stop; "$0" start ;;
    *) echo "Usage: $0 {start|stop|restart|status}" >&2; exit 2 ;;
esac
"""


def main():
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

    raw = subprocess.run(["uname", "-m"], capture_output=True).stdout.decode().strip()
    arch = {"x86_64": "linux_x86_64", "amd64": "linux_x86_64",
            "aarch64": "linux_aarch64", "arm64": "linux_aarch64"}.get(raw, "linux_x86_64")

    tmp = tempfile.mkdtemp(prefix="tea-upgrade-")
    try:
        pay = os.path.join(tmp, "payload")
        make_payload(pay, arch)
        installer_dir = os.path.join(tmp, "installer")
        shutil.copytree(os.path.dirname(installer), installer_dir)
        os.symlink(pay, os.path.join(installer_dir, "payload"))

        # The new prefix: a bind mount of a real directory (tmpfs is skipped by
        # the installer - it is not persistent).
        base_real = os.path.join(tmp, "base_real")
        base_dir = os.path.join(tmp, "base")
        os.makedirs(base_real)
        os.makedirs(base_dir)

        helper = os.path.join(tmp, "run.sh")
        with open(helper, "w", encoding="utf-8") as handle:
            handle.write("""#!/bin/sh
# A private /opt plus the new prefix, and private /etc/init.d + /etc/cron.d.
#
# ⚠️ Do NOT mount a tmpfs over the whole /etc: on Debian /usr/bin/awk is a
# symlink through /etc/alternatives/awk => hiding /etc takes awk with it, and
# the installer parses /proc/mounts with awk (mount_point_of) => every
# candidate looks mount-point-less => "no writable directory found".
mount -t tmpfs tmpfs /opt || exit 91
mount --bind "$BASE_REAL" "$BASE" || exit 93
mkdir -p /etc/init.d /etc/cron.d /opt/tea_a2/bin /opt/tea_a2/logs /opt/tea_a2/tea_home
mount -t tmpfs tmpfs /etc/init.d || exit 94
mount -t tmpfs tmpfs /etc/cron.d || exit 95

# ---- the old installation (what the previous installer left behind) ----
printf '#!/bin/sh\\nsleep 30\\n' > /opt/tea_a2/bin/a2
chmod 755 /opt/tea_a2/bin/a2
printf 'model: legacy-model\\n' > /opt/tea_a2/tea_home/provider.yaml
printf 'old: true\\n' > /opt/tea_a2/tea_home/config.yaml
printf '#!/bin/sh\\n' > /etc/init.d/a2
chmod 700 /etc/init.d/a2
cat > /etc/init.d/a2 <<'INITD'
""" + LEGACY_INITD + """INITD
printf '# stale entry\\n7 * * * * root /opt/tea_a2/scripts/a2_log_rotate.sh >> /opt/tea_a2/logs/x.log 2>&1\\n' > /etc/cron.d/a2_log_rotate

# start the old service (it holds the port)
sh /etc/init.d/a2 start
sleep 1
OLDPID=$(cat /run/a2.pid 2>/dev/null)
echo "OLDPID=$OLDPID"

# ---- the upgrade ----
TEA_INSTALL_FORCE_SCOPE=initd \\
TEA_INSTALL_BASE_CANDIDATES="$BASE" \\
TEA_INSTALL_LEGACY_PREFIXES=/opt/tea_a2 \\
    sh "$INSTALLER" > "$TMP/install.log" 2>&1
echo "INSTALL_RC=$?"

# ---- what to check ----
echo "OLD_DIR_EXISTS=$([ -d /opt/tea_a2 ] && echo yes || echo no)"
echo "NEW_PREFIX=$BASE/tea_a2"
echo "NEW_BIN=$([ -x "$BASE/tea_a2/bin/a2" ] && echo yes || echo no)"
echo "PROVIDER=$(cat "$BASE/tea_a2/tea_home/provider.yaml" 2>/dev/null | tr -d '\\n')"
echo "INITD_DAEMON=$(grep '^DAEMON=' /etc/init.d/a2 2>/dev/null | head -n 1)"
echo "INITD_START_DELAY=$(grep -c 'START_DELAY' /etc/init.d/a2 2>/dev/null || echo 0)"
echo "CRON_HAS_OLD=$(grep -c '/opt/tea_a2' /etc/cron.d/a2_log_rotate 2>/dev/null || echo 0)"
if [ -n "$OLDPID" ] && kill -0 "$OLDPID" 2>/dev/null; then echo "OLD_ALIVE=yes"; else echo "OLD_ALIVE=no"; fi
""")
        os.chmod(helper, 0o755)

        env = dict(os.environ)
        env.update({
            "BASE": base_dir, "BASE_REAL": base_real,
            "INSTALLER": os.path.join(installer_dir, "install.sh"),
            "TMP": tmp,
        })
        proc = subprocess.run(["unshare", "-rm", "sh", helper], capture_output=True, env=env, timeout=240)
        out = proc.stdout.decode("utf-8", "replace")
        if proc.returncode in (90, 91, 92, 93):
            print("SKIP: cannot set up the mount namespace here (rc=%s)" % proc.returncode)
            return 0
        vals = {}
        for line in out.splitlines():
            if "=" in line:
                key, _, value = line.partition("=")
                vals[key.strip()] = value.strip()

        log = ""
        log_path = os.path.join(tmp, "install.log")
        if os.path.exists(log_path):
            log = open(log_path, encoding="utf-8", errors="replace").read()

        check("the installer ran", vals.get("INSTALL_RC") == "0",
              "rc=%s %s" % (vals.get("INSTALL_RC"), log[-500:]))
        check("the old installation directory is gone",
              vals.get("OLD_DIR_EXISTS") == "no", log[-500:])
        check("the new installation is in place", vals.get("NEW_BIN") == "yes", log[-500:])
        check("the model config survived the move",
              "legacy-model" in vals.get("PROVIDER", ""), vals.get("PROVIDER"))
        # NEW_PREFIX 已经是 <base>/tea_a2 了，别再拼一层
        check("/etc/init.d/a2 points at the NEW binary",
              ("DAEMON=%s/bin/a2" % vals.get("NEW_PREFIX", "")) in vals.get("INITD_DAEMON", ""),
              vals.get("INITD_DAEMON"))
        check("the stale cron lines are gone", vals.get("CRON_HAS_OLD") in ("0", ""),
              vals.get("CRON_HAS_OLD"))
        check("the init.d script waits for the network at boot (START_DELAY)",
              int(vals.get("INITD_START_DELAY") or "0") >= 1, vals.get("INITD_START_DELAY"))
        check("the old service process was stopped", vals.get("OLD_ALIVE") == "no",
              vals.get("OLD_ALIVE"))
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    print("")
    failed = [name for name, ok in results if not ok]
    print("%d FAILED" % len(failed) if failed else "ALL PASS")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
