#!/bin/bash
# Keeps "OrcaSlicer - JRSZ - DEV" (branch OrcaSlicer-JRSZ-DEV) in step with the official project and with the fork.
#
#   orca_dev.sh status    what is new upstream and on the fork, and whether it merges cleanly
#   orca_dev.sh sync      merge everything that merges cleanly into the local branches
#   orca_dev.sh build     build OrcaSlicer-JRSZ-DEV and install ~/Applications/OrcaSlicer - JRSZ - DEV.app
#   orca_dev.sh update    sync, then build
#   orca_dev.sh ask       what the app runs at launch: asks only when something is new
#
# Never pushes, never rewrites history. A branch that would conflict is left exactly as it is.
set -uo pipefail
export PATH="/opt/homebrew/bin:/usr/bin:/bin:/usr/sbin:/sbin"
export GIT_TERMINAL_PROMPT=0
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT" || exit 1
DEV=OrcaSlicer-JRSZ-DEV
APP="$HOME/Applications/OrcaSlicer - JRSZ - DEV.app"
STATE="$ROOT/build/.orca_dev"
STAMP="Contents/Resources/orca_dev_commit"
mkdir -p "$STATE"

say() { printf '%s\n' "$*"; }
die() { say "STOPPED: $*" >&2; exit 1; }

fetch() {
    git fetch -q --no-tags upstream main || return 1
    git fetch -q --no-tags --prune origin || return 1
}

features() { git for-each-ref --format='%(refname:short)' refs/heads/feat refs/heads/fix; }
has() { git rev-parse -q --verify "$1^{commit}" >/dev/null; }
contains() { git merge-base --is-ancestor "$2" "$1"; }    # does $1 already hold $2

# everything OrcaSlicer-JRSZ-DEV is meant to contain
sources() {
    echo upstream/main
    has origin/main && echo origin/main
    local b
    for b in $(features); do echo "$b"; has "origin/$b" && echo "origin/$b"; done
}

# merge $2 into commit $1 without touching any branch or file; prints the result, fails on conflict
try_merge() {
    contains "$1" "$2" && { git rev-parse "$1"; return 0; }
    contains "$2" "$1" && { git rev-parse "$2"; return 0; }
    local tree
    tree=$(git merge-tree --write-tree "$1" "$2" 2>/dev/null) || return 1
    git commit-tree "$(printf '%s\n' "$tree" | head -1)" -p "$1" -p "$2" -m "Merge $2"
}
conflicts() { git merge-tree --write-tree --name-only --no-messages "$1" "$2" 2>/dev/null | sed 1d | sort -u | sed 's/^/      /'; }

# commit the installed app was built from, else the branch itself
built() {
    local c=""
    [ -f "$APP/$STAMP" ] && c=$(cat "$APP/$STAMP")
    if [ -n "$c" ] && has "$c"; then echo "$c"; else echo "$DEV"; fi
}
pending() { git rev-list --count --no-merges $(sources) "$DEV" "^$(built)"; }

status() {
    local s n base
    base=$(built)
    n=$(git rev-list --count --no-merges upstream/main "^$base")
    say "Official OrcaSlicer: $n new commit(s) since your app was built"
    git log --no-merges --format='      %s' upstream/main "^$base" | head -8
    if has origin/main; then
        n=$(git rev-list --count "origin/main..upstream/main")
        say "Your fork on GitHub: main is $n commit(s) behind the official project"
    fi
    for s in $(git for-each-ref --format='%(refname:short)' refs/remotes/origin); do
        case "$s" in origin|origin/HEAD) continue ;; esac
        local b="${s#origin/}"
        if has "refs/heads/$b"; then
            n=$(git rev-list --count "$b..$s"); [ "$n" -gt 0 ] && say "Fork branch $b: $n commit(s) you don't have here"
        else
            say "Fork branch $b: not on this Mac (not merged automatically)"
        fi
    done
    for s in $(sources); do
        contains "$DEV" "$s" && continue
        if try_merge "$DEV" "$s" >/dev/null; then say "$s -> $DEV: merges cleanly"
        else say "$s -> $DEV: CONFLICT in"; conflicts "$DEV" "$s"; fi
    done
    return 0
}

