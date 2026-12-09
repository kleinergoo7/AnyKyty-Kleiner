#!/usr/bin/env bash
# Verify a sanitized AnyKyty-Kleiner checkout. Read-only. Exit 1 on any failure.
# Search patterns are base64-encoded so this file itself does not match them.
set -uo pipefail
cd "$(git rev-parse --show-toplevel)"
fail=0
decode() { printf '%s' "$1" | base64 -d; }
BANNED_RE=$(decode 'Z3JhbmQgdGhlZnQgYXV0b3xcYkdUQVxifEdUQSA/KFZJfDZ8Vil8UFBTQTM4NTAwfHJvY2tzdGFyfEdSQU5EVEhFRlRBVVRPfFxiVEFCU1xifERbZV1tb25zW1NzXW91bHN8XGJEW09dT01cYnxQUFNBWzAtOV18Q1VTQVswLTld')
PERSONAL_RE=$(decode 'L2hvbWUvcmVuZ3xcLmRpc3Ryb2JveHxhcmNoLXdvcmsvYW55a3l0eXxnaG9ffGdocF98Z2l0aHViX3BhdA==')
HIST_BANNED=("$(decode 'R3JhbmQgVGhlZnQgQXV0bw==')" "$(decode 'R1RB')" "$(decode 'R1RBIFZJ')" "$(decode 'R1RBNg==')" "$(decode 'UFBTQTM4NTAw')" "$(decode 'Um9ja3N0YXI=')" "$(decode 'R1JBTkRUSEVGVEFVVE8=')" "$(decode 'VEFCUw==')" "$(decode 'RGVtb25zU291bHM=')" "$(decode 'ZGVtb25zU291bHM=')" "$(decode 'RE9PTQ==')")
HIST_PERSONAL=("$(decode 'L2hvbWUvcmVuZw==')" "$(decode 'LmRpc3Ryb2JveA==')" "$(decode 'YXJjaC13b3JrL2FueWt5dHk=')" "$(decode 'Z2hvXw==')" "$(decode 'Z2hwXw==')" "$(decode 'Z2l0aHViX3BhdA==')")
section() { printf '\n=== %s ===\n' "$1"; }
bad() { printf 'FAIL: %s\n' "$1"; fail=1; }

section "git fsck"
git fsck --full --no-progress || bad "git fsck"

section "banned commercial-title terms in HEAD"
if git grep -inE "$BANNED_RE" HEAD; then
  bad "banned term in HEAD"
else
  echo "no matches"
fi

section "banned commercial-title terms in commit messages"
if git log --all --format='%H %s%n%b' | grep -inE "$BANNED_RE"; then
  bad "banned term in commit messages"
else
  echo "no matches"
fi

section "banned commercial-title terms in historical blobs"
banned_history=0
for term in "${HIST_BANNED[@]}"; do
  hits=$(git log --all -i -G"\\b${term}\\b" --format='%H' | wc -l)
  if [ "$hits" -ne 0 ]; then
    echo "FAIL: encoded commercial-title term appears in $hits commit diffs"
    banned_history=1
  fi
done
[ "$banned_history" -eq 0 ] && echo "no matches" || fail=1

section "personal paths and token shapes in HEAD"
if git grep -nE "$PERSONAL_RE" HEAD; then
  bad "personal path or token shape in HEAD"
else
  echo "no matches"
fi

section "personal paths and token shapes in commit messages"
if git log --all --format='%H %s%n%b' | grep -nE "$PERSONAL_RE"; then
  bad "personal path or token shape in commit messages"
else
  echo "no matches"
fi

section "personal paths in historical blobs"
personal_history=0
for term in "${HIST_PERSONAL[@]}"; do
  hits=$(git log --all -S"$term" --format='%H' | wc -l)
  if [ "$hits" -ne 0 ]; then
    echo "FAIL: a personal-path or token term appears in $hits commit diffs"
    personal_history=1
  fi
done
[ "$personal_history" -eq 0 ] && echo "no matches" || fail=1

