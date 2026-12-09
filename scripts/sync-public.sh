#!/usr/bin/env bash
# Reproducible development -> AnyKyty-Kleiner sync.
#
# Default is a dry run: it prints every step and changes nothing.
#   --apply          rebuild the sanitized repository locally
#   --replace-dest   allow --apply to replace an existing destination
#   --push           push to AnyKyty-Kleiner only with an explicit confirmation
#
# Pushing requires both --push and:
#   ANYPS5_PUBLIC_REMOTE=<ssh or https url>
#   ANYPS5_PUBLIC_PUSH_CONFIRM=I_UNDERSTAND
# The script refuses to push to the private AnyKyty repository.
set -euo pipefail

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
REPO_ROOT=$(cd -- "$SCRIPT_DIR/.." && pwd)

SOURCE_REPO=${ANYPS5_PRIVATE_REPO:-$HOME/shared/projects-dev/arch-research/simnJS_AnyPS5}
SOURCE_REF=${ANYPS5_SOURCE_REF:-release/v0.1.0}
DEST=${ANYPS5_PUBLIC_REPO:-$HOME/AnyKyty-Kleiner}
WORK=${ANYPS5_PUBLIC_WORK:-$HOME/AnyKyty-Kleiner-work}
BRANCH=${ANYPS5_PUBLIC_BRANCH:-main}
FILTER_REPO=$(command -v git-filter-repo 2>/dev/null || true)
if [ -z "$FILTER_REPO" ]; then
  FILTER_REPO=$HOME/.local/bin/git-filter-repo
fi

MODE=dry-run
PUSH=0
REPLACE_DEST=0

usage() {
  sed -n '2,15p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
  exit 0
}

for arg in "$@"; do
  case "$arg" in
    --dry-run) MODE=dry-run ;;
    --apply) MODE=apply ;;
    --replace-dest) REPLACE_DEST=1 ;;
    --push) PUSH=1; MODE=apply ;;
    -h|--help) usage ;;
    *) echo "unknown argument: $arg" >&2; exit 2 ;;
  esac
done

RULES=$SCRIPT_DIR/public-release
for f in redactions.txt mailmap.txt exclude-paths.txt exclude-globs.txt post_filter.py post_scrub.py verify-public.sh; do
  [ -f "$RULES/$f" ] || { echo "missing $RULES/$f" >&2; exit 1; }
done
SEED_TMP=$(mktemp -d)
trap 'rm -rf "$SEED_TMP"' EXIT
RELEASE_DOCS=(BUILDING.md CHANGELOG.md COMPATIBILITY.md CONTRIBUTING.md \
  EMULATOR6_KNOWLEDGE.md KNOWN_ISSUES.md QUICKSTART.md README.md \
  SECURITY.md STATUS.md TROUBLESHOOTING.md)
if [ -d "$REPO_ROOT/launcher" ]; then
  cp -a "$REPO_ROOT/launcher" "$SEED_TMP/launcher"
fi
for f in "${RELEASE_DOCS[@]}"; do
  if [ -f "$REPO_ROOT/docs/$f" ]; then cp "$REPO_ROOT/docs/$f" "$SEED_TMP/$f"; fi
done
[ -x "$FILTER_REPO" ] || { echo "git-filter-repo not found at $FILTER_REPO" >&2; exit 1; }
git -C "$SOURCE_REPO" rev-parse --verify "$SOURCE_REF^{commit}" >/dev/null || {
  echo "source ref not found: $SOURCE_REPO $SOURCE_REF" >&2; exit 1;
}
SOURCE_SHA=$(git -C "$SOURCE_REPO" rev-parse "$SOURCE_REF^{commit}")

echo "source:      $SOURCE_REPO ($SOURCE_REF @ $SOURCE_SHA)"
echo "destination: $DEST"
echo "work clone:  $WORK"
echo "branch:      $BRANCH"
echo "mode:        $MODE"
echo "filter:      $FILTER_REPO"
echo

if [ "$MODE" = dry-run ]; then
  echo "DRY RUN: no files will be written and nothing will be pushed."
  echo "Steps that --apply would run:"
  echo "  1. rm -rf $WORK"
  echo "  2. git clone --no-local --single-branch --branch $SOURCE_REF $SOURCE_REPO $WORK"
  echo "  3. delete all tags in the clone"
  echo "  4. git filter-repo --invert-paths (see $RULES/exclude-*.txt)"
  echo "     --replace-text and --replace-message $RULES/redactions.txt"
  echo "     --mailmap $RULES/mailmap.txt"
  echo "  5. rename the filtered branch to $BRANCH"
  echo "  6. python3 $RULES/post_filter.py"
  echo "  7. copy NOTICE, THIRD_PARTY_NOTICES.md, PROVENANCE.md, SECURITY.md,"
  echo "     PUBLICATION_CHECKLIST.md and scripts/ into the clone, then commit"
  echo "  8. clone the result to $DEST (only with --replace-dest if it exists)"
  echo "  9. run $RULES/verify-public.sh in $DEST"
  if [ "$PUSH" -eq 1 ]; then
    echo " 10. push to \$ANYPS5_PUBLIC_REMOTE ($BRANCH) after confirmation"
  fi
  exit 0
fi

