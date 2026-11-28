#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
work=${TLFS_XFSTESTS:-$root/../logs/xfstests}
tag=${TLFS_BENCH_RIPGREP:-14.1.1}
host=x86_64-unknown-linux-gnu
sysroot=$(rustc --print sysroot)
stage="$work/bench-stage"
rm -rf "$stage" && mkdir -p "$stage/rust/bin" "$stage/rust/lib/rustlib/$host"
git -c advice.detachedHead=false clone -q --depth 1 -b "$tag" https://github.com/BurntSushi/ripgrep "$stage/ripgrep"
rm -rf "$stage/ripgrep/.git"
mkdir -p "$stage/ripgrep/.cargo"
(cd "$stage/ripgrep" && cargo vendor --locked vendor 2>/dev/null >>.cargo/config.toml)
cp -L "$sysroot/bin/rustc" "$sysroot/bin/cargo" "$stage/rust/bin/"
cp -L "$sysroot"/lib/lib* "$stage/rust/lib/"
cp -rL "$sysroot/lib/rustlib/$host/lib" "$sysroot/lib/rustlib/$host/bin" "$stage/rust/lib/rustlib/$host/"
sudo rm -rf "$work/root/opt/bench"
sudo mv "$stage" "$work/root/opt/bench"
sudo chown -R root:root "$work/root/opt/bench"
bash "$root/scripts/xfstests.sh" image
echo "build benchmark ready: ripgrep $tag, $(rustc --version)"