section "removed files and directories"
removed=0
for p in tools/titles.json tools/tests/test_title_run.py docs/RESULT.md launcher/RESULT.md \
         launcher/TEST_OUTPUT.txt core/kyty/common/pkg/kraken/REVIEW.md; do
  if git cat-file -e "HEAD:$p" 2>/dev/null; then
    echo "FAIL: $p exists in HEAD"; removed=1
  fi
done
if git ls-tree -r --name-only HEAD | grep -q '^packaging/evidence/'; then
  echo "FAIL: packaging/evidence exists in HEAD"; removed=1
fi
[ "$removed" -eq 0 ] && echo "no matches" || fail=1

section "renamed title loader files"
if git ls-tree -r --name-only HEAD | grep -iE 'd[e]mons[Ss]ouls'; then
  bad "old title loader filename still present"
else
  echo "no old filenames"
fi
for f in \
  core/libs/prx/libSceAgcDriver/KytyShim/include/loader/game6Title.h \
  core/libs/prx/libSceAgcDriver/KytyShim/include/loader/game6PageFree.h; do
  if git cat-file -e "HEAD:$f" 2>/dev/null; then echo "present: $f"; else bad "missing: $f"; fi
done

section "generic title placeholders"
if git grep -nE 'PPSA[0-9]+|CUSA[0-9]+' HEAD; then
  bad "generic title placeholder in HEAD"
else
  echo "no matches"
fi
if git log --all --format='%H %s%n%b' | grep -nE 'PPSA[0-9]+|CUSA[0-9]+'; then
  bad "generic title placeholder in commit messages"
else
  echo "no matches"
fi
for expr in 'PPSA[0-9]' 'CUSA[0-9]'; do
  hits=$(git log --all -G"$expr" --format='%H' | wc -l)
  if [ "$hits" -ne 0 ]; then
    echo "FAIL: $expr appears in $hits commit diffs"
    fail=1
  fi
done

section "PEM private-key headers"
pem=$(git grep -lE 'BEGIN .*PRIVATE[ ]KEY' HEAD || true)
if [ -z "$pem" ]; then
  echo "no matches"
else
  echo "$pem"
  while IFS= read -r hit; do
    path=${hit#HEAD:}
    case "$path" in
      core/libs/prx/libSceLibreSsl*/tests/*|core/libs/tests/*) : ;;
      *) bad "unclassified PEM key file: $path" ;;
    esac
  done <<< "$pem"
  echo "all matches are the classified test-only fixtures (see SECURITY.md)"
fi

section "forbidden extensions in HEAD"
if git ls-tree -r --name-only HEAD | grep -iE '\.(fpkg|pkg|elf|prx|sprx|self|kpm|shaders|sdat|pfs|bin|kbl|spv|so|so\..*|dll|dylib|a|lib|exe|o|obj)$'; then
  bad "forbidden extension in HEAD"
else
  echo "no matches"
fi

section "forbidden extensions in all history paths"
if git log --all --format= --name-only | sed '/^$/d' | sort -u | grep -iE '\.(fpkg|pkg|elf|prx|sprx|self|kpm|shaders|sdat|pfs|bin|kbl|spv|so|so\..*|dll|dylib|a|lib|exe|o|obj)$'; then
  bad "forbidden extension in history"
else
  echo "no matches"
fi

section "libpkgstream prebuilt binary"
if git ls-tree -r --name-only HEAD | grep -iE 'libpkgstream(\\.so)?$|libpkgstream\\.so'; then
  bad "libpkgstream binary in HEAD"
else
  echo "no matches"
fi
if git log --all --format= --name-only | sed '/^$/d' | sort -u | grep -iE 'libpkgstream\\.so'; then
  bad "libpkgstream binary in history"
else
  echo "no matches"
fi

section "size report"
git count-objects -vH
echo "worktree: $(du -sh . | cut -f1)"
git ls-tree -r -l HEAD | sort -k4 -n -r | head -10 | awk '{printf "%10d  %s\n", $4, $5}'

section "result"
if [ "$fail" -eq 0 ]; then echo "ALL CHECKS PASSED"; else echo "CHECKS FAILED"; fi
exit "$fail"
