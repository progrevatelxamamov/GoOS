#!/bin/sh
# Fetches all third-party dependencies used by GoOS into vendor/.
# Every dependency is pinned to a commit in vendor/pins.txt so builds are
# reproducible.  Run from the repository root:  ./scripts/fetch-vendor.sh
set -e
CDPATH=
unset CDPATH
GIT_DIR= GIT_WORK_TREE= GIT_COMMON_DIR= GIT_INDEX_FILE= GIT_OBJECT_DIRECTORY=
unset GIT_DIR GIT_WORK_TREE GIT_COMMON_DIR GIT_INDEX_FILE GIT_OBJECT_DIRECTORY

root="$(cd "$(dirname "$0")/.." && pwd)"
cd "$root"

clone_at() {
    # clone_at <repo-url> <dest> <commit>
    url="$1"; dest="$2"; commit="$3"
    if [ ! -d "$dest/.git" ]; then
        rm -rf "$dest"
        echo "clone $url -> $dest"
        git clone --filter=blob:none --no-checkout "$url" "$dest" >/dev/null
    fi
    echo "pin  $dest -> $commit"
    git -C "$dest" fetch --depth 1 origin "$commit" >/dev/null
    # -f: discard any previously applied GoOS patch, so re-running
    # this script stays idempotent (a same-commit checkout would
    # otherwise keep the patched tree and the apply below fails).
    git -C "$dest" checkout -q -f "$commit"
    # Apply local GoOS patches for this vendor tree, if any (patches/).
    # The checkout above resets the tree, so this stays idempotent.
    for patch in "$root"/patches/*.patch; do
        [ -e "$patch" ] || continue
        case "$dest" in
            vendor/stb)   want=stb-goos-math.patch ;;
            vendor/fatfs) want=fatfs-config.patch ;;
            vendor/ssfn)  want=ssfn-stdint-guard.patch ;;
            vendor/libdwarf) want=libdwarf-freestanding-config.patch ;;
            *)            want= ;;
        esac
        if [ -n "$want" ] && [ "${patch##*/}" = "$want" ]; then
            echo "patch $dest <- ${patch##*/}"
            git -C "$dest" apply --whitespace=nowarn "$patch"
        fi
    done
}

while read -r url dest commit; do
    [ -n "$url" ] || continue
    case "$url" in \#*) continue ;; esac
    mkdir -p "$(dirname "$dest")"
    clone_at "$url" "$dest" "$commit"
done < vendor/pins.txt

echo "Vendor dependencies ready."
