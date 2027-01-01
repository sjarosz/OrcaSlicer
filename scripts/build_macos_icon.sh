#!/bin/bash
# Compiles the layered macOS app icon (Liquid Glass: light, dark, clear, tinted) into resources/Assets.car.
# Edit the source in Icon Composer, run this, and commit both. Needs Xcode 26 or later; a normal build does not.
# resources/Icon.icns stays as the fallback for macOS versions before 26.
set -euo pipefail
cd "$(dirname "$0")/.."
src=src/dev-utils/platform/osx/OrcaSlicer.icon
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
xcrun actool "$src" --compile "$out" --platform macosx --minimum-deployment-target 12.0 \
    --app-icon OrcaSlicer --include-all-app-icons --output-partial-info-plist "$out/partial.plist" \
    --errors --warnings --output-format human-readable-text
cp "$out/Assets.car" resources/Assets.car
echo "wrote resources/Assets.car"
