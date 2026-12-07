// Which platform is this, and how to say "not here" instead of failing.
//
// The JS twin of tests/platform_gate.py: the same rules, the same exit
// code (77, the automake convention for "skipped"), the same promise -
// a test that cannot run here says so, and the runner counts that apart
// from a failure.
//
// Usage:
//   import { IS_WINDOWS, denyWrites, allowWrites, skipAll } from './platform_gate.mjs';
//   if (!denyWrites(dir)) skipAll('this account can write anywhere');

import { execFileSync } from 'node:child_process';
import fs from 'node:fs';
import path from 'node:path';

export const IS_WINDOWS = process.platform === 'win32';
export const IS_POSIX = !IS_WINDOWS;
export const IS_LINUX = process.platform === 'linux';
export const IS_MACOS = process.platform === 'darwin';

// The exit code that means "skipped": the automake convention, and the one
// scripts/test-all.sh counts apart from the passes and the failures.
export const SKIP_EXIT = 77;

// The mode bits we remember, so allowWrites() can give the directory back
// exactly what it had.
const modes = new Map();

// skipAll gives up on the whole test: it does not apply to this machine.
// The reason is printed, so the runner's log says why.
export function skipAll(reason) {
  console.log(`skip  (${reason})`);
  process.exit(SKIP_EXIT);
}

export function requirePlatform(platform, reason) {
  if (!platform) skipAll(reason);
}

// denyWrites makes the path unwritable for this account, the way this
// platform does it: a deny ACE on Windows, the permission bits on POSIX.
// It returns true when the path really is unwritable afterwards, and false
// when the platform would not do it - root ignores the permission bits, for
// instance. A false means the situation under test cannot be arranged here,
// so the caller skips instead of failing.
export function denyWrites(target) {
  if (IS_WINDOWS) {
    const account = windowsAccount();
    if (!account) return false;
    try {
      execFileSync('icacls', [target, '/deny', `${account}:(OI)(CI)(W)`], { stdio: 'ignore' });
    } catch {
      // icacls said no; the probe below decides what that means.
    }
  } else {
    try {
      const mode = fs.statSync(target).mode & 0o7777;
      modes.set(target, mode);
      fs.chmodSync(target, mode & ~0o222);
    } catch {
      return false;
    }
  }
  return !writable(target);
}

// allowWrites undoes denyWrites: the path gets back what it had.
export function allowWrites(target) {
  if (IS_WINDOWS) {
    const account = windowsAccount();
    if (!account) return;
    try {
      execFileSync('icacls', [target, '/remove:d', account], { stdio: 'ignore' });
    } catch {
      // Nothing to undo then.
    }
  } else {
    const mode = modes.get(target);
    if (mode === undefined) return;
    modes.delete(target);
    try {
      fs.chmodSync(target, mode);
    } catch {
      // The directory is gone already; nothing to give back.
    }
  }
}

// windowsAccount is the account icacls denies for: DOMAIN\\user, or the
// bare user.  Without a user name there is nothing to deny.
function windowsAccount() {
  const user = process.env.USERNAME || '';
  if (!user) return '';
  const domain = process.env.USERDOMAIN || '';
  return domain ? `${domain}\\${user}` : user;
}

// writable asks the operating system instead of guessing: try to write a
// file into the directory.
function writable(target) {
  const probe = path.join(target, '.platform_gate_probe');
  try {
    fs.writeFileSync(probe, 'x');
  } catch {
    return false;
  }
  try {
    fs.unlinkSync(probe);
  } catch {
    // Left behind, but the point was made.
  }
  return true;
}
