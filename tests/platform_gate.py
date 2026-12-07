"""Which platform is this, and how to say "not here" instead of failing.

The suite runs on Linux and on Windows.  The two do not offer the same
tools: a Windows ACL needs icacls, a POSIX one needs the permission bits,
and a desktop (an X display, a compositor) only exists on some machines.
A test that needs one of those has to say so - otherwise the suite reports
a failure that says nothing about the code.

Two ways out, and they are not the same thing:

  * deny_writes() arranges the thing the way *this* platform does it, so
    the test keeps running (and keeps its coverage) on both;
  * skip() gives up, loudly, when the platform cannot offer the thing at
    all - a Windows-only program, a display nobody has.

A skip leaves with exit code 77 (the automake convention), which the
runners count apart from the passes and apart from the failures.

Usage:

    import os
    import sys
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from platform_gate import IS_WINDOWS, deny_writes, skip

    if not IS_WINDOWS:
        skip("appstub.exe is a Windows program")
    if not deny_writes(locked):
        skip("this account can write into any directory (root?)")

Python 3.6 compatible on purpose: the bots and the queue still run there.
"""

import os
import subprocess
import sys

IS_WINDOWS = os.name == "nt"
IS_POSIX = os.name == "posix"
IS_LINUX = sys.platform.startswith("linux")
IS_MACOS = sys.platform == "darwin"

# The exit code that means "skipped": the automake convention, and the one
# the runners count apart from the passes and the failures.
SKIP_EXIT = 77

# The mode bits we remember, so allow_writes() can give the directory back
# exactly what it had.
_MODES = {}


def skip(reason):
    """Give up on this test: it does not apply to this machine.

    Prints the reason and leaves with the skip code, so the runner counts
    it as skipped - not as a failure, and not as a pass either.
    """
    print("skip  (%s)" % reason)
    sys.exit(SKIP_EXIT)


def require(platform, reason):
    """Skip unless `platform` holds (e.g. require(IS_WINDOWS, "..."))."""
    if not platform:
        skip(reason)


def has_display():
    """Is there a screen to talk to on this machine?

    Three ways to have one, and the desktop helpers know all three: an X11
    display (DISPLAY), a Wayland compositor (WAYLAND_DISPLAY), or a graphics
    card that offers a mode of its own (/sys/class/drm).  A headless machine
    - a container, a build machine, a server - has none of them, and the
    picture-taking code cannot work there.
    """
    if IS_WINDOWS or IS_MACOS:
        return True
    if os.environ.get("DISPLAY") or os.environ.get("WAYLAND_DISPLAY"):
        return True
    # A card with a mode: the screen is there even without an X server.
    try:
        for name in os.listdir("/sys/class/drm"):
            if not name.startswith("card"):
                continue
            with open("/sys/class/drm/%s/modes" % name, encoding="utf-8") as handle:
                if handle.readline().strip():
                    return True
    except (IOError, OSError):
        pass
    return False


def has_uinput():
    """Is there a virtual input device this account may open?

    The device belongs to root and is mode 0600 on a stock system, so on a
    machine where nobody is root it exists but cannot be opened - and a
    virtual keyboard cannot be made there.  Ask the kernel, not the
    directory listing.
    """
    try:
        handle = os.open("/dev/uinput", os.O_WRONLY)
    except OSError:
        return False
    try:
        os.close(handle)
    except OSError:
        pass
    return True


def deny_writes(path):
    """Make `path` unwritable for this account, the way this platform does.

    Windows gets a deny ACE for the current account (icacls); POSIX gets
    the write bits cleared (chmod).  Returns True when the path really is
    unwritable afterwards, and False when the platform would not do it -
    root ignores the permission bits, for instance.  A False means the
    situation under test cannot be arranged here, so the caller skips
    instead of failing.
    """
    if IS_WINDOWS:
        account = _windows_account()
        if not account:
            return False
        _run(["icacls", path, "/deny", "%s:(OI)(CI)(W)" % account])
    else:
        try:
            mode = os.stat(path).st_mode
            _MODES[path] = mode
            os.chmod(path, (mode & 0o7777) & ~0o222)
        except OSError:
            return False
    return not _writable(path)


def allow_writes(path):
    """Undo deny_writes() - give the path back what it had."""
    if IS_WINDOWS:
        account = _windows_account()
        if account:
            _run(["icacls", path, "/remove:d", account])
    else:
        mode = _MODES.pop(path, None)
        if mode is None:
            try:
                mode = os.stat(path).st_mode
            except OSError:
                return
        try:
            os.chmod(path, mode)
        except OSError:
            pass


def _windows_account():
    """The account icacls denies for: DOMAIN\\user, or the bare user."""
    domain = os.environ.get("USERDOMAIN", "")
    user = os.environ.get("USERNAME", "")
    if not user:
        return ""
    return "%s\\%s" % (domain, user) if domain else user


def _run(argv):
    """Run a command, quietly; its output is not what the test is about."""
    try:
        subprocess.call(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    except OSError:
        pass


def _writable(path):
    """Can this process still write into `path`?  Try, do not guess."""
    probe = os.path.join(path, ".platform_gate_probe")
    try:
        handle = open(probe, "w")
    except (IOError, OSError):
        return False
    try:
        handle.write("x")
        handle.close()
    finally:
        try:
            os.remove(probe)
        except OSError:
            pass
    return True
