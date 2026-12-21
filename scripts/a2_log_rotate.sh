#!/bin/sh
# Rotate the logs the a2 units write into.
#
# The units redirect their output with `append:` - systemd keeps the file
# open and keeps writing into it. So the rotation cannot rename the file
# away: the service would go on writing into a file that is now called
# something else, and the new name would stay empty. The rotation is a
# **copy + truncate**: the file keeps its name and its inode, the service
# goes on writing into the same file, and the content that was there is
# kept as the backup.
#
# This is the same thing the task queue does with its own log
# (sched/task_server.py, LogRotator) - the reason it is mentioned here is
# that the two must not fight over the same file, so the queue's log is in
# the skip list below.
#
#   sh a2_log_rotate.sh              # rotate what is too big
#   sh a2_log_rotate.sh --dry-run    # only say what would happen
#
# Environment:
#   TEA_LOG_DIR        the log directories, separated by ':' (default
#                      ~/.tea_agent/logs). Every *.log in them is a
#                      candidate - the skip list below takes some out.
#   TEA_LOG_FILES      individual files to rotate, separated by spaces.
#                      Use it for logs that live outside the directories
#                      above (the installer's /var/log/a2_auto_update.log,
#                      for instance - /var/log holds the whole system's
#                      logs, so it must not be swept as a directory).
#   TEA_LOG_MAX_BYTES  the size a file may reach before it is rotated
#                      (default 8 MiB - the same limit the agent uses for
#                      its own log file)
#   TEA_LOG_KEEP       how many backups to keep (default 2)
#   TEA_LOG_SKIP       extra files to leave alone, space separated
#
# The files that are skipped by default:
#   tea_agent.log      the agent rotates its own log (src/log.cpp)
#   a2_task.log        the task queue rotates it by day (LogRotator)
#   a2_log_rotate.log  this script's own log - it only grows one line per
#                       run, so there is nothing to gain from rotating it
set -eu

dirs="${TEA_LOG_DIR:-$HOME/.tea_agent/logs}"
files="${TEA_LOG_FILES:-}"
max="${TEA_LOG_MAX_BYTES:-8388608}"
keep="${TEA_LOG_KEEP:-2}"
skip="tea_agent.log a2_task.log a2_log_rotate.log ${TEA_LOG_SKIP:-}"

dry_run=0
[ "${1:-}" = "--dry-run" ] && dry_run=1

# A file that is skipped is left exactly as it is.
is_skipped() {
    for name in $skip; do
        [ "$name" = "$1" ] && return 0
    done
    return 1
}

say() {
    # Only to stdout: the unit redirects it into the log directory, and a
    # second copy of the same line would just be noise.
    printf '%s %s\n' "$(date '+%Y-%m-%d %H:%M:%S')" "$*"
}

# The rotation: the backups step down (the oldest one goes away), the
# current content becomes the newest backup, and the log itself is emptied
# **in place** - the inode stays, so the process that writes into it (and
# anything that follows it) keeps working on the same file.
rotate() {
    file="$1"
    base=$(basename "$file")
    i="$keep"
    while [ "$i" -ge 2 ]; do
        rm -f "$file.$i"
        if [ -f "$file.$((i - 1))" ]; then
            if [ "$dry_run" -eq 1 ]; then
                say "would move $base.$((i - 1)) to $base.$i"
            else
                mv -f "$file.$((i - 1))" "$file.$i"
            fi
        fi
        i=$((i - 1))
    done
    rm -f "$file.1"
    if [ "$dry_run" -eq 1 ]; then
        say "would copy $base to $base.1 and truncate it"
        return 0
    fi
    cp "$file" "$file.1"
    # The truncate keeps the inode: `>` opens the file and cuts it to zero
    # length, it does not replace it.
    : > "$file"
    say "rotated $base ($(wc -c < "$file.1") bytes kept in $base.1)"
}

# One file: skipped ones and the ones that are too small are left alone.
maybe_rotate() {
    file=$1
    [ -f "$file" ] || return 0
    base=$(basename "$file")
    is_skipped "$base" && return 0
    size=$(wc -c < "$file")
    size=$((size + 0))
    [ "$size" -ge "$max" ] || return 0
    rotate "$file"
}

# TEA_LOG_DIR may hold several directories, separated by ':' - the installer
# points it at the directory of the agent's own logs *and* at the one the
# unit's stdout goes to.
for dir in $(printf '%s' "$dirs" | tr ':' ' '); do
    [ -n "$dir" ] || continue
    if [ ! -d "$dir" ]; then
        say "the log directory $dir does not exist - nothing to do"
        continue
    fi
    for file in "$dir"/*.log; do
        [ -f "$file" ] || continue
        maybe_rotate "$file"
    done
done

# The files that are named one by one (they live outside those directories).
for file in $files; do
    maybe_rotate "$file"
done

exit 0
