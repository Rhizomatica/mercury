cask "mercury-hf-modem" do
  version "1.9.28"
  sha256 "3de75677e2642e42fc63258df343c8aea936c8ccb902e95783d3f467b692c1c3"

  url "https://github.com/Rhizomatica/mercury/releases/download/v#{version}/Mercury-#{version}-universal.dmg"
  name "Mercury"
  desc "HF modem for sending email, files, and messages over radio"
  homepage "https://github.com/Rhizomatica/mercury"

  depends_on macos: :sequoia

  app "Mercury.app"
  binary "Command Line/mercury"
end
