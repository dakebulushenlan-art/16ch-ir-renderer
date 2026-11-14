#!/bin/bash
set -euo pipefail

repo_dir="$(cd "$(dirname "$0")/.." && pwd)"
cd "$repo_dir"
swift build -c release
binary_dir="$(swift build -c release --show-bin-path)"
app_path="$repo_dir/dist/16ch IR Renderer.app"
mkdir -p "$app_path/Contents/MacOS" "$app_path/Contents/Resources"
cp Info.plist "$app_path/Contents/Info.plist"
cp "$binary_dir/ir-renderer-16ch" "$app_path/Contents/MacOS/ir-renderer-16ch"
ditto Sources/Resources/BuiltInIR "$app_path/Contents/Resources/BuiltInIR"
chmod +x "$app_path/Contents/MacOS/ir-renderer-16ch"
codesign --force --deep --sign - "$app_path"
codesign --verify --deep --strict "$app_path"
printf 'App: %s\n' "$app_path"
