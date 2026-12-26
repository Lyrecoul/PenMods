#!/usr/bin/env bash
set -euo pipefail

TARGET="${1:-node16-linux-arm64}"
OUT="dist/mathjax-server"

mkdir -p dist

# MathJax 转换 worker 单独打成一个自包含脚本，作为 asset 塞进 pkg 快照，
# 运行时由主进程释放到临时目录再 new Worker()（pkg 里不能直接加载快照内脚本）。
echo "[1/3] Bundling MathJax worker..."
npx esbuild worker.js \
    --bundle \
    --platform=node \
    --format=cjs \
    --target=node16 \
    --external:typescript \
    --outfile=worker.bundle.js

echo "[2/3] Bundling with esbuild..."
npx esbuild index.js \
    --bundle \
    --platform=node \
    --external:typescript \
    --external:@resvg/resvg-js \
    --outfile=bundle.js

echo "[3/3] Packaging for $TARGET..."
npx pkg . \
    --targets "$TARGET" \
    --output "$OUT"

rm -f bundle.js worker.bundle.js

echo "Done: $OUT ($(du -sh "$OUT" | cut -f1))"
