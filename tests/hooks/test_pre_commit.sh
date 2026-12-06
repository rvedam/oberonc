#!/usr/bin/env bash
# Tests for .githooks/pre-commit, the clang-format hook.
#
# Each case makes a throwaway git repository that uses the hook
# (core.hooksPath), stages something and runs a real `git commit`. Fake
# clang-format scripts stand in for the real one, so every case controls
# which versions exist and where: PATH holds only links to the tools the
# hook and git need, and OBERONC_CLANG_FORMAT_DIRS replaces the hook's
# fixed install directories. If a real clang-format 19 is installed, one
# more case formats a file with it and the repository's .clang-format.
#
# Usage: tests/hooks/test_pre_commit.sh   (exit status 0 = all passed)

set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
HOOK="$REPO_ROOT/.githooks/pre-commit"
WORK="$(mktemp -d "${TMPDIR:-/tmp}/pre_commit_test.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT

FAILS=0
CASE=""
fail() {
    echo "  FAIL [$CASE]: $*"
    FAILS=$((FAILS + 1))
}

# A bin directory with only the tools the hook and git use, so no
# clang-format installed on this machine is found through PATH.
BASE_BIN="$WORK/base_bin"
mkdir -p "$BASE_BIN"
for tool in git bash sh env sed grep cat mv rm mkdir dirname basename tr; do
    path="$(command -v "$tool")"
    ln -s "$path" "$BASE_BIN/$tool"
done
# The macOS /usr/bin/git shim runs xcrun; give it the tools it needs.
for tool in xcrun xcode-select; do
    if path="$(command -v "$tool" 2>/dev/null)"; then
        ln -s "$path" "$BASE_BIN/$tool"
    fi
done

# make_fake DIR NAME MAJOR: a fake clang-format DIR/NAME reporting MAJOR.1.7.
# With -i it "formats" each file by removing spaces before semicolons.
make_fake() {
    mkdir -p "$1"
    cat >"$1/$2" <<EOF
#!/bin/sh
if [ "\$1" = "--version" ]; then
    echo "Fake clang-format version $3.1.7"
    exit 0
fi
[ "\$1" = "-i" ] || { echo "fake clang-format: expected -i" >&2; exit 2; }
shift
for f in "\$@"; do
    sed 's/  *;/;/g' "\$f" >"\$f.tmp" && mv "\$f.tmp" "\$f"
done
EOF
    chmod +x "$1/$2"
}

# new_repo: a fresh repository in $R that uses the hook, with one commit.
new_repo() {
    R="$WORK/repo_$CASE"
    mkdir -p "$R/.githooks"
    cp "$HOOK" "$R/.githooks/pre-commit"
    cp "$REPO_ROOT/.clang-format" "$R/.clang-format"
    git -C "$R" init -q
    git -C "$R" config user.name "Hook Test"
    git -C "$R" config user.email "hook-test@example.invalid"
    git -C "$R" config commit.gpgsign false
    git -C "$R" config core.hooksPath .githooks
    printf 'start\n' >"$R/README.md"
    git -C "$R" add README.md .clang-format
    git -C "$R" commit -q --no-verify -m init
}

# commit PATHDIRS [ENV...]: runs `git commit` in $R with PATH=PATHDIRS:base
# and no fixed install directories (unless ENV sets them). Sets OUT and RC.
commit() {
    local pathdirs="$1"
    shift
    set +e
    OUT="$(cd "$R" && env -i HOME="$WORK" PATH="$pathdirs:$BASE_BIN" \
        OBERONC_CLANG_FORMAT_DIRS="$WORK/no_such_dir" "$@" \
        git commit -q -m test 2>&1)"
    RC=$?
    set -e
}

committed() { git -C "$R" show "HEAD:$1"; }
head_subject() { git -C "$R" log -1 --format=%s; }

# ---------------------------------------------------------------------------
CASE=formats_staged_file
new_repo
make_fake "$WORK/v19" clang-format 19
printf 'int x  ;\n' >"$R/a.cpp"
git -C "$R" add a.cpp
commit "$WORK/v19"
[ "$RC" -eq 0 ] || fail "commit failed: $OUT"
[ "$(committed a.cpp)" = "int x;" ] || fail "committed a.cpp is '$(committed a.cpp)'"
[ "$(cat "$R/a.cpp")" = "int x;" ] || fail "working tree a.cpp not formatted"

# ---------------------------------------------------------------------------
CASE=no_cpp_needs_no_clang_format
new_repo
printf 'more\n' >>"$R/README.md"
git -C "$R" add README.md
commit "$WORK/empty"
[ "$RC" -eq 0 ] || fail "commit without C++ files failed: $OUT"

# ---------------------------------------------------------------------------
CASE=missing_clang_format_fails
new_repo
printf 'int x  ;\n' >"$R/a.cpp"
git -C "$R" add a.cpp
commit "$WORK/empty"
[ "$RC" -ne 0 ] || fail "commit succeeded without clang-format"
[ "$(head_subject)" = "init" ] || fail "something was committed"
case "$OUT" in *"clang-format 19"*) ;; *) fail "message does not name clang-format 19: $OUT" ;; esac

# ---------------------------------------------------------------------------
CASE=wrong_major_fails
new_repo
make_fake "$WORK/v18" clang-format 18
printf 'int x  ;\n' >"$R/a.cpp"
git -C "$R" add a.cpp
commit "$WORK/v18"
[ "$RC" -ne 0 ] || fail "commit succeeded with clang-format 18"
[ "$(head_subject)" = "init" ] || fail "something was committed"
case "$OUT" in *"version 18"*) ;; *) fail "message does not report version 18: $OUT" ;; esac
[ "$(cat "$R/a.cpp")" = "int x  ;" ] || fail "clang-format 18 touched a.cpp"

