#!/bin/sh
set -eu

# Packages out/blood-rdp-manager and out/blood-rdp into out/blood-rdp.app
# with an ad hoc signature. Run on macOS after `make client manager`.

root="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
out="${OUT:-$root/out}"
version="${VERSION:-$(git -C "$root" describe --tags --match 'v*' --abbrev=0 2>/dev/null | sed 's/^v//' || true)}"
version="${version:-0.1.0}"
app="$out/blood-rdp.app"

for bin in blood-rdp-manager blood-rdp; do
    if [ ! -x "$out/$bin" ]; then
        echo "missing executable: $out/$bin (run make client manager first)" >&2
        exit 1
    fi
done

rm -rf "$app"
mkdir -p "$app/Contents/MacOS"
cp "$out/blood-rdp-manager" "$out/blood-rdp" "$app/Contents/MacOS/"
chmod 755 "$app/Contents/MacOS/blood-rdp-manager" "$app/Contents/MacOS/blood-rdp"

cat > "$app/Contents/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleDevelopmentRegion</key>
    <string>en</string>
    <key>CFBundleDisplayName</key>
    <string>Blood-RDP</string>
    <key>CFBundleExecutable</key>
    <string>blood-rdp-manager</string>
    <key>CFBundleIdentifier</key>
    <string>io.github.briansterle.blood-rdp</string>
    <key>CFBundleInfoDictionaryVersion</key>
    <string>6.0</string>
    <key>CFBundleName</key>
    <string>Blood-RDP</string>
    <key>CFBundlePackageType</key>
    <string>APPL</string>
    <key>CFBundleShortVersionString</key>
    <string>$version</string>
    <key>CFBundleVersion</key>
    <string>$version</string>
    <key>LSMinimumSystemVersion</key>
    <string>14.0</string>
    <key>NSHighResolutionCapable</key>
    <true/>
    <key>NSMicrophoneUsageDescription</key>
    <string>Blood-RDP shares your microphone with a remote computer when you ask it to.</string>
    <key>NSLocalNetworkUsageDescription</key>
    <string>Blood-RDP connects to remote computers on your local network.</string>
    <key>CFBundleDocumentTypes</key>
    <array>
        <dict>
            <key>CFBundleTypeName</key>
            <string>Remote desktop connection</string>
            <key>CFBundleTypeRole</key>
            <string>Viewer</string>
            <key>LSHandlerRank</key>
            <string>Alternate</string>
            <key>CFBundleTypeExtensions</key>
            <array>
                <string>rdp</string>
            </array>
        </dict>
    </array>
</dict>
</plist>
EOF

# Sign the helper before the outer bundle instead of using --deep.
codesign --force --sign - "$app/Contents/MacOS/blood-rdp"
codesign --force --sign - "$app"
echo "built $app"