sync() {
    [ "$(git symbolic-ref --short HEAD 2>/dev/null)" = "$DEV" ] || die "check out $DEV first"
    git diff --quiet HEAD -- || die "there are uncommitted changes; commit them first"
    local b s new bad=0
    # main only ever follows the official project
    if contains upstream/main main; then git update-ref refs/heads/main "$(git rev-parse upstream/main)"
    else say "main has its own commits; left alone"; fi
    for b in $(features); do
        for s in "origin/$b" upstream/main; do
            has "$s" || continue
            contains "$b" "$s" && continue
            if new=$(try_merge "$b" "$s"); then git update-ref -m "orca_dev sync" "refs/heads/$b" "$new"; say "$b: took $s"
            else bad=1; say "$b: CONFLICT with $s, left as it was:"; conflicts "$b" "$s"; fi
        done
    done
    for s in $(sources); do
        contains HEAD "$s" && continue
        if new=$(try_merge HEAD "$s"); then git merge -q --ff-only "$new" || die "could not update $DEV"; say "$DEV: took $s"
        else bad=1; say "$DEV: CONFLICT with $s, left as it was:"; conflicts HEAD "$s"; fi
    done
    [ $bad = 0 ] && say "All branches are in sync." || say "Some changes need to be merged by hand (listed above)."
    return 0
}

running() { pgrep -f "$APP/Contents/MacOS/" >/dev/null; }

build() {
    [ "$(git symbolic-ref --short HEAD 2>/dev/null)" = "$DEV" ] || die "check out $DEV first"
    mkdir "$STATE/lock" 2>/dev/null || die "another build is running (if not, delete $STATE/lock)"
    trap 'rmdir "$STATE/lock" 2>/dev/null' EXIT
    local commit deps out log="$STATE/build.log"
    commit=$(git rev-parse HEAD); git diff --quiet HEAD -- || say "Note: building with uncommitted changes."
    deps=$(git rev-parse HEAD:deps)
    if [ "$(cat "$STATE/deps_tree" 2>/dev/null)" != "$deps" ]; then
        say "Building dependencies (slow, only when they change)..."
        ./build_release_macos.sh -d -x -a arm64 >"$STATE/deps.log" 2>&1 || die "dependencies failed, see $STATE/deps.log; your current app is unchanged"
        echo "$deps" >"$STATE/deps_tree"
    fi
    say "Building OrcaSlicer - JRSZ - DEV... (log: $log)"
    ./build_release_macos.sh -s -x -a arm64 >"$log" 2>&1 || { tail -25 "$log"; die "build failed; your current app is unchanged"; }
    out="build/arm64/OrcaSlicer/OrcaSlicer.app"
    [ -x "$out/Contents/MacOS/OrcaSlicer" ] || die "no app came out of the build"
    echo "$commit" >"$out/$STAMP"
    codesign --force --sign - "$out" || die "signing failed; your current app is unchanged"
    if running; then
        say "The update is ready. Quit OrcaSlicer - JRSZ - DEV when it suits you; it is swapped in and reopened then."
        while running; do sleep 2; done
    fi
    mkdir -p "$HOME/Applications"
    rm -rf "$APP.new"; ditto "$out" "$APP.new" || die "copy failed; your current app is unchanged"
    rm -rf "$STATE/previous.app"; [ -d "$APP" ] && mv "$APP" "$STATE/previous.app"
    mv "$APP.new" "$APP"; rm -f "$STATE/snooze"
    say "Installed $APP ($(git rev-parse --short "$commit")). The version before it is $STATE/previous.app"
}

ask() {
    [ -d "$STATE/lock" ] && return 0
    [ -f "$STATE/snooze" ] && [ "$(date +%s)" -lt "$(cat "$STATE/snooze")" ] && return 0
    fetch || return 0                                   # offline: stay quiet
    [ "$(pending)" -gt 0 ] || return 0
    local answer
    answer=$(osascript - "$(status)" <<'A'
on run argv
    set r to display dialog "Updates are available for OrcaSlicer - JRSZ - DEV." & return & return & (item 1 of argv) & return & return & "Update merges what fits cleanly and rebuilds in a Terminal window. You can keep working meanwhile." with title "OrcaSlicer - JRSZ - DEV" buttons {"Not This Week", "Later", "Update"} default button "Update" cancel button "Later"
    return button returned of r
end run
A
    ) || return 0
    case "$answer" in
        Update) open -a Terminal "$ROOT/scripts/dev/update.command" ;;
        "Not This Week") echo $(($(date +%s) + 604800)) >"$STATE/snooze" ;;
    esac
}

case "${1:-}" in
    status) fetch || die "could not reach GitHub"; status ;;
    sync)   fetch || die "could not reach GitHub"; sync ;;
    build)  build ;;
    update) fetch || die "could not reach GitHub"; sync && build && open "$APP" ;;
    ask)    ask ;;
    *)      sed -n '2,12p' "$0"; exit 2 ;;
esac