# ---------------------------------------------------------------------------
CASE=suffixed_name_preferred
new_repo
make_fake "$WORK/deb" clang-format-19 19
printf 'int x  ;\n' >"$R/a.cpp"
git -C "$R" add a.cpp
commit "$WORK/v18:$WORK/deb"   # plain clang-format is 18, clang-format-19 is 19
[ "$RC" -eq 0 ] || fail "commit failed: $OUT"
[ "$(committed a.cpp)" = "int x;" ] || fail "a.cpp not formatted by clang-format-19"

# ---------------------------------------------------------------------------
CASE=install_dir_found
new_repo
make_fake "$WORK/brew/llvm@19/bin" clang-format 19
printf 'int x  ;\n' >"$R/a.cpp"
git -C "$R" add a.cpp
commit "$WORK/v18" OBERONC_CLANG_FORMAT_DIRS="$WORK/nothing:$WORK/brew/llvm@19/bin"
[ "$RC" -eq 0 ] || fail "commit failed: $OUT"
[ "$(committed a.cpp)" = "int x;" ] || fail "a.cpp not formatted from the install dir"

# ---------------------------------------------------------------------------
CASE=env_override_used
new_repo
make_fake "$WORK/custom" my-clang-format 19
printf 'int x  ;\n' >"$R/a.cpp"
git -C "$R" add a.cpp
commit "$WORK/empty" CLANG_FORMAT="$WORK/custom/my-clang-format"
[ "$RC" -eq 0 ] || fail "commit failed: $OUT"
[ "$(committed a.cpp)" = "int x;" ] || fail "a.cpp not formatted by \$CLANG_FORMAT"

# ---------------------------------------------------------------------------
CASE=env_override_wrong_major_fails
new_repo
printf 'int x  ;\n' >"$R/a.cpp"
git -C "$R" add a.cpp
commit "$WORK/v19" CLANG_FORMAT="$WORK/v18/clang-format"
[ "$RC" -ne 0 ] || fail "commit succeeded with \$CLANG_FORMAT at version 18"
[ "$(head_subject)" = "init" ] || fail "something was committed"

# ---------------------------------------------------------------------------
CASE=partially_staged_refused
new_repo
printf 'int x  ;\n' >"$R/a.cpp"
git -C "$R" add a.cpp
printf 'int y  ;\n' >>"$R/a.cpp"    # unstaged second line
commit "$WORK/v19"
[ "$RC" -ne 0 ] || fail "commit of a partially staged file succeeded"
[ "$(head_subject)" = "init" ] || fail "something was committed"
case "$OUT" in *"a.cpp"*) ;; *) fail "message does not name a.cpp: $OUT" ;; esac
[ "$(printf 'int x  ;\nint y  ;')" = "$(cat "$R/a.cpp")" ] || fail "working tree a.cpp changed"
[ "$(git -C "$R" show :a.cpp)" = "int x  ;" ] || fail "index a.cpp changed"

# ---------------------------------------------------------------------------
CASE=odd_filenames
new_repo
mkdir -p "$R/my dir"
printf 'int x  ;\n' >"$R/my dir/a b.cpp"
printf 'int y  ;\n' >"$R/-dash.hpp"
git -C "$R" add -- "my dir/a b.cpp" -dash.hpp
commit "$WORK/v19"
[ "$RC" -eq 0 ] || fail "commit failed: $OUT"
[ "$(committed "my dir/a b.cpp")" = "int x;" ] || fail "'my dir/a b.cpp' not formatted"
[ "$(committed -dash.hpp)" = "int y;" ] || fail "-dash.hpp not formatted"

# ---------------------------------------------------------------------------
CASE=deleted_and_other_files
new_repo
printf 'int x;\n' >"$R/old.cpp"
git -C "$R" add old.cpp
git -C "$R" commit -q --no-verify -m old
git -C "$R" rm -q old.cpp
printf 'text  ;\n' >"$R/notes.txt"
git -C "$R" add notes.txt
commit "$WORK/empty"                  # only a deletion and a non-C++ file
[ "$RC" -eq 0 ] || fail "commit failed: $OUT"
[ "$(committed notes.txt)" = "text  ;" ] || fail "notes.txt was changed"

# ---------------------------------------------------------------------------
# With a real clang-format 19: the repository's style is applied.
REAL=""
for c in "${CLANG_FORMAT:-}" "$(command -v clang-format-19 2>/dev/null || true)" \
    /opt/homebrew/opt/llvm@19/bin/clang-format /usr/local/opt/llvm@19/bin/clang-format \
    /usr/lib/llvm-19/bin/clang-format "$(command -v clang-format 2>/dev/null || true)"; do
    if [ -n "$c" ] && [ -x "$c" ] &&
        "$c" --version 2>/dev/null | grep -q 'version 19\.'; then
        REAL="$c"
        break
    fi
done
CASE=real_clang_format_19
if [ -n "$REAL" ]; then
    new_repo
    printf 'int f(int* a,int b){return a[b];}\n' >"$R/r.cpp"
    git -C "$R" add r.cpp
    commit "$WORK/empty" CLANG_FORMAT="$REAL"
    [ "$RC" -eq 0 ] || fail "commit failed: $OUT"
    want="$(printf 'int f(int* a, int b) {\n    return a[b];\n}')"
    [ "$(committed r.cpp)" = "$want" ] || fail "r.cpp is '$(committed r.cpp)'"
else
    echo "  SKIP [$CASE]: no clang-format 19 installed"
fi

if [ "$FAILS" -ne 0 ]; then
    echo "pre-commit hook tests: $FAILS failure(s)"
    exit 1
fi
echo "pre-commit hook tests: all passed"