case "$(realpath -m "$REPO_ROOT")" in
  "$(realpath -m "$DEST")"|"$(realpath -m "$DEST")"/*)
    echo "refusing to replace the checkout that contains this script" >&2
    echo "run from a separate clone, or set ANYPS5_PUBLIC_REPO to another path" >&2
    exit 1 ;;
esac

if [ -e "$DEST" ] && [ "$REPLACE_DEST" -ne 1 ]; then
  echo "destination exists: $DEST" >&2
  echo "re-run with --replace-dest to rebuild it, or set ANYPS5_PUBLIC_REPO" >&2
  exit 1
fi

rm -rf "$WORK"
git clone --no-local --single-branch --branch "$SOURCE_REF" "$SOURCE_REPO" "$WORK"
git -C "$WORK" tag -l | xargs -r git -C "$WORK" tag -d

PATH_ARGS=()
while IFS= read -r p; do
  [ -z "$p" ] && continue
  case "$p" in \#*) continue ;; esac
  PATH_ARGS+=(--path "$p")
done < "$RULES/exclude-paths.txt"

GLOB_ARGS=()
while IFS= read -r g; do
  [ -z "$g" ] && continue
  case "$g" in \#*) continue ;; esac
  GLOB_ARGS+=(--path-glob "$g")
done < "$RULES/exclude-globs.txt"

LOADER_DIR=core/libs/prx/libSceAgcDriver/KytyShim/include/loader
OLD_TITLE_H="$LOADER_DIR/d""emonsSoulsTitle.h"
OLD_PAGE_H="$LOADER_DIR/d""emonsSoulsPageFree.h"
RENAME_ARGS=(
  --path-rename "$OLD_TITLE_H:$LOADER_DIR/game6Title.h"
  --path-rename "$OLD_PAGE_H:$LOADER_DIR/game6PageFree.h"
)

(
  cd "$WORK"
  "$FILTER_REPO" --force --invert-paths \
    "${PATH_ARGS[@]}" "${GLOB_ARGS[@]}" "${RENAME_ARGS[@]}" \
    --replace-text "$RULES/redactions.txt" \
    --replace-message "$RULES/redactions.txt" \
    --mailmap "$RULES/mailmap.txt"
)

git -C "$WORK" branch -m "$BRANCH"
cd "$WORK" && python3 "$RULES/post_filter.py"

for f in NOTICE THIRD_PARTY_NOTICES.md PROVENANCE.md SECURITY.md PUBLICATION_CHECKLIST.md RELEASE_AUDIT_NOTES.md; do
  cp "$REPO_ROOT/$f" "$WORK/$f"
done
rm -rf "$WORK/scripts"
cp -a "$REPO_ROOT/scripts" "$WORK/scripts"
python3 "$RULES/post_scrub.py" "$WORK/launcher" \
  "$WORK/docs/BUILDING.md" "$WORK/docs/CHANGELOG.md" "$WORK/docs/COMPATIBILITY.md" \
  "$WORK/docs/CONTRIBUTING.md" "$WORK/docs/EMULATOR6_KNOWLEDGE.md" \
  "$WORK/docs/KNOWN_ISSUES.md" "$WORK/docs/QUICKSTART.md" "$WORK/docs/README.md" \
  "$WORK/docs/SECURITY.md" "$WORK/docs/STATUS.md" "$WORK/docs/TROUBLESHOOTING.md"
BASE_SHA=$(git -C "$WORK" rev-parse HEAD)
sed -i "s/@PUBLIC_BASE@/$BASE_SHA/g" "$WORK/PROVENANCE.md" "$WORK/RELEASE_AUDIT_NOTES.md"
cat "$RULES/gitignore.add" >> "$WORK/.gitignore"
cat "$RULES/gitattributes.add" >> "$WORK/.gitattributes"
git -C "$WORK" add -A
git -C "$WORK" -c user.name=kleinergoo7 \
  -c user.email=348551191+kleinergoo7@users.noreply.github.com \
  commit -m "release: public v0.1.0 export"

if [ -e "$DEST" ]; then
  rm -rf "$DEST"
fi
git clone --no-local "$WORK" "$DEST"
git -C "$DEST" remote remove origin
git -C "$DEST" branch -m "$BRANCH" 2>/dev/null || true
HEAD_SHA=$(git -C "$DEST" rev-parse HEAD)
echo "public HEAD: $HEAD_SHA"

"$RULES/verify-public.sh"

if [ "$PUSH" -eq 1 ]; then
  : "${ANYPS5_PUBLIC_REMOTE:?set ANYPS5_PUBLIC_REMOTE to the public repository URL}"
  : "${ANYPS5_PUBLIC_PUSH_CONFIRM:?set ANYPS5_PUBLIC_PUSH_CONFIRM=I_UNDERSTAND}"
  [ "$ANYPS5_PUBLIC_PUSH_CONFIRM" = "I_UNDERSTAND" ] || {
    echo "push confirmation value is not I_UNDERSTAND" >&2; exit 1; }
  public_repo_name=${ANYKYTY_PUBLIC_REPO_NAME:-AnyKyty-Kleiner}
  case "$ANYPS5_PUBLIC_REMOTE" in
    *"$public_repo_name"*|*"$public_repo_name".git) : ;;
    *)
      echo "refusing to push: remote must name the $public_repo_name repository" >&2
      exit 1 ;;
  esac
  git -C "$DEST" push --set-upstream "$ANYPS5_PUBLIC_REMOTE" "$BRANCH"
else
  echo "not pushed: pass --push with ANYPS5_PUBLIC_REMOTE and confirmation"
fi
