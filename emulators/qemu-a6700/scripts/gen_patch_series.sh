#!/bin/sh
# One-shot generator of patches/qemu-11.1.4/ (series, 0001..0019 patches) and sources.txt (plan A.1).
# A fresh QEMU 11.1.4 tarball extract is committed as pristine; each patch_<name>.py of install_machine.sh
# is one commit (git add -A); then install_machine.sh runs (its scripts are no-ops now) and the build
# integration (8 compat headers, hw/arm/Kconfig, hw/arm/meson.build) is one commit that stages only
# those paths, so the machine sources stay untracked and out of every patch. Fixed identity and dates
# make the output deterministic. Run it once; it writes the working tree of this checkout only.
# usage: scripts/gen_patch_series.sh BUILD_ROOT   (BUILD_ROOT holds qemu-11.1.4.tar.xz)
set -e
BR="$1"
[ -n "$BR" ] && [ -f "$BR/qemu-11.1.4.tar.xz" ] || { echo "usage: $0 BUILD_ROOT (holds qemu-11.1.4.tar.xz)" >&2; exit 2; }
HERE="$(cd "$(dirname "$0")/.." && pwd)"
TAR="$BR/qemu-11.1.4.tar.xz"
TARSHA="2ec793f6eb71425797906837e05f7539df2ba580810d5bcfcbb06f2dc9b07458"
GEN="$BR/gen-series"
OUT="$HERE/patches/qemu-11.1.4"
DATE="2026-12-14T00:00:00Z"
sha256_of() { if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1" | cut -d' ' -f1; else shasum -a 256 "$1" | cut -d' ' -f1; fi; }
[ "$(sha256_of "$TAR")" = "$TARSHA" ] || { echo "tarball sha256 mismatch: $TAR" >&2; exit 2; }
SCRIPTS="sd_emmc pl330_log pl330_dmaend sdhci_adma_log sdhci_crypt_wait sdhci_v4_blkcnt plugin_runctl rr_resume icount_det rr_rcu_det rr_cursor sd_inserted_fast sd_boot_op plugin_icount_ff plugin_vcpu_index gdb_aa32_view gic_dbg sdhci_tuning"

rm -rf "$GEN"; mkdir -p "$GEN/tree"
tar -xJf "$TAR" -C "$GEN/tree" --strip-components=1
cd "$GEN/tree"
git init -q .
export GIT_AUTHOR_DATE="$DATE" GIT_COMMITTER_DATE="$DATE"
commit() { git -c user.name=a6700 -c user.email=a6700@invalid commit -q -m "$1"; }

git add -A
commit "pristine qemu 11.1.4 (tarball $TARSHA)"
for s in $SCRIPTS; do
  python3 "$HERE/patch_$s.py" "$GEN/tree"
  git add -A
  if git diff --cached --quiet; then echo "patch_$s.py changed nothing" >&2; exit 3; fi
  commit "a6700 patch $s"
done

# install_machine.sh: copies the machine sources, writes the compat headers, Kconfig and meson, and
# re-runs the 18 scripts (no-ops now).
sh "$HERE/install_machine.sh" "$GEN/tree"
git add include/hw include/exec hw/arm/Kconfig hw/arm/meson.build
if git diff --cached --quiet; then echo "build integration: nothing staged" >&2; exit 3; fi
commit "a6700 build integration"

# Only the machine sources may remain, untracked.
SOURCES="$GEN/sources.list"
sed -n 's/^cp "\$HERE\/\([^"]*\)" "\$SRC\/\([^"]*\)"$/\1 \2/p' "$HERE/install_machine.sh" > "$SOURCES"
[ -s "$SOURCES" ] || { echo "no cp lines in install_machine.sh" >&2; exit 2; }
git status --porcelain --untracked-files=all > "$GEN/status.txt"
while read -r flag path; do
  case "$flag" in
    "??") ;;
    *) echo "after the build integration commit the tree is not clean: $flag $path" >&2; exit 2 ;;
  esac
  listed="$(awk -v p="$path" '$2 == p { print $1 }' "$SOURCES")"
  [ -n "$listed" ] || { echo "untracked file is not a machine source: $path" >&2; exit 2; }
done < "$GEN/status.txt"
[ "$(wc -l < "$GEN/status.txt" | tr -d ' ')" = "$(wc -l < "$SOURCES" | tr -d ' ')" ] \
  || { echo "untracked machine sources do not match install_machine.sh" >&2; exit 2; }

# Export: 19 patches after the pristine commit.
rm -rf "$OUT"; mkdir -p "$OUT"
git format-patch -19 --zero-commit --no-signature -o "$OUT" >/dev/null
rm -f "$OUT"/series
: > "$OUT/series"
for f in "$OUT"/*.patch; do basename "$f" >> "$OUT/series"; done
# Machine sources: <path in E> <path in tree> (identical relative paths).
awk '{ print $1 " " $2 }' "$SOURCES" > "$HERE/sources.txt"
echo "patches: $(wc -l < "$OUT/series" | tr -d ' ') in $OUT"
echo "sources: $(wc -l < "$HERE/sources.txt" | tr -d ' ') in $HERE/sources.txt"
