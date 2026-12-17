#!/usr/bin/env bash
set -euo pipefail

VERSION="${1:?Usage: generate-homebrew-cask.sh VERSION DMG_PATH}"
DMG_PATH="${2:?Usage: generate-homebrew-cask.sh VERSION DMG_PATH}"

if [[ ! "$VERSION" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
  echo "Invalid release version: $VERSION" >&2
  exit 1
fi

if [[ ! -f "$DMG_PATH" ]]; then
  echo "DMG not found: $DMG_PATH" >&2
  exit 1
fi

SHA256="$(sha256sum "$DMG_PATH" | awk '{print $1}')"
mkdir -p Casks
cat > Casks/mercury-hf-modem.rb <<EOF
cask "mercury-hf-modem" do
  version "$VERSION"
  sha256 "$SHA256"

  url "https://github.com/Rhizomatica/mercury/releases/download/v#{version}/Mercury-#{version}-universal.dmg"
  name "Mercury"
  desc "HF modem for sending email, files, and messages over radio"
  homepage "https://github.com/Rhizomatica/mercury"

  depends_on macos: :sequoia

  app "Mercury.app"
  binary "Command Line/mercury"
end
EOF

echo "Generated cask for Mercury $VERSION (SHA-256: $SHA256)"
